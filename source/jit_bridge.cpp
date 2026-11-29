// Puente entre el dynarec de Beetle (Lightrec + GNU Lightning) y el JIT de kaiHEN.
//
// kaiHEN da dos zonas: una RX estable donde se ejecuta el código y otra de staging (RW) donde se escribe;
// no son alias físicos: el código se copia de staging a RX con kaihenJitPublishRanges. Los parches de
// setup.sh hacen que Lightning calcule todas las direcciones (saltos, llamadas, punteros a bloques) en la
// zona RX y escriba cada instrucción en staging (dirección - psxk2_jit_delta). Lightrec reparte el búfer
// con TLSF sobre staging y, al terminar cada bloque, se publica aquí. Todo ocurre en el hilo de emulación
// (compilador sin hilos), que es el mismo que luego ejecuta el código: la invalidación de caché de
// instrucciones que hace kaihenJitPublishRanges basta.
#include <switch.h>
#include <kaihen.h>
#include <cstdint>
#include "log.h"

// Tamaños que se prueban para el búfer de código (Lightrec usa el que salga: LIGHTREC_CODEBUFFER_SIZE)
static constexpr size_t kCodeSizes[] = {32u << 20, 16u << 20, 8u << 20};
static size_t kCodeSize = 0;
static Jit s_jit;
static bool s_ok = false;
static unsigned s_published = 0, s_failed = 0;

extern "C" {
long psxk2_jit_delta = 0;   // RX - staging
unsigned int psxk2_jit_codesize = 0;

bool psxk2JitInit() {
    if (s_ok) return true;
    Result rc = 0;
    for (size_t sz : kCodeSizes) {
        rc = jitCreate(&s_jit, sz);
        if (R_SUCCEEDED(rc)) {
            rc = jitTransitionToExecutable(&s_jit);   // primera publicación: deja la zona RX mapeada y en limpio
            if (R_SUCCEEDED(rc)) { kCodeSize = sz; break; }
            jitClose(&s_jit);
        }
        LOGI("[jit] búfer de %zu MB no disponible (0x%x)", sz >> 20, rc);
    }
    if (R_FAILED(rc)) { LOGI("[jit] dynarec no disponible"); return false; }
    psxk2_jit_delta = (long)((uintptr_t)jitGetRxAddr(&s_jit) - (uintptr_t)jitGetRwAddr(&s_jit));
    psxk2_jit_codesize = (unsigned int)kCodeSize;
    s_ok = true;
    LOGI("[jit] búfer de %zu MB: RX %p, staging %p", kCodeSize >> 20, jitGetRxAddr(&s_jit), jitGetRwAddr(&s_jit));
    return true;
}

bool psxk2JitAvailable() { return s_ok; }

// Lo llama Beetle al cargar un juego (parche en libretro.c): el búfer de código de Lightrec es staging
uint8_t* psxk2_jit_codebuffer(void) { return s_ok ? (uint8_t*)jitGetRwAddr(&s_jit) : nullptr; }

// Lo llama Lightrec tras generar cada bloque (addr en la zona RX)
void psxk2_jit_publish(void* addr, uint32_t len) {
    if (!s_ok || !len) return;
    KaihenJitRange r = {(u64)((uintptr_t)addr - (uintptr_t)jitGetRxAddr(&s_jit)), len};
    Result rc = kaihenJitPublishRanges(&s_jit, &r, 1);
    if (R_FAILED(rc)) {
        if (s_failed++ < 5) LOGI("[jit] publicar %u bytes en +0x%llx = 0x%x", len, (unsigned long long)r.offset, rc);
    } else if (++s_published == 1 || s_published % 5000 == 0) {
        LOGI("[jit] %u bloques publicados", s_published);
    }
}
}
