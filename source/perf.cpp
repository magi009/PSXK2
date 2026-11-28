#include "perf.h"
#include <switch.h>

namespace perf {
static Stats s_stats;
static float s_peakAcc[StageCount] = {};
static unsigned s_frames = 0;

Stats& get() { return s_stats; }
unsigned long long now() { return armGetSystemTick(); }

void add(Stage st, unsigned long long t0, unsigned long long t1) {
    float ms = armTicksToNs(t1 - t0) / 1e6f;
    s_stats.last[st] += ms;                       // varias partes pueden sumar al mismo apartado
}

void endFrame() {
    // Un frame de más de 1 s es la consola en reposo o el menú HOME, no rendimiento: no cuenta
    if (s_stats.last[Frame] > 1000.f) { for (int i = 0; i < StageCount; i++) s_stats.last[i] = 0; return; }
    for (int i = 0; i < StageCount; i++) {
        float v = s_stats.last[i];
        s_stats.avg[i] = s_stats.avg[i] * 0.9f + v * 0.1f;
        if (v > s_peakAcc[i]) s_peakAcc[i] = v;
    }
    s_stats.frameHist[s_stats.histPos] = s_stats.last[Frame];
    s_stats.histPos = (s_stats.histPos + 1) % kHist;
    if (++s_frames >= 60) {                      // una vez por segundo: picos y memoria
        s_frames = 0;
        for (int i = 0; i < StageCount; i++) { s_stats.peak[i] = s_peakAcc[i]; s_peakAcc[i] = 0; }
        // El sistema da al proceso toda la memoria del juego de arranque (~9 GB) y libounce la reserva entera
        // como montón: svcGetInfo diría "9116 de 9120 MB usados". Lo útil es lo que malloc tiene ocupado.
        u64 total = heapGetTotalSize(), freeB = heapGetFreeSize();
        s_stats.memTotal = total;
        s_stats.memUsed = total > freeB ? total - freeB : 0;
    }
    for (int i = 0; i < StageCount; i++) s_stats.last[i] = 0;
}
}
