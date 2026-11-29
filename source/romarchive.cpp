#include "romarchive.h"
#include "log.h"
#include "paths.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#ifdef HAVE_LIBARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif

namespace archive {

static std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool supported() {
#ifdef HAVE_LIBARCHIVE
    return true;
#else
    return false;
#endif
}

bool isArchive(const std::string& path) {
    std::string e = paths::ext(path);
    return e == ".zip" || e == ".rar" || e == ".7z";
}
bool isVirtual(const std::string& path) { return path.find('|') != std::string::npos; }
std::string archivePart(const std::string& v) { size_t p = v.find('|'); return p == std::string::npos ? v : v.substr(0, p); }
std::string innerPart(const std::string& v) { size_t p = v.find('|'); return p == std::string::npos ? "" : v.substr(p + 1); }

// ------------------------------------------------------------------ caché de listados
struct Listing {
    long long size = 0, mtime = 0;
    std::vector<std::string> names;
    std::map<std::string, std::string> texts;
};
static std::map<std::string, Listing> s_index;
static bool s_indexLoaded = false, s_indexDirty = false;

static std::string indexPath() { return paths::config + "/archives.idx"; }

// Texto con saltos de línea / tabuladores escapados para caber en una línea del índice
static std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t"; else o += c;
    }
    return o;
}
static std::string unesc(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            o += n == 'n' ? '\n' : n == 'r' ? '\r' : n == 't' ? '\t' : n;
        } else o += s[i];
    }
    return o;
}

static void loadIndex() {
    if (s_indexLoaded) return;
    s_indexLoaded = true;
    FILE* f = fopen(indexPath().c_str(), "rb");
    if (!f) return;
    std::string line, cur;
    char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
        line += buf;
        if (line.empty() || line.back() != '\n') continue;   // línea más larga que el búfer
        line.pop_back();
        size_t t1 = line.find('\t');
        std::string tag = line.substr(0, t1), rest = t1 == std::string::npos ? "" : line.substr(t1 + 1);
        if (tag == "A") {
            size_t a = rest.find('\t'), b = rest.find('\t', a + 1);
            if (a != std::string::npos && b != std::string::npos) {
                cur = unesc(rest.substr(0, a));
                Listing& L = s_index[cur];
                L.size = atoll(rest.substr(a + 1, b - a - 1).c_str());
                L.mtime = atoll(rest.substr(b + 1).c_str());
            }
        } else if (tag == "E" && !cur.empty()) {
            s_index[cur].names.push_back(unesc(rest));
        } else if (tag == "T" && !cur.empty()) {
            size_t a = rest.find('\t');
            if (a != std::string::npos) s_index[cur].texts[unesc(rest.substr(0, a))] = unesc(rest.substr(a + 1));
        }
        line.clear();
    }
    fclose(f);
}

void saveIndex() {
    if (!s_indexDirty) return;
    std::string out;
    for (auto& [path, L] : s_index) {
        out += "A\t" + esc(path) + "\t" + std::to_string(L.size) + "\t" + std::to_string(L.mtime) + "\n";
        for (auto& n : L.names) out += "E\t" + esc(n) + "\n";
        for (auto& [n, t] : L.texts) out += "T\t" + esc(n) + "\t" + esc(t) + "\n";
    }
    if (paths::writeFile(indexPath(), out.data(), out.size())) s_indexDirty = false;
}

static bool isTextName(const std::string& n) {
    std::string e = paths::ext(n);
    return e == ".cue" || e == ".m3u" || e == ".ccd";
}

#ifdef HAVE_LIBARCHIVE
static archive* openReader(const std::string& file) {
    archive* a = archive_read_new();
    archive_read_support_format_zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_format_7zip(a);
    archive_read_support_filter_all(a);
    if (archive_read_open_filename(a, file.c_str(), 1 << 20) != ARCHIVE_OK) {
        LOGI("[zip] no se pudo abrir %s: %s", file.c_str(), archive_error_string(a));
        archive_read_free(a);
        return nullptr;
    }
    return a;
}

// Ruta segura dentro del archivo: sin "..", sin raíz, con '/'
static bool cleanName(const char* raw, std::string& out) {
    if (!raw) return false;
    std::string n = raw;
    std::replace(n.begin(), n.end(), '\\', '/');
    while (!n.empty() && n[0] == '/') n.erase(0, 1);
    if (n.empty() || n.back() == '/') return false;
    if (n == ".." || n.find("../") == 0 || n.find("/../") != std::string::npos) return false;
    if (n.find(':') != std::string::npos || n.find('|') != std::string::npos) return false;
    out = n;
    return true;
}
#endif

