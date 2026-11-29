#include <algorithm>
#include "covers.h"
#include "config.h"
#include "log.h"
#include "net.h"
#include "paths.h"
#include "video.h"
#include <condition_variable>
#include <cstring>
#include <sys/stat.h>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

namespace covers {

struct Job { std::string stem; bool download; Kind kind; bool force; bool verify; };
struct Decoded { std::string stem; std::vector<uint8_t> rgba; int w = 0, h = 0; bool ok = false; };
struct Entry { uint64_t tex = 0; float aspect = 1.f; State state = State::None; unsigned gen = 0; };

static Video* s_video;
static std::thread s_thread;
static std::mutex s_mx;
static std::condition_variable s_cv;
static std::deque<Job> s_jobs;
static std::deque<Decoded> s_done;
static std::map<std::string, Entry> s_entries;
static std::set<std::string> s_noAuto;      // quitadas por el usuario: no descargar solas
static std::set<std::string> s_failed;           // descargas automáticas sin resultado (esta sesión)
static bool s_quit = false;
static std::string s_msg;
static std::string s_dir;

std::string folder() { return s_dir; }
std::string lastMessage() { std::lock_guard<std::mutex> l(s_mx); return s_msg; }
static void setMsg(const std::string& m) { std::lock_guard<std::mutex> l(s_mx); s_msg = m; }

// Nombre al estilo libretro-thumbnails: estos caracteres se sustituyen por "_"
static std::string thumbName(std::string n) {
    for (auto& c : n) if (strchr("&*/:`<>?\\|\"", c)) c = '_';
    return n;
}
// "Juego (USA) (Disc 1)" -> "Juego (USA)"
static std::string stripDisc(const std::string& n) {
    size_t p = n.find(" (Disc ");
    if (p == std::string::npos) return n;
    size_t e = n.find(')', p);
    return n.substr(0, p) + (e == std::string::npos ? "" : n.substr(e + 1));
}

static std::string localFile(const std::string& stem) {
    for (const char* e : {".png", ".jpg", ".jpeg", ".PNG", ".JPG"}) {
        std::string p = s_dir + "/" + stem + e;
        if (paths::exists(p)) return p;
    }
    return "";
}

// Decodifica y reduce (máx. 384 px de alto) para ahorrar memoria de vídeo
static bool decode(const std::vector<unsigned char>& file, Decoded& out) {
    int w, h, n;
    unsigned char* px = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &n, 4);
    if (!px) return false;
    int tw = w, th = h;
    while (th > 384) { tw /= 2; th /= 2; }
    out.w = tw; out.h = th;
    out.rgba.resize((size_t)tw * th * 4);
    int fx = w / tw, fy = h / th;
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++) {
            unsigned acc[4] = {};
            for (int j = 0; j < fy; j++)
                for (int i = 0; i < fx; i++) {
                    const unsigned char* s = px + ((size_t)(y * fy + j) * w + (x * fx + i)) * 4;
                    for (int k = 0; k < 4; k++) acc[k] += s[k];
                }
            for (int k = 0; k < 4; k++) out.rgba[((size_t)y * tw + x) * 4 + k] = (uint8_t)(acc[k] / (fx * fy));
        }
    stbi_image_free(px);
    return true;
}

// "Crash Bandicoot (Europe) (No EDC) [b]" -> "Crash Bandicoot (Europe)": libretro-thumbnails solo usa el
// nombre y la primera etiqueta (región); las de volcado (No EDC, Rev 1, [!]...) no aparecen en sus nombres
static std::string firstTagOnly(const std::string& s) {
    std::string out;
    int depthSq = 0;
    bool keptParen = false, inParen = false;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '[') { depthSq++; continue; }
        if (c == ']') { if (depthSq) depthSq--; continue; }
        if (depthSq) continue;
        if (c == '(') {
            if (keptParen) { size_t e = s.find(')', i); if (e == std::string::npos) break; i = e; continue; }
            inParen = true;
        }
        out += c;
        if (c == ')' && inParen) { inParen = false; keptParen = true; }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    std::string r; bool sp = false;   // espacios dobles que quedan al quitar etiquetas
    for (char c : out) { if (c == ' ' && sp) continue; sp = c == ' '; r += c; }
    return r;
}

