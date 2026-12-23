// the out-of-line part of the SDL3 stand-in (vita/compat/SDL3/SDL.h): the dummy window, the all-zero keyboard, the
// user data folder, and time on the kernel's process clock (microseconds).
#include <SDL3/SDL.h>

#include <cstring>

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

struct SDL_Window {
    int w = 960, h = 544;
};

namespace {
SDL_Window g_window;
bool g_keys[SDL_SCANCODE_COUNT] = {};
constexpr const char kUserDir[] = "ux0:data/burnout3/";
}  // namespace

extern "C" {

SDL_Window* SDL_CreateWindow(const char*, int, int, SDL_WindowFlags) { return &g_window; }

SDL_Window* SDL_GetWindowFromID(SDL_WindowID id) { return id == 1 ? &g_window : nullptr; }

bool SDL_GetWindowSize(SDL_Window* window, int* w, int* h) {
    if (w) *w = window ? window->w : 0;
    if (h) *h = window ? window->h : 0;
    return window != nullptr;
}

const bool* SDL_GetKeyboardState(int* numkeys) {
    if (numkeys) *numkeys = SDL_SCANCODE_COUNT;
    return g_keys;
}

// The caller frees it (SDL_free)
char* SDL_GetPrefPath(const char*, const char*) {
    char* p = static_cast<char*>(SDL_malloc(sizeof kUserDir));
    if (p) std::memcpy(p, kUserDir, sizeof kUserDir);
    return p;
}

// As SDL's: the string is SDL's own (the caller does not free it)
const char* SDL_GetUserFolder(SDL_Folder) { return kUserDir; }

Uint64 SDL_GetTicks(void) { return sceKernelGetProcessTimeWide() / 1000u; }
Uint64 SDL_GetTicksNS(void) { return sceKernelGetProcessTimeWide() * 1000u; }
Uint64 SDL_GetPerformanceCounter(void) { return sceKernelGetProcessTimeWide(); }
Uint64 SDL_GetPerformanceFrequency(void) { return 1000000u; }

void SDL_Delay(Uint32 ms) { sceKernelDelayThread(SceUInt(ms) * 1000u); }

void SDL_DelayNS(Uint64 ns) {
    const Uint64 us = ns / 1000u;
    if (us) sceKernelDelayThread(SceUInt(us > 0xFFFFFFFFu ? 0xFFFFFFFFu : us));
}

// SDL's: sleeps to about 1 ms before the deadline, then yields until it
void SDL_DelayPrecise(Uint64 ns) {
    const Uint64 end = sceKernelGetProcessTimeWide() + ns / 1000u;
    Uint64 now = sceKernelGetProcessTimeWide();
    if (end > now + 1000u) {
        const Uint64 us = end - now - 1000u;
        sceKernelDelayThread(SceUInt(us > 0xFFFFFFFFu ? 0xFFFFFFFFu : us));
    }
    while ((now = sceKernelGetProcessTimeWide()) < end) sceKernelDelayThread(0);
}

SDL_PowerState SDL_GetPowerInfo(int* seconds, int* percent) {
    if (seconds) *seconds = -1;
    if (percent) *percent = -1;
    return SDL_POWERSTATE_ON_BATTERY;
}

int SDL_GetNumLogicalCPUCores(void) { return 4; }

}  // extern "C"
