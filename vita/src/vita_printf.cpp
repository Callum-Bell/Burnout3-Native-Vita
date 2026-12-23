// C99 printf length modifiers on the Vita: VitaSDK's newlib is built without _WANT_IO_C99_FORMATS, so %zu, %zd, %td, %jd and
// %hhu are misread (with every argument after them). The link wraps the printf family (vita/CMakeLists.txt); a format with
// one of these modifiers is rewritten before the call: z and t -> l (32-bit here, as long), j -> ll (intmax_t is 64-bit),
// hh -> nothing (a char arrives promoted to int). GCC compiles printf("%s\n", s) / printf("text\n") into puts and
// printf("\n") into putchar, so those are wrapped too and go out through the wrapped vfprintf on stdout.
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <pthread.h>

extern "C" {
int __real_vfprintf(FILE*, const char*, va_list);
int __real_vsnprintf(char*, size_t, const char*, va_list);
int __real_vsprintf(char*, const char*, va_list);
}

namespace {

// True when `f` needs rewriting; then `out` (n bytes) holds the rewritten format (false also when it does not fit)
bool fix(const char* f, char* out, size_t n) {
    if (!f || !std::strchr(f, '%')) return false;
    bool need = false;
    for (const char* p = f; (p = std::strchr(p, '%')) != nullptr;) {
        ++p;
        while (*p && std::strchr("-+ #0'123456789.*", *p)) ++p;
        if (*p == 'z' || *p == 't' || *p == 'j' || (p[0] == 'h' && p[1] == 'h')) { need = true; break; }
        if (*p) ++p;
    }
    if (!need) return false;
    size_t o = 0;
    for (const char* p = f; *p;) {
        if (o + 4 >= n) return false;
        if (*p != '%') { out[o++] = *p++; continue; }
        out[o++] = *p++;
        if (*p == '%') { out[o++] = *p++; continue; }
        while (*p && std::strchr("-+ #0'123456789.*", *p)) {
            if (o + 4 >= n) return false;
            out[o++] = *p++;
        }
        if (*p == 'z' || *p == 't') { out[o++] = 'l'; ++p; }
        else if (*p == 'j') { out[o++] = 'l'; out[o++] = 'l'; ++p; }
        else if (p[0] == 'h' && p[1] == 'h') { p += 2; }
    }
    out[o] = 0;
    return true;
}

}  // namespace

extern "C" int __wrap_vfprintf(FILE* s, const char* f, va_list ap);

// VitaSDK's newlib is built without _RETARGETABLE_LOCKING, so a FILE has no lock: stdout / stderr are shared by every thread
// (_REENT_GLOBAL_STDIO_STREAMS) and concurrent prints corrupt the stream's buffer (heap overruns). Every wrapped entry on
// stdout / stderr holds one recursive mutex (static initialiser: usable before main and in exit's flush); other FILEs pass
// through (each used by one thread).
namespace {
pthread_mutex_t g_out_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
struct OutLock {
    bool held;
    explicit OutLock(FILE* s) : held(s == stdout || s == stderr || s == nullptr) {
        if (held) pthread_mutex_lock(&g_out_lock);
    }
    ~OutLock() {
        if (held) pthread_mutex_unlock(&g_out_lock);
    }
    OutLock(const OutLock&) = delete;
    OutLock& operator=(const OutLock&) = delete;
};
}  // namespace

extern "C" {
int __real_fflush(FILE*);
int __real_fputs(const char*, FILE*);
int __real_fputc(int, FILE*);
size_t __real_fwrite(const void*, size_t, size_t, FILE*);
int __wrap_fflush(FILE* s) {   // fflush(nullptr) flushes every stream: stdout / stderr among them
    OutLock l(s);
    return __real_fflush(s);
}
int __wrap_fputs(const char* t, FILE* s) {
    OutLock l(s);
    return __real_fputs(t, s);
}
int __wrap_fputc(int c, FILE* s) {
    OutLock l(s);
    return __real_fputc(c, s);
}
size_t __wrap_fwrite(const void* p, size_t n, size_t k, FILE* s) {
    OutLock l(s);
    return __real_fwrite(p, n, k, s);
}
}  // extern "C"

namespace {

// (not printf itself: GCC's folding would turn the "%s\n" call back into puts)
int out_stdout(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = __wrap_vfprintf(stdout, f, ap);
    va_end(ap);
    return r;
}

}  // namespace

extern "C" {

int __wrap_vfprintf(FILE* s, const char* f, va_list ap) {
    char b[1024];
    const char* g = fix(f, b, sizeof b) ? b : f;
    OutLock l(s);
    return __real_vfprintf(s, g, ap);
}
int __wrap_vprintf(const char* f, va_list ap) { return __wrap_vfprintf(stdout, f, ap); }
int __wrap_vsnprintf(char* d, size_t n, const char* f, va_list ap) {
    char b[1024];
    return __real_vsnprintf(d, n, fix(f, b, sizeof b) ? b : f, ap);
}
int __wrap_vsprintf(char* d, const char* f, va_list ap) {
    char b[1024];
    return __real_vsprintf(d, fix(f, b, sizeof b) ? b : f, ap);
}
int __wrap_puts(const char* t) {
    const int r = out_stdout("%s\n", t);
    return r < 0 ? EOF : r;
}
int __wrap_putchar(int c) {
    const int r = out_stdout("%c", c);
    return r < 0 ? EOF : int((unsigned char)c);
}
int __wrap_printf(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = __wrap_vfprintf(stdout, f, ap);
    va_end(ap);
    return r;
}
int __wrap_fprintf(FILE* s, const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = __wrap_vfprintf(s, f, ap);
    va_end(ap);
    return r;
}
int __wrap_snprintf(char* d, size_t n, const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = __wrap_vsnprintf(d, n, f, ap);
    va_end(ap);
    return r;
}
int __wrap_sprintf(char* d, const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = __wrap_vsprintf(d, f, ap);
    va_end(ap);
    return r;
}

}  // extern "C"
