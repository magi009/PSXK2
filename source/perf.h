#pragma once
// Monitor de rendimiento: tiempos de cada parte del frame (en ms) y memoria del proceso.
// main.cpp mide; el OSD (Menu::drawOsd) y el log de cada 5 s lo muestran.
namespace perf {
enum Stage { Wait, Emu, Ui, Submit, Frame, StageCount };
static const int kHist = 120;           // 2 s de historial a 60 fps
struct Stats {
    float last[StageCount] = {};
    float avg[StageCount] = {};          // media móvil (suave, para leer)
    float peak[StageCount] = {};         // máximo del último segundo
    float frameHist[kHist] = {};         // tiempo total de cada frame, para la gráfica
    int histPos = 0;
    unsigned long long memUsed = 0, memTotal = 0;   // bytes
};
Stats& get();
unsigned long long now();               // ticks
void add(Stage s, unsigned long long t0, unsigned long long t1);
void endFrame();                         // cierra el frame: historial, picos, memoria
}
