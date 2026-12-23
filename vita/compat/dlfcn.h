// the PS Vita has no dynamic loader for the app's own code. dlopen / dlsym resolve names from a static table
// (vita/src/vita_dl.cpp): the renderer's b3r_* functions, linked into the eboot (vita/src/vita_render.cpp), so
// native_play's renderer lookup works unchanged; every other library "fails to load" (code mods, SDL message boxes).
#ifndef B3_VITA_COMPAT_DLFCN_H
#define B3_VITA_COMPAT_DLFCN_H
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 0x100
#ifdef __cplusplus
extern "C" {
#endif
void* dlopen(const char* file, int mode);
void* dlsym(void* handle, const char* name);
int dlclose(void* handle);
char* dlerror(void);
#ifdef __cplusplus
}
#endif
#endif
