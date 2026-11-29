#include "paths.h"
#include "romarchive.h"
#include <functional>
#include <map>
#include <set>
#include <algorithm>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>

namespace paths {
std::string root = "sdmc:/switch/psx-k2";
std::string bios, roms, memcards, states, screenshots, cheats, config, gameConfigs, logs;

static void mk(const std::string& p) { mkdir(p.c_str(), 0777); }

void init() {
    bios        = root + "/bios";
    roms        = root + "/roms";
    memcards    = root + "/saves/memcards";
    states      = root + "/saves/states";
    screenshots = root + "/screenshots";
    cheats      = root + "/cheats";
    config      = root + "/config";
    gameConfigs = root + "/config/games";
    logs        = root + "/logs";
    mk(root); mk(bios); mk(roms); mk(root + "/saves"); mk(memcards); mk(states);
    mk(screenshots); mk(cheats); mk(config); mk(gameConfigs); mk(logs);
}

bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }

std::string stem(const std::string& path) {
    size_t s = path.find_last_of("/|");   // también "x.zip|Juego.cue" (juego dentro de un comprimido)
    std::string f = (s == std::string::npos) ? path : path.substr(s + 1);
    size_t d = f.find_last_of('.');
    return d == std::string::npos ? f : f.substr(0, d);
}

std::string statePath(const std::string& stem, int slot) {
    return states + "/" + stem + ".state" + std::to_string(slot);
}

std::string ext(const std::string& path) {
    size_t d = path.find_last_of('.');
    if (d == std::string::npos) return "";
    std::string e = path.substr(d);
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    return e;
}

// ------------------------------------------------------------------ biblioteca
// Archivos que se pueden lanzar. Las pistas que dependen de otro archivo se ocultan:
//   .cue -> sus FILE (.bin/.wav/...), .ccd -> su .img/.sub, .m3u -> sus discos
static const char* kExts[] = {".cue", ".chd", ".pbp", ".m3u", ".iso", ".ccd", ".exe", ".bin"};

