// memcpy, memmove and memset of 256 bytes or more through the system library's own routines (sceClibMemcpy, sceClibMemmove,
// sceClibMemset), smaller ones through newlib's. The link wraps the three (cmake/BurnoutVita.cmake, B3_VITA_MEMCPY_WRAP);
// newlib's stay reachable as __real_*. newlib's memcpy is slow for copies out of the cache. B3_VITA_MEMCPY=0 (env.txt,
// applied by main) keeps newlib's for every size after that.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <psp2/kernel/clib.h>

extern "C" {
void *__real_memcpy(void *dst, const void *src, size_t n);
void *__real_memmove(void *dst, const void *src, size_t n);
void *__real_memset(void *dst, int c, size_t n);
}

namespace
{
constexpr size_t kMin = 256;
// 1 the system routines (from the first call: the process's start zeroes memory through memset before main, so nothing
// here may read the environment), 0 newlib's (burnout_vita_memcpy_configure, after env.txt)
int g_mode = 1;
inline bool systemOn() { return g_mode == 1; }
} // namespace

// main, after env.txt: B3_VITA_MEMCPY=0 keeps newlib's for every size
extern "C" void burnout_vita_memcpy_configure()
{
    const char *e = std::getenv("B3_VITA_MEMCPY");
    g_mode = (e && e[0] == '0') ? 0 : 1;
}

extern "C" {
void *__wrap_memcpy(void *dst, const void *src, size_t n)
{
    if (n >= kMin && systemOn())
        return sceClibMemcpy(dst, src, n);
    return __real_memcpy(dst, src, n);
}
void *__wrap_memmove(void *dst, const void *src, size_t n)
{
    if (n >= kMin && systemOn())
        return sceClibMemmove(dst, src, n);
    return __real_memmove(dst, src, n);
}
void *__wrap_memset(void *dst, int c, size_t n)
{
    if (n >= kMin && systemOn())
        return sceClibMemset(dst, c, n);
    return __real_memset(dst, c, n);
}
}
