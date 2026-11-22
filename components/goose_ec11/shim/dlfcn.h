#pragma once
/* Stub dlfcn.h for Goose runtime on ESP32-S3 (POC).
 * Dynamic loading is not used by GS_NEED_THREADS=0 programs. */
#define RTLD_LAZY   0x00001
#define RTLD_NOW    0x00002
#define RTLD_GLOBAL 0x00100
#define RTLD_LOCAL  0

static inline void *dlopen(const char *name, int flags) {
    (void)name; (void)flags; return NULL;
}
static inline void *dlsym(void *h, const char *name) {
    (void)h; (void)name; return NULL;
}
static inline int dlclose(void *h) { (void)h; return 0; }
static inline char *dlerror(void) { return NULL; }