bool list(const std::string& file, std::vector<std::string>& names, std::map<std::string, std::string>& texts) {
    names.clear(); texts.clear();
    struct stat st;
    if (stat(file.c_str(), &st) != 0) return false;
    loadIndex();
    auto it = s_index.find(file);
    if (it != s_index.end() && it->second.size == (long long)st.st_size && it->second.mtime == (long long)st.st_mtime) {
        names = it->second.names; texts = it->second.texts;
        return true;
    }
#ifdef HAVE_LIBARCHIVE
    archive* a = openReader(file);
    if (!a) return false;
    archive_entry* e;
    int r;
    while ((r = archive_read_next_header(a, &e)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        std::string n;
        if (archive_entry_filetype(e) != AE_IFREG || !cleanName(archive_entry_pathname(e), n)) {
            archive_read_data_skip(a);
            continue;
        }
        names.push_back(n);
        if (isTextName(n) && archive_entry_size(e) < 256 * 1024) {
            std::string t((size_t)archive_entry_size(e), '\0');
            la_ssize_t got = archive_read_data(a, t.data(), t.size());
            t.resize(got > 0 ? (size_t)got : 0);
            texts[n] = t;
        } else {
            archive_read_data_skip(a);
        }
    }
    bool ok = r == ARCHIVE_EOF;
    if (!ok) LOGI("[zip] %s: listado incompleto (%s)", file.c_str(), archive_error_string(a));
    archive_read_free(a);
    if (!ok && names.empty()) return false;
    Listing& L = s_index[file];
    L.size = st.st_size; L.mtime = st.st_mtime; L.names = names; L.texts = texts;
    s_indexDirty = true;
    LOGI("[zip] %s: %zu archivos", file.c_str(), names.size());
    return true;
#else
    return false;
#endif
}

// ------------------------------------------------------------------ descompresión
static std::mutex s_mx;
static std::thread s_thread;
static std::atomic<int> s_state{(int)State::Idle};
static std::atomic<float> s_progress{0.f};
static std::atomic<bool> s_cancel{false};
static std::string s_name, s_result, s_error;

State state() { return (State)s_state.load(); }
float progress() { return s_progress.load(); }
std::string currentName() { std::lock_guard<std::mutex> l(s_mx); return s_name; }
std::string result() { std::lock_guard<std::mutex> l(s_mx); return s_result; }
std::string error() { std::lock_guard<std::mutex> l(s_mx); return s_error; }
void reset() {
    if (s_thread.joinable()) s_thread.join();
    s_state = (int)State::Idle;
}

static void mkdirs(const std::string& path) {
    for (size_t p = path.find('/', 7); p != std::string::npos; p = path.find('/', p + 1))
        mkdir(path.substr(0, p).c_str(), 0777);
    mkdir(path.c_str(), 0777);
}

static void removeTree(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (d) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            std::string full = dir + "/" + n;
            if (e->d_type == DT_DIR) removeTree(full); else unlink(full.c_str());
        }
        closedir(d);
    }
    rmdir(dir.c_str());
}

static std::string cacheRoot() { return paths::root + "/cache"; }

static std::string safeDirName(const std::string& s) {
    std::string o;
    for (char c : s) o += (strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32) ? '_' : c;
    while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
    return o.empty() ? "juego" : o;
}

// Deja como mucho 2 juegos descomprimidos además del que se va a usar (los más antiguos se borran)
static void trimCache(const std::string& keep) {
    DIR* d = opendir(cacheRoot().c_str());
    if (!d) return;
    std::vector<std::pair<long long, std::string>> dirs;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || e->d_type != DT_DIR) continue;
        std::string full = cacheRoot() + "/" + n;
        if (full == keep) continue;
        struct stat st;
        long long t = stat((full + "/.psxk2-ok").c_str(), &st) == 0 ? (long long)st.st_mtime : 0;
        dirs.push_back({t, full});
    }
    closedir(d);
    std::sort(dirs.begin(), dirs.end());
    while (dirs.size() > 2) {
        LOGI("[zip] caché: se borra %s", dirs.front().second.c_str());
        removeTree(dirs.front().second);
        dirs.erase(dirs.begin());
    }
}

static void fail(const std::string& why) {
    LOGI("[zip] error: %s", why.c_str());
    { std::lock_guard<std::mutex> l(s_mx); s_error = why; }
    s_state = (int)State::Failed;
}

