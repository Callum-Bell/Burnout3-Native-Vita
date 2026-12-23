// A fast path for thread_local on the Vita. VitaSDK's GCC emulates TLS: every access calls libgcc's __emutls_get_address,
// a long chain ending in sceKernelGetTLSAddr(0x89) and a walk of the thread's key list. The port touches thread_locals on
// every dispatched call. Linked with --wrap=__emutls_get_address. With B3VITA_TLS_FAST=1 (vita_main.cpp sets g_tls_fast
// before the game starts) each thread keeps its own table, index -> address, in TLS key slot kKey (unused by VitaSDK, which
// uses 0x89; checked free and zeroed for new threads on the device): a hit is a coprocessor register read and three loads.
// A miss asks libgcc and fills the table. The addresses are stable for the thread's life; the table is freed and the slot
// cleared at the thread's exit (a pthread key destructor).
#include <psp2/kernel/threadmgr.h>

#include <pthread.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace b3vita {
bool g_tls_fast = false;
}

namespace {

struct EmutlsObject {   // libgcc's __emutls_object
    std::uintptr_t size;
    std::uintptr_t align;
    std::uintptr_t index;   // loc.offset: 0 until the object's first access anywhere, then its 1-based index
    void* templ;
};

constexpr int kKey = 0x8B;

pthread_key_t g_exit_key;
pthread_once_t g_once = PTHREAD_ONCE_INIT;

// The slot without the library call: sceKernelGetTLSAddr(k) is TPIDRURO - 2048 + 4 k. tls_fast_check() compares the two at
// start; on a mismatch the fast path stays off.
inline void** volatile* slot() {
    std::uintptr_t tp;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
    return reinterpret_cast<void** volatile*>(tp - 2048 + 4 * kKey);
}

void on_thread_exit(void* table) {
    void** volatile* s = slot();
    if (s && *s == table) *s = nullptr;
    std::free(table);
}
void make_exit_key() { pthread_key_create(&g_exit_key, on_thread_exit); }

}  // namespace

namespace b3vita {
// true when the computed slot is the kernel's (vita_main.cpp turns the fast path on only then)
bool tls_fast_check() { return static_cast<void*>(const_cast<void***>(slot())) == sceKernelGetTLSAddr(kKey); }
}

extern "C" void* __real___emutls_get_address(EmutlsObject* o);

extern "C" void* __wrap___emutls_get_address(EmutlsObject* o) {
    if (!b3vita::g_tls_fast) return __real___emutls_get_address(o);
    void** volatile* s = slot();
    void** table = *s;
    const std::uintptr_t i = o->index;
    if (i != 0 && table && i < reinterpret_cast<std::uintptr_t>(table[0])) {
        if (void* p = table[i]) return p;
    }
    // miss: libgcc's answer, remembered (table[0] = the table's capacity)
    void* p = __real___emutls_get_address(o);
    const std::uintptr_t idx = o->index;
    if (idx == 0) return p;
    const std::uintptr_t cap = table ? reinterpret_cast<std::uintptr_t>(table[0]) : 0;
    if (idx >= cap) {
        const std::uintptr_t n = idx + 32;
        void** grown = static_cast<void**>(std::calloc(n, sizeof(void*)));
        if (!grown) return p;
        if (table) {
            std::memcpy(grown, table, cap * sizeof(void*));
            std::free(table);
        }
        grown[0] = reinterpret_cast<void*>(n);
        table = grown;
        *s = table;
        pthread_once(&g_once, make_exit_key);
        pthread_setspecific(g_exit_key, table);
    }
    table[idx] = p;
    return p;
}
