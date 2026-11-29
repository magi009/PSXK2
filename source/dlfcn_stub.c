/* Implementación vacía de dlfcn para el núcleo (ver compat/dlfcn.h) */
#include <stddef.h>
void* dlopen(const char* f, int m) { (void)f; (void)m; return NULL; }
void* dlsym(void* h, const char* n) { (void)h; (void)n; return NULL; }
int   dlclose(void* h) { (void)h; return 0; }
char* dlerror(void) { return (char*)"dlopen no disponible en Switch 2"; }

/* mmap no existe en Switch 2: ver compat/sys/mman.h */
#include <sys/types.h>
void* mmap(void* a, size_t l, int p, int f, int fd, off_t o) { (void)a; (void)l; (void)p; (void)f; (void)fd; (void)o; return (void*)-1; }
int munmap(void* a, size_t l) { (void)a; (void)l; return -1; }
int mprotect(void* a, size_t l, int p) { (void)a; (void)l; (void)p; return -1; }