static void worker(std::string virt) {
#ifdef HAVE_LIBARCHIVE
    std::string file = archivePart(virt), inner = innerPart(virt);
    struct stat st;
    if (stat(file.c_str(), &st) != 0) { fail("No se encuentra " + file); return; }
    std::string dir = cacheRoot() + "/" + safeDirName(paths::stem(file));
    std::string marker = dir + "/.psxk2-ok";
    std::string stamp = std::to_string((long long)st.st_size) + " " + std::to_string((long long)st.st_mtime);
    std::string target = dir + "/" + inner;

    // ¿Ya descomprimido y sin cambios?
    std::vector<unsigned char> mk;
    if (paths::readFile(marker, mk) && std::string(mk.begin(), mk.end()) == stamp && paths::exists(target)) {
        paths::writeFile(marker, stamp.data(), stamp.size());   // marca de uso reciente para la limpieza
        LOGI("[zip] reutilizando %s", dir.c_str());
        { std::lock_guard<std::mutex> l(s_mx); s_result = target; }
        s_progress = 1.f;
        s_state = (int)State::Done;
        return;
    }
    mkdirs(cacheRoot());
    trimCache(dir);
    removeTree(dir);
    mkdirs(dir);

    // Tamaño total para el progreso
    unsigned long long total = 0, done = 0;
    if (archive* a = openReader(file)) {
        archive_entry* e;
        while (archive_read_next_header(a, &e) == ARCHIVE_OK) {
            if (archive_entry_size_is_set(e)) total += (unsigned long long)archive_entry_size(e);
            archive_read_data_skip(a);
        }
        archive_read_free(a);
    }
    if (!total) total = (unsigned long long)st.st_size;

    archive* a = openReader(file);
    if (!a) { fail("No se pudo abrir el archivo comprimido"); return; }
    std::vector<char> buf(1 << 20);
    archive_entry* e;
    int r;
    bool ok = true;
    std::string why;
    LOGI("[zip] descomprimiendo %s en %s (%llu MB)", file.c_str(), dir.c_str(), total >> 20);
    while (ok && ((r = archive_read_next_header(a, &e)) == ARCHIVE_OK || r == ARCHIVE_WARN)) {
        std::string n;
        if (archive_entry_filetype(e) != AE_IFREG || !cleanName(archive_entry_pathname(e), n)) {
            archive_read_data_skip(a);
            continue;
        }
        std::string out = dir + "/" + n;
        size_t sl = out.find_last_of('/');
        mkdirs(out.substr(0, sl));
        FILE* f = fopen(out.c_str(), "wb");
        if (!f) { ok = false; why = "No se pudo escribir " + n + " (¿microSD llena?)"; break; }
        setvbuf(f, nullptr, _IOFBF, 1 << 18);
        for (;;) {
            if (s_cancel) { ok = false; why = "Cancelado"; break; }
            la_ssize_t got = archive_read_data(a, buf.data(), buf.size());
            if (got == 0) break;
            if (got < 0) { ok = false; why = std::string("Archivo dañado: ") + archive_error_string(a); break; }
            if (fwrite(buf.data(), 1, (size_t)got, f) != (size_t)got) { ok = false; why = "No queda espacio en la microSD"; break; }
            done += (unsigned long long)got;
            s_progress = std::min(0.99f, (float)((double)done / (double)total));
        }
        if (fclose(f) != 0 && ok) { ok = false; why = "No queda espacio en la microSD"; }
    }
    if (ok && r != ARCHIVE_EOF) { ok = false; why = std::string("Archivo dañado: ") + archive_error_string(a); }
    archive_read_free(a);
    if (!ok) { removeTree(dir); fail(why); return; }
    if (!paths::exists(target)) { fail("Falta " + inner + " dentro del archivo"); return; }
    paths::writeFile(marker, stamp.data(), stamp.size());
    LOGI("[zip] listo: %s", target.c_str());
    { std::lock_guard<std::mutex> l(s_mx); s_result = target; }
    s_progress = 1.f;
    s_state = (int)State::Done;
#else
    (void)virt;
    fail("Esta versión no lee archivos comprimidos");
#endif
}

void shutdown() {
    s_cancel = true;
    if (s_thread.joinable()) s_thread.join();
}

void startExtract(const std::string& virt) {
    if (state() == State::Running) return;
    if (s_thread.joinable()) s_thread.join();
    {
        std::lock_guard<std::mutex> l(s_mx);
        s_name = paths::stem(innerPart(virt)); s_result.clear(); s_error.clear();
    }
    s_progress = 0.f;
    s_cancel = false;
    s_state = (int)State::Running;
    s_thread = std::thread(worker, virt);
}
}