static std::string lowerStr(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static std::string dirOf(const std::string& rel) { size_t p = rel.find_last_of('/'); return p == std::string::npos ? "" : rel.substr(0, p + 1); }

// "a/b/../c.bin" -> "a/c.bin", en minúsculas (FAT no distingue mayúsculas)
static std::string normRel(const std::string& rel) {
    std::vector<std::string> parts;
    std::string cur;
    std::string r = rel;
    std::replace(r.begin(), r.end(), '\\', '/');
    for (size_t i = 0; i <= r.size(); i++) {
        if (i == r.size() || r[i] == '/') {
            if (cur == "..") { if (!parts.empty()) parts.pop_back(); }
            else if (!cur.empty() && cur != ".") parts.push_back(cur);
            cur.clear();
        } else cur += r[i];
    }
    std::string o;
    for (size_t i = 0; i < parts.size(); i++) { if (i) o += '/'; o += parts[i]; }
    return lowerStr(o);
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\xEF\xBB\xBF"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> pickLaunchFiles(const std::vector<std::string>& files,
                                         const std::function<std::string(const std::string&)>& readText) {
    std::set<std::string> hidden, present;
    for (auto& f : files) present.insert(normRel(f));
    for (auto& f : files) {
        std::string e = ext(f), dir = dirOf(f);
        if (e == ".cue") {
            std::string txt = readText(f);
            size_t pos = 0;
            while (pos < txt.size()) {
                size_t nl = txt.find('\n', pos);
                std::string line = trim(txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
                pos = nl == std::string::npos ? txt.size() : nl + 1;
                if (lowerStr(line.substr(0, 5)) != "file ") continue;
                std::string rest = trim(line.substr(5)), name;
                if (!rest.empty() && rest[0] == '"') {
                    size_t q = rest.find('"', 1);
                    name = rest.substr(1, q == std::string::npos ? std::string::npos : q - 1);
                } else {
                    size_t sp = rest.find_last_of(' ');   // FILE nombre.bin BINARY
                    name = sp == std::string::npos ? rest : rest.substr(0, sp);
                }
                if (!name.empty()) { hidden.insert(normRel(dir + name)); hidden.insert(normRel(name)); }
            }
        } else if (e == ".m3u") {
            std::string txt = readText(f);
            size_t pos = 0;
            while (pos < txt.size()) {
                size_t nl = txt.find('\n', pos);
                std::string line = trim(txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
                pos = nl == std::string::npos ? txt.size() : nl + 1;
                if (!line.empty() && line[0] != '#') hidden.insert(normRel(dir + line));
            }
        } else if (e == ".ccd") {
            std::string base = normRel(f.substr(0, f.size() - 4));
            hidden.insert(base + ".img"); hidden.insert(base + ".sub"); hidden.insert(base + ".bin");
        }
    }
    std::vector<std::string> out;
    for (auto& f : files) {
        std::string e = ext(f);
        bool ok = false;
        for (auto* k : kExts) if (e == k) ok = true;
        if (!ok) continue;
        std::string n = normRel(f);
        if (hidden.count(n)) continue;
        // .bin suelto con un .cue/.ccd del mismo nombre al lado: es su pista
        if (e == ".bin") {
            std::string base = n.substr(0, n.size() - 4);
            if (present.count(base + ".cue") || present.count(base + ".ccd")) continue;
        }
        out.push_back(f);
    }
    return out;
}

static void collect(const std::string& dir, const std::string& rel, int depth, std::vector<std::string>& files,
                    std::vector<std::string>& archives) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        if (name.empty() || name[0] == '.') continue;   // ocultas, "." y ".."
        std::string full = dir + "/" + name, r = rel.empty() ? name : rel + "/" + name;
        if (e->d_type == DT_DIR) { if (depth < 4) collect(full, r, depth + 1, files, archives); continue; }
        if (romarc::isArchive(name)) archives.push_back(full); else files.push_back(r);
    }
    closedir(d);
}

std::vector<std::string> scanRoms() {
    std::vector<std::string> out, files, archives;
    collect(roms, "", 0, files, archives);
    // Carpetas descomprimidas
    for (auto& f : pickLaunchFiles(files, [](const std::string& rel) {
             std::vector<unsigned char> b;
             struct stat st;
             std::string p = roms + "/" + rel;
             if (stat(p.c_str(), &st) != 0 || st.st_size > 256 * 1024 || !readFile(p, b)) return std::string();
             return std::string(b.begin(), b.end());
         }))
        out.push_back(roms + "/" + f);
    // Archivos comprimidos: solo el archivo principal de cada uno
    if (romarc::supported()) {
        for (auto& a : archives) {
            std::vector<std::string> names;
            std::map<std::string, std::string> texts;
            if (!romarc::list(a, names, texts)) continue;
            for (auto& f : pickLaunchFiles(names, [&](const std::string& rel) {
                     auto it = texts.find(rel);
                     return it == texts.end() ? std::string() : it->second;
                 }))
                out.push_back(a + "|" + f);
        }
        romarc::saveIndex();
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return lowerStr(stem(a)) < lowerStr(stem(b));
    });
    return out;
}

std::vector<std::string> missingBios() {
    static const char* kBios[] = {"scph5500.bin", "scph5501.bin", "scph5502.bin"};
    std::vector<std::string> missing;
    bool any = false;
    for (auto* b : kBios) {
        if (exists(bios + "/" + b)) any = true; else missing.push_back(b);
    }
    if (any) missing.clear();
    return missing;
}

bool readFile(const std::string& p, std::vector<unsigned char>& out) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? n : 0);
    bool ok = n <= 0 || fread(out.data(), 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

bool writeFile(const std::string& p, const void* data, size_t size) {
    std::string tmp = p + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, size, f) == size;
    fclose(f);
    if (!ok) { remove(tmp.c_str()); return false; }
    remove(p.c_str());
    return rename(tmp.c_str(), p.c_str()) == 0;   // escritura atómica: no corrompe memcards
}
}