// ------------------------------------------------------------------ índice de nombres
// Lista de imágenes de libretro-thumbnails (API de GitHub), guardada en covers/.indice_<carpeta>.txt y
// renovada cada 2 semanas. Sirve para encontrar la portada aunque el archivo no tenga el nombre exacto
// de Redump: "Resident Evil 2 (Disc 1)" -> "Resident Evil 2 (USA) (Disc 1)", "MKT (v1.0)" -> "... (USA)".
static const char* kFolder[] = {"Named_Boxarts", "Named_Titles", "Named_Snaps"};
static std::vector<std::string> s_names[3];
static bool s_namesTried[3];

static std::string lowerS(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
// Nombre base para comparar: sin etiquetas (...) [...], solo letras y números, en minúsculas
static std::string baseKey(const std::string& n) {
    std::string o; int d = 0;
    for (char c : n) {
        if (c == '(' || c == '[') { d++; continue; }
        if (c == ')' || c == ']') { if (d) d--; continue; }
        if (!d && isalnum((unsigned char)c)) o += (char)tolower((unsigned char)c);
    }
    return o;
}
static std::vector<std::string> tagsOf(const std::string& n) {
    std::vector<std::string> t;
    for (size_t i = n.find('('); i != std::string::npos; i = n.find('(', i + 1)) {
        size_t e = n.find(')', i);
        if (e == std::string::npos) break;
        t.push_back(lowerS(n.substr(i + 1, e - i - 1)));
    }
    return t;
}

// Lee los "path" de la respuesta JSON de la API (con escapes \" \\ \uXXXX)
static void parsePaths(const std::string& js, std::vector<std::string>& out, bool onlyPng) {
    size_t pos = 0;
    while ((pos = js.find("\"path\"", pos)) != std::string::npos) {
        pos = js.find('"', js.find(':', pos) + 1);
        if (pos == std::string::npos) break;
        std::string v;
        size_t i = pos + 1;
        for (; i < js.size() && js[i] != '"'; i++) {
            if (js[i] == '\\' && i + 1 < js.size()) {
                char n = js[++i];
                if (n == 'u' && i + 4 < js.size()) {
                    unsigned cp = (unsigned)strtoul(js.substr(i + 1, 4).c_str(), nullptr, 16); i += 4;
                    if (cp < 0x80) v += (char)cp;
                    else if (cp < 0x800) { v += (char)(0xC0 | (cp >> 6)); v += (char)(0x80 | (cp & 0x3F)); }
                    else { v += (char)(0xE0 | (cp >> 12)); v += (char)(0x80 | ((cp >> 6) & 0x3F)); v += (char)(0x80 | (cp & 0x3F)); }
                } else v += n;
            } else v += js[i];
        }
        pos = i + 1;
        if (onlyPng) {
            if (v.size() > 4 && lowerS(v.substr(v.size() - 4)) == ".png") out.push_back(v.substr(0, v.size() - 4));
        } else out.push_back(v);
    }
}

static const std::vector<std::string>& nameIndex(Kind kind, bool verify) {
    int k = (int)kind;
    if (s_namesTried[k]) return s_names[k];
    s_namesTried[k] = true;
    std::string file = s_dir + "/.indice_" + kFolder[k] + ".txt";
    struct stat st;
    bool fresh = stat(file.c_str(), &st) == 0 && time(nullptr) - st.st_mtime < 14 * 24 * 3600;
    std::vector<unsigned char> raw;
    if (fresh && paths::readFile(file, raw)) {
        std::string t(raw.begin(), raw.end());
        size_t a = 0;
        for (size_t b; (b = t.find('\n', a)) != std::string::npos; a = b + 1) if (b > a) s_names[k].push_back(t.substr(a, b - a));
        if (!s_names[k].empty()) return s_names[k];
    }
    if (!net::online()) return s_names[k];
    // 1) árbol raíz -> sha de la carpeta; 2) árbol de la carpeta -> nombres
    std::vector<unsigned char> body;
    std::string api = "https://api.github.com/repos/libretro-thumbnails/Sony_-_PlayStation/git/trees/";
    if (net::httpsGet(api + "master", body, verify) != 200) { LOGI("[covers] índice: sin respuesta de la API"); return s_names[k]; }
    std::string js(body.begin(), body.end());
    std::string sha;
    size_t p = js.find(std::string("\"path\": \"") + kFolder[k] + "\"");
    if (p == std::string::npos) p = js.find(std::string("\"path\":\"") + kFolder[k] + "\"");
    if (p != std::string::npos) {
        size_t sp = js.find("\"sha\"", p);
        if (sp != std::string::npos) {
            size_t q1 = js.find('"', js.find(':', sp) + 1), q2 = js.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) sha = js.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    if (sha.empty() || net::httpsGet(api + sha, body, verify) != 200) { LOGI("[covers] índice: carpeta no encontrada"); return s_names[k]; }
    parsePaths(std::string(body.begin(), body.end()), s_names[k], true);
    std::string out;
    for (auto& n : s_names[k]) out += n + "\n";
    if (!s_names[k].empty()) paths::writeFile(file, out.data(), out.size());
    LOGI("[covers] índice %s: %zu nombres", kFolder[k], s_names[k].size());
    return s_names[k];
}

// El nombre del índice que mejor encaja con el del juego (mismo título; región y disco si coinciden)
static std::string bestMatch(const std::string& stem, Kind kind, bool verify) {
    const auto& idx = nameIndex(kind, verify);
    if (idx.empty()) return "";
    std::string key = baseKey(stem);
    if (key.empty()) return "";
    auto mine = tagsOf(stem);
    static const char* kRegions[] = {"usa", "europe", "japan", "world"};
    bool haveRegion = false;
    for (auto& t : mine) for (auto* r : kRegions) if (t.find(r) != std::string::npos) haveRegion = true;
    std::string best; int bestScore = -1000;
    for (auto& n : idx) {
        if (baseKey(n) != key) continue;
        auto theirs = tagsOf(n);
        int score = 0;
        for (auto& t : theirs) {
            bool shared = std::find(mine.begin(), mine.end(), t) != mine.end();
            if (shared) score += 10;
            else if (t.rfind("disc ", 0) == 0) score -= 30;   // otro disco
            else score -= 1;                                 // etiquetas de más: mejor el nombre más simple
            if (!haveRegion) {
                if (t.find("usa") != std::string::npos) score += 4;
                else if (t.find("europe") != std::string::npos) score += 3;
                else if (t.find("japan") != std::string::npos) score += 1;
            }
        }
        if (score > bestScore) { bestScore = score; best = n; }
    }
    return best;
}

static bool download(const std::string& stem, Kind kind, bool verify, std::vector<unsigned char>& file) {
    std::vector<std::string> names;
    std::string idxName = bestMatch(stem, kind, verify);
    for (const std::string& cand : {thumbName(stem), idxName.empty() ? std::string() : thumbName(idxName),
                                    thumbName(stripDisc(stem)), thumbName(firstTagOnly(stripDisc(stem)))})
        if (!cand.empty() && std::find(names.begin(), names.end(), cand) == names.end()) names.push_back(cand);
    for (auto& n : names) {
        std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/Sony_-_PlayStation/master/" +
                          std::string(kFolder[(int)kind]) + "/" + net::urlEncode(n) + ".png";
        int st = net::httpsGet(url, file, verify);
        LOGI("[covers] %s -> HTTP %d (%zu bytes)", n.c_str(), st, file.size());
        if (st == 200 && file.size() > 100) return true;
        if (st == 0) { setMsg("Sin conexión con el servidor de portadas"); return false; }
    }
    return false;
}

static void worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> l(s_mx);
            s_cv.wait(l, [] { return s_quit || !s_jobs.empty(); });
            if (s_quit) return;
            job = s_jobs.front(); s_jobs.pop_front();
        }
        Decoded d; d.stem = job.stem;
        std::vector<unsigned char> file;
        std::string local = job.force ? "" : localFile(job.stem);
        if (!local.empty() && paths::readFile(local, file)) {
            d.ok = decode(file, d);
            if (!d.ok) LOGI("[covers] no se pudo leer %s", local.c_str());
        } else if (job.download && net::online()) {
            if (download(job.stem, job.kind, job.verify, file) && (d.ok = decode(file, d))) {
                // Si se reemplaza, borra variantes .jpg previas para que mande la nueva .png
                for (const char* e : {".jpg", ".jpeg", ".JPG"}) ::remove((s_dir + "/" + job.stem + e).c_str());
                paths::writeFile(s_dir + "/" + job.stem + ".png", file.data(), file.size());
                setMsg("Portada descargada: " + job.stem);
            } else {
                { std::lock_guard<std::mutex> l(s_mx); s_failed.insert(job.stem); }
                if (job.force) setMsg("No hay esa imagen para " + job.stem);
            }
        }
        std::lock_guard<std::mutex> l(s_mx);
        s_done.push_back(std::move(d));
    }
}

