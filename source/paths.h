#pragma once
#include <functional>
#include <string>
#include <vector>

// Estructura en la microSD:
//   sdmc:/switch/psx-k2/
//     psx-k2.nro
//     bios/            scph5500.bin (JP) scph5501.bin (US) scph5502.bin (EU)
//     roms/            .cue/.bin .chd .pbp .m3u .iso .ccd .exe, en subcarpetas o dentro de .zip/.rar/.7z
//     saves/memcards/  tarjetas de memoria (.srm ranura 1, .mcr ranura 2)
//     saves/states/    estados rápidos (10 ranuras por juego)
//     screenshots/     capturas .bmp
//     cheats/          trucos .cht
//     config/          psx-k2.ini (global)  games/<juego>.ini (por juego)
//     logs/            psx-k2.log
namespace paths {
extern std::string root, bios, roms, memcards, states, screenshots, cheats, config, gameConfigs, logs;

void init();
bool exists(const std::string& p);
std::string stem(const std::string& path);          // "roms/RE2 (Disc 1).cue" -> "RE2 (Disc 1)"
std::string ext(const std::string& path);
std::string statePath(const std::string& stem, int slot);   // estado rápido (+ ".png" = su miniatura)           // en minúsculas, con punto
std::vector<std::string> scanRoms();                // rutas completas, ordenadas ("x.zip|Juego.cue" si va comprimido)
// De una lista de rutas relativas, solo los archivos de lanzamiento (oculta pistas de .cue/.ccd/.m3u)
std::vector<std::string> pickLaunchFiles(const std::vector<std::string>& files,
                                         const std::function<std::string(const std::string&)>& readText);
std::vector<std::string> missingBios();             // lista vacía si hay al menos una válida
bool readFile(const std::string& p, std::vector<unsigned char>& out);
bool writeFile(const std::string& p, const void* data, size_t size);
}
