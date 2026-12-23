// Profile-guided optimisation, the instrumented build's dump (B3VITA_PGO=gen; vita/PGO.md).
// VitaSDK's libgcov is built without file I/O (inhibit_libc), so the counters never reach .gcda files by themselves. The
// freestanding route instead: units compiled with -fprofile-info-section=gcov_info put a pointer to each unit's gcov_info in
// that section (bounded by __start_gcov_info / __stop_gcov_info), and __gcov_info_to_gcda turns each into its .gcda bytes,
// streamed into ux0:data/burnout3/pgo.stream; on the PC `gcov-tool merge-stream` splits it (vita/tools/pgo_merge.py).
// The counters are plain 64-bit increments (-fprofile-update=single): other threads may lose a count now and then, which
// only blurs the profile (-fprofile-correction smooths it). Nothing here changes what the game computes.
#include <cstddef>
#include <cstdint>

struct gcov_info;
extern "C" {
void __gcov_info_to_gcda(const gcov_info* info, void (*filename_fn)(const char*, void*),
                         void (*dump_fn)(const void*, unsigned, void*), void* (*allocate_fn)(unsigned, void*), void* arg);
void __gcov_filename_to_gcfn(const char* filename, void (*dump_fn)(const void*, unsigned, void*), void* arg);
// the section's bounds (weak: an uninstrumented link has no gcov_info section, and the walk below is then empty)
extern const gcov_info* const __start_gcov_info[] __attribute__((weak));
extern const gcov_info* const __stop_gcov_info[] __attribute__((weak));
}

namespace b3vita {

namespace {
struct Sink {
    void (*fn)(const void*, unsigned, void*);
    void* arg;
};
Sink g_sink;
void sink_bytes(const void* d, unsigned n, void*) { g_sink.fn(d, n, g_sink.arg); }
void sink_name(const char* f, void*) { __gcov_filename_to_gcfn(f, sink_bytes, nullptr); }
// only the value profilers' top-N counters allocate (-fno-profile-values: none); a static block, never the heap
void* sink_alloc(unsigned n, void*) {
    alignas(8) static unsigned char block[1u << 16];
    return n <= sizeof block ? block : nullptr;
}
}  // namespace

// Every instrumented unit's counters, as one gcov stream (the format `gcov-tool merge-stream` reads), through fn.
// Returns the number of units written.
int pgo_stream(void (*fn)(const void*, unsigned, void*), void* arg) {
    g_sink = Sink{fn, arg};
    int units = 0;
    for (const gcov_info* const* i = __start_gcov_info; i && i < __stop_gcov_info; ++i, ++units)
        __gcov_info_to_gcda(*i, sink_name, sink_bytes, sink_alloc, nullptr);
    return units;
}

}  // namespace b3vita

#ifndef B3VITA_PGO_CORE_ONLY   // the core alone: the PC's proof of the route (vita/tools/pgo_toy), with its own sink
#include <psp2/io/fcntl.h>

namespace b3vita {

namespace {
struct FileOut {
    SceUID fd = -1;
    std::size_t used = 0;
    std::uint64_t total = 0;
    bool ok = true;
    unsigned char buf[1u << 16];
    void flush() {
        if (used && fd >= 0 && sceIoWrite(fd, buf, used) != int(used)) ok = false;
        used = 0;
    }
};
void file_bytes(const void* d, unsigned n, void* arg) {
    FileOut& o = *static_cast<FileOut*>(arg);
    const unsigned char* p = static_cast<const unsigned char*>(d);
    o.total += n;
    while (n) {
        if (o.used == sizeof o.buf) o.flush();
        const std::size_t k = n < sizeof o.buf - o.used ? n : sizeof o.buf - o.used;
        for (std::size_t j = 0; j < k; ++j) o.buf[o.used + j] = p[j];
        o.used += k;
        p += k;
        n -= unsigned(k);
    }
}
}  // namespace

// The stream into path (written whole, then renamed over the old one: a run cut short leaves the last complete one).
// Returns the units written, or -1. bytes: the stream's size.
int pgo_dump(const char* path, std::uint64_t* bytes) {
    static FileOut out;   // 64 KB: not on the caller's stack
    char tmp[256];
    std::size_t n = 0;
    while (path[n] && n < sizeof tmp - 5) { tmp[n] = path[n]; ++n; }
    tmp[n++] = '.'; tmp[n++] = 'n'; tmp[n++] = 'e'; tmp[n++] = 'w'; tmp[n] = 0;
    out.fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (out.fd < 0) return -1;
    out.used = 0;
    out.total = 0;
    out.ok = true;
    const int units = pgo_stream(file_bytes, &out);
    out.flush();
    sceIoClose(out.fd);
    out.fd = -1;
    if (bytes) *bytes = out.total;
    if (!out.ok) return -1;
    sceIoRemove(path);
    if (sceIoRename(tmp, path) < 0) return -1;
    return units;
}

}  // namespace b3vita
#endif
