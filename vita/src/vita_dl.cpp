// dlopen / dlsym for the Vita build (vita/compat/dlfcn.h). The app has no dynamic loader for its own code: the
// renderer (B3PORT_RENDER, any name with "b3render" in it, or "vita") resolves to the b3r_* functions linked into the
// eboot (vita_render.cpp's table); every other library fails to load (code mods, SDL's message box).
#include <cstring>

#include "vita_render.h"

namespace {
const char* g_error = "";
int g_render_handle = 0;
}  // namespace

extern "C" void* dlopen(const char* file, int) {
    if (file && (std::strstr(file, "b3render") || std::strcmp(file, "vita") == 0)) return &g_render_handle;
    g_error = "no dynamic libraries on the Vita";
    return nullptr;
}

extern "C" void* dlsym(void* handle, const char* name) {
    if (handle != &g_render_handle || !name) {
        g_error = "no such symbol";
        return nullptr;
    }
    void* p = b3vita::render_symbol(name);
    if (!p) g_error = "no such symbol";
    return p;
}

extern "C" int dlclose(void*) { return 0; }

extern "C" char* dlerror(void) { return const_cast<char*>(g_error); }

// newlib on the Vita has no dup2; tools/native/run_log.h's tee (--log) needs it, and the Vita build writes its log
// itself (vita_main.cpp), so the tee is never asked for there
#include <cerrno>
extern "C" int dup2(int, int) {
    errno = ENOSYS;
    return -1;
}
// upstream 1.4.0's relaunch (native_play.cpp) execs itself; the Vita has no exec: report it unsupported (the caller
// falls back as on a failed exec)
extern "C" int execv(const char*, char* const[]) {
    errno = ENOSYS;
    return -1;
}