void init(Video& video) {
    s_video = &video;
    s_dir = paths::root + "/covers";
    mkdir(s_dir.c_str(), 0777);
    // Lista de portadas que el usuario quitó a propósito
    FILE* f = fopen((s_dir + "/.sin_portada.txt").c_str(), "r");
    if (f) { char line[512]; while (fgets(line, sizeof line, f)) { std::string s = line; while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back(); if (!s.empty()) s_noAuto.insert(s); } fclose(f); }
    s_quit = false;
    s_thread = std::thread(worker);
}

void shutdown() {
    { std::lock_guard<std::mutex> l(s_mx); s_quit = true; }
    s_cv.notify_all();
    if (s_thread.joinable()) s_thread.join();
    for (auto& e : s_entries) if (e.second.tex && e.second.gen == s_video->textureGeneration()) s_video->destroyTexture(e.second.tex);
    s_entries.clear();
}

static void enqueue(const std::string& stem, bool download, Kind kind, bool force) {
    bool verify = Config::get().isOn("covers_verify");   // se lee aquí (hilo principal), no en el hilo de descargas
    { std::lock_guard<std::mutex> l(s_mx); s_jobs.push_back({stem, download, kind, force, verify}); }
    s_cv.notify_one();
}

void pump() {
    unsigned gen = s_video->textureGeneration();
    int budget = 1;   // una subida por frame: sin tirones al hacer scroll por la biblioteca
    while (budget > 0) {
        Decoded d;
        {
            std::lock_guard<std::mutex> l(s_mx);
            if (s_done.empty()) break;
            d = std::move(s_done.front()); s_done.pop_front();
        }
        Entry& e = s_entries[d.stem];
        if (e.tex && e.gen == gen) s_video->destroyTexture(e.tex);
        e.tex = 0;
        if (d.ok) {
            e.tex = s_video->createTexture(d.rgba.data(), d.w, d.h);
            e.aspect = (float)d.w / d.h; e.gen = gen;
            e.state = e.tex ? State::Ready : State::Missing;
            budget--;
        } else {
            e.state = State::Missing;
        }
    }
}

