/* sys/mman.h mínimo para Switch 2 (no hay mmap). Lightrec y GNU Lightning lo incluyen, pero en PSX-K2
 * nunca llegan a llamar a mmap: el código va al búfer JIT de kaiHEN (jit_set_code / jit_set_data).
 * Las funciones las da libretro-common (memmap.c) y siempre fallan. */
#ifndef PSXK2_SYS_MMAN_H
#define PSXK2_SYS_MMAN_H
#include <stddef.h>
#include <sys/types.h>
#define PROT_NONE      0x0
#define PROT_READ      0x1
#define PROT_WRITE     0x2
#define PROT_EXEC      0x4
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_ANON       MAP_ANONYMOUS
#define MAP_NORESERVE  0x4000
#define MAP_FAILED     ((void *)-1)
#ifdef __cplusplus
extern "C" {
#endif
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int munmap(void *addr, size_t len);
int mprotect(void *addr, size_t len, int prot);
#ifdef __cplusplus
}
#endif
#endif
