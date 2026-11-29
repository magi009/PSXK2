#pragma once
#include <map>
#include <string>
#include <vector>

// Juegos dentro de .zip / .rar / .7z (libarchive).
// En la biblioteca un juego comprimido aparece con una ruta virtual "ruta/al/archivo.zip|carpeta/Juego.cue":
// solo el archivo principal de lanzamiento; las pistas (.bin de un .cue, .img de un .ccd, discos de un .m3u)
// quedan ocultas. Al jugar se descomprime el archivo entero en sdmc:/switch/psx-k2/cache/<nombre>/ y se
// carga el archivo principal desde ahí (si ya estaba descomprimido y no cambió, se reutiliza).
namespace archive {
bool supported();                                     // compilado con libarchive
bool isArchive(const std::string& path);              // .zip .rar .7z
bool isVirtual(const std::string& path);              // contiene '|'
std::string archivePart(const std::string& virt);     // "x.zip|a/b.cue" -> "x.zip"
std::string innerPart(const std::string& virt);       // "x.zip|a/b.cue" -> "a/b.cue"

// Lista las entradas (rutas relativas) y lee el contenido de los archivos de texto pequeños
// (.cue .m3u .ccd) para saber qué pistas ocultar. Usa una caché en disco por tamaño y fecha.
bool list(const std::string& file, std::vector<std::string>& names, std::map<std::string, std::string>& texts);
void saveIndex();                                     // guarda la caché de listados

// Descompresión en segundo plano
enum class State { Idle, Running, Done, Failed };
void startExtract(const std::string& virt);
State state();
float progress();                                     // 0..1
std::string currentName();                            // juego que se está descomprimiendo
std::string result();                                 // ruta real del archivo principal (Done)
std::string error();                                  // motivo (Failed)
void reset();                                         // vuelve a Idle tras leer el resultado
void shutdown();                                      // cancela y espera al hilo (al salir)
}