uint64_t get(const std::string& stem, float* aspect, State* state) {
    Entry& e = s_entries[stem];
    // El dispositivo de vídeo cambió (se cargó/cerró un juego): hay que volver a subirla
    if (e.state == State::Ready && e.gen != s_video->textureGeneration()) { e.tex = 0; e.state = State::None; }
    if (e.state == State::None) {
        e.state = State::Loading;
        // Una descarga automática que ya falló no se repite en esta sesión (sí con "Cambiar portada")
        bool autoDl = Config::get().isOn("covers_auto") && !s_noAuto.count(stem) && !s_failed.count(stem);
        enqueue(stem, autoDl, Kind::Box, false);
    }
    if (aspect) *aspect = e.aspect;
    if (state) *state = e.state;
    return e.state == State::Ready ? e.tex : 0;
}

static void saveNoAuto() {
    FILE* f = fopen((s_dir + "/.sin_portada.txt").c_str(), "w");
    if (!f) return;
    for (auto& s : s_noAuto) fprintf(f, "%s\n", s.c_str());
    fclose(f);
}

void replace(const std::string& stem, Kind kind) {
    s_noAuto.erase(stem); saveNoAuto();
    setMsg("Descargando portada...");
    s_entries[stem].state = State::Loading;
    enqueue(stem, true, kind, true);
}

void remove(const std::string& stem) {
    for (const char* e : {".png", ".jpg", ".jpeg", ".PNG", ".JPG"}) ::remove((s_dir + "/" + stem + e).c_str());
    s_noAuto.insert(stem); saveNoAuto();
    Entry& e = s_entries[stem];
    if (e.tex && e.gen == s_video->textureGeneration()) s_video->destroyTexture(e.tex);
    e = Entry(); e.state = State::Missing;
}

void retryMissing() {
    for (auto& e : s_entries)
        if (e.second.state == State::Missing && !s_noAuto.count(e.first)) e.second.state = State::None;
}
}
