#pragma once
// B3NATIVE_HOOK_ENVCACHE=1 (default 0) caches the environment reads native_play's VBlank hook and the menu / race queries
// make every VBlank (race_time_row_wanted, extras_wanted, game_options_wanted, traffic_check_wanted, photo_row_wanted, ...):
// on the Vita each getenv walks the whole environment (~200 keys) with a string compare a key.
//   B3_ENVC("NAME")   the value of $NAME (getenv's pointer or null). Off: std::getenv. On: each call site keeps the pointer
//                     it read and reads again only after envc::invalidate() (the generation moved on).
// Every runtime setenv / unsetenv / putenv calls envc::invalidate() (native_play.cpp env_set / env_unset, the game view's
// set_env); the start-up sets run before the first read. Host-only (exact).
#include <atomic>
#include <cstdlib>

namespace b3live {
namespace envc {

inline bool on() {
    static const bool v = [] {
        const char* e = std::getenv("B3NATIVE_HOOK_ENVCACHE");
        return e && e[0] == '1' && !e[1];
    }();
    return v;
}
inline std::atomic<unsigned>& generation() {
    static std::atomic<unsigned> g{1u};
    return g;
}
// the environment changed (a runtime setenv / unsetenv): every site reads again
inline void invalidate() { generation().fetch_add(1u, std::memory_order_acq_rel); }

struct Site {
    std::atomic<const char*> val{nullptr};
    std::atomic<unsigned> gen{0u};   // the generation `val` was read at (0: never)
};
inline const char* get(Site& s, const char* name) {
    if (!on()) return std::getenv(name);
    const unsigned g = generation().load(std::memory_order_acquire);
    if (s.gen.load(std::memory_order_acquire) == g) return s.val.load(std::memory_order_relaxed);
    const char* v = std::getenv(name);
    s.val.store(v, std::memory_order_relaxed);
    s.gen.store(g, std::memory_order_release);
    return v;
}

// the same for a name passed in (extra_on's switch): a site per distinct name pointer (string literals), 32 of them; past
// that, getenv as before
inline const char* get_any(const char* name) {
    if (!on() || !name) return name ? std::getenv(name) : nullptr;
    struct Slot {
        std::atomic<const char*> key{nullptr};
        Site s;
    };
    static Slot t[32];
    for (Slot& x : t) {
        const char* k = x.key.load(std::memory_order_acquire);
        if (!k) {
            const char* expect = nullptr;
            if (x.key.compare_exchange_strong(expect, name, std::memory_order_acq_rel)) return get(x.s, name);
            k = expect;
        }
        if (k == name) return get(x.s, name);
    }
    return std::getenv(name);
}

}  // namespace envc
}  // namespace b3live

// a cached getenv for one call site (NAME: a string literal)
#define B3_ENVC(name) ([]() -> const char* { static ::b3live::envc::Site b3_envc_site_; return ::b3live::envc::get(b3_envc_site_, name); }())
