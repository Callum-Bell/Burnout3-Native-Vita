// The Vita's worker placement: a user-core spec, as B3NATIVE_FEED_CORE / B3NATIVE_CAPTURE_CORE / B3NATIVE_PREP_CORE take it.
// One digit 0..3: that core. Several digits ("13"): those cores together in one affinity mask, so the kernel runs the
// thread on whichever is free at its priority (a worker may use another core's idle time below that core's main thread).
// Anything else (-1): no pin. Header only; no platform calls (the callers apply the mask).
#ifndef B3LIVE_CORE_MASK_H
#define B3LIVE_CORE_MASK_H

namespace b3live {

struct CoreSpec {
    unsigned mask = 0;   // SCE_KERNEL_CPU_MASK_USER_n bits (0x10000 << n); 0: no pin
    int first = -1;      // the first core named (-1: none)
    int count = 0;       // cores named
};

// `s`: the variable's value (null or empty: `dflt`)
inline CoreSpec core_spec(const char* s, const char* dflt) {
    if (s == nullptr || *s == 0) s = dflt;
    CoreSpec c;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '3') return CoreSpec{};   // "-1" and the like: no pin
        const unsigned bit = 0x10000u << (*p - '0');
        if (c.mask & bit) continue;
        c.mask |= bit;
        if (c.first < 0) c.first = *p - '0';
        ++c.count;
    }
    return c;
}

// the cores of a mask as text ("1+3"), for the placement lines
inline const char* core_text(unsigned mask, char (&buf)[16]) {
    int n = 0;
    for (int k = 0; k < 4; ++k)
        if (mask & (0x10000u << k)) {
            if (n) buf[n++] = '+';
            buf[n++] = char('0' + k);
        }
    if (!n) { buf[n++] = '-'; }
    buf[n] = 0;
    return buf;
}

}  // namespace b3live

// the calling thread's name in the meter's thread map (vita_main.cpp b3vita_thread_label, the "th" lines'
// T<n>=<name>; weak: absent in other programs and off the Vita)
#if defined(__vita__)
extern "C" __attribute__((weak)) void b3vita_thread_label(const char* label);
namespace b3live {
inline void thread_label(const char* l) {
    if (b3vita_thread_label) b3vita_thread_label(l);
}
}  // namespace b3live
#else
namespace b3live {
inline void thread_label(const char*) {}
}  // namespace b3live
#endif

#endif
