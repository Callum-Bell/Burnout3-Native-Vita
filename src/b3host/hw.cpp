// The b3hw hooks (include/b3hw/hw.h, the hardware-hook decision): port-track C calls them where the retail asm touches
// EE hardware; the bound backend performs them (native: the platform's model; the backend's own slow path).
#include "b3hw/hw.h"

#include "b3host/host.h"
#include "b3live/clock.h"        // B3NATIVE_RWKICK_SPLIT: the wait's wall time
#include "b3live/game_waits.h"   // the game-thread wait meter over the wait

#include <cstdio>
#include <cstdlib>
#include <cstring>

// what the host is doing for the game thread, for the Vita's sampler (vita/src/vita_main.cpp): 0 game code, 1 a b3hw
// access (with whatever the model runs inside it: DMA completions, the interrupt handlers they deliver).
extern "C" {
volatile int b3host_phase = 0;
}
namespace {
struct HwPhase {
    int saved;
    HwPhase() : saved(b3host_phase) { b3host_phase = 1; }
    ~HwPhase() { b3host_phase = saved; }
};
}  // namespace

extern "C" void b3hw_write(std::uint32_t address, unsigned width, std::uint64_t lo, std::uint64_t hi) {
    HwPhase phase;
    if (width != 4 && width != 8 && width != 16) b3host::fatal("b3hw_write: width must be 4, 8 or 16");
    std::uint8_t d[16];
    std::memcpy(d, &lo, 8);
    std::memcpy(d + 8, &hi, 8);
    if (auto* t = b3host::detail::g_hw_trace) t->push_back({address, width, true, lo, width == 16 ? hi : 0});
    b3host::backend().hw_write(address, width, d);
}

extern "C" std::uint64_t b3hw_read(std::uint32_t address, unsigned width) {
    HwPhase phase;
    if (width != 4 && width != 8) b3host::fatal("b3hw_read: width must be 4 or 8");
    std::uint64_t v = 0;
    b3host::backend().hw_read(address, width, &v);
    if (width == 4) v = static_cast<std::uint32_t>(v);
    if (auto* t = b3host::detail::g_hw_trace) t->push_back({address, width, false, v, 0});
    return v;
}

extern "C" void b3hw_di(void) { HwPhase phase; b3host::backend().set_interrupts_enabled(false); }
extern "C" void b3hw_ei(void) { HwPhase phase; b3host::backend().set_interrupts_enabled(true); }
extern "C" int b3hw_eie(void) { return b3host::backend().interrupts_enabled() ? 1 : 0; }
// a busy-wait in port-track code (RW's _rwDMAForceBufferSwap) tells the host it is idle: b3host::g_idle_hook, when an
// interactive host set one (native_play: jump the virtual clock to the next event)
//   "[b3native] RWKICK at VBlank N (B3NATIVE_RWKICK_SPLIT 1; GAME_WAITS g): waits W (+w), passes
namespace {
namespace gw = b3live::game_waits;
struct KickSplit {
    unsigned long long waited = 0, pass_disp = 0, pass_pkt = 0, wait_ns = 0, max_ns = 0;
    unsigned long long ns[gw::kCount] = {}, n[gw::kCount] = {};
};
KickSplit g_kick_split;
struct KickOpen {   // the wait in progress (the game thread's)
    bool on = false;
    std::uint32_t flip = 0;
    unsigned long long t0 = 0, t_last = 0;
    unsigned long long ns0[gw::kCount] = {}, n0[gw::kCount] = {}, ns1[gw::kCount] = {}, n1[gw::kCount] = {};
};
KickOpen g_kick_open;
int kick_split_on() {
    static const int v = [] { const char* e = std::getenv("B3NATIVE_RWKICK_SPLIT"); return e && *e == '1' ? 1 : 0; }();
    return v;
}
void kick_meter(unsigned long long (&ns)[gw::kCount], unsigned long long (&n)[gw::kCount]) {
    for (int k = 0; k < gw::kCount; ++k) {
        ns[k] = gw::g_meter.ns[k].load(std::memory_order_relaxed);
        n[k] = gw::g_meter.n[k].load(std::memory_order_relaxed);
    }
}
void kick_close() {
    KickOpen& o = g_kick_open;
    if (!o.on) return;
    o.on = false;
    KickSplit& ks = g_kick_split;
    const unsigned long long w = o.t_last - o.t0;
    ++ks.waited;
    ks.wait_ns += w;
    if (w > ks.max_ns) ks.max_ns = w;
    for (int k = 0; k < gw::kCount; ++k) {
        ks.ns[k] += o.ns1[k] - o.ns0[k];
        ks.n[k] += o.n1[k] - o.n0[k];
    }
}
}  // namespace

extern "C" void b3hw_idle_wait(void) {
    if (!kick_split_on()) {
        if (b3host::g_idle_hook) b3host::g_idle_hook();
        return;
    }
    KickOpen& o = g_kick_open;
    const std::uint32_t disp = b3host::load<std::uint32_t>(0x004E2838u), flip = b3host::load<std::uint32_t>(0x004E283Cu);
    const unsigned long long t = b3live::clock_ns();
    if (!o.on || flip != o.flip || t - o.t_last > 200000u) {   // a new wait (the last one closed)
        kick_close();
        o.on = true;
        o.flip = flip;
        o.t0 = t;
        kick_meter(o.ns0, o.n0);
    }
    if (disp != flip) ++g_kick_split.pass_disp;
    else ++g_kick_split.pass_pkt;   // (the loop only calls here while waiting: rwDMAPktBase != 0)
    if (b3host::g_idle_hook) b3host::g_idle_hook();
    o.t_last = b3live::clock_ns();
    kick_meter(o.ns1, o.n1);
}

// the line (native_play, every 300 game VBlanks; nothing when the switch is off). The wait in progress (the line can be
// printed from inside it: the VBlank hook runs in the idle hook) counts in the next line.
extern "C" void b3rw_kick_split_line(unsigned long long vblank) {
    if (!kick_split_on()) return;
    static KickSplit last;
    const KickSplit& s = g_kick_split;
    unsigned long long d[gw::kCount], c[gw::kCount];
    for (int k = 0; k < gw::kCount; ++k) {
        d[k] = s.ns[k] - last.ns[k];
        c[k] = s.n[k] - last.n[k];
    }
    const unsigned long long dwait = s.wait_ns - last.wait_ns, dwaited = s.waited - last.waited;
    const unsigned long long in_hook = d[gw::kLagBound] + d[gw::kPacer] + d[gw::kFeedFull];
    const unsigned long long hook_rest = d[gw::kHook] > in_hook ? d[gw::kHook] - in_hook : 0;
    const unsigned long long metered = d[gw::kHook] + d[gw::kCapQueue] + d[gw::kCapJoin] + d[gw::kAudioJoin] + d[gw::kMovie];
    const unsigned long long outside = dwait > metered ? dwait - metered : 0;
    auto ms = [](unsigned long long ns) { return double(ns) / 1e6; };
    std::printf("[b3native] RWKICK at VBlank %llu (B3NATIVE_RWKICK_SPLIT 1; GAME_WAITS %d): waits %llu (+%llu), passes: dispatcher "
                "behind %llu (+%llu), packet in flight %llu (+%llu); wait %.1f ms (+%.1f ms; %.2f ms a wait, max %.2f ms); of the "
                "window's wait: hook %.1f ms (%llu VBlanks; lag bound %.1f (%llu), pacer %.1f (%llu), feed full %.1f, hook rest %.1f), "
                "capture queue %.1f ms (%llu), capture join %.1f ms (%llu), audio join %.1f ms (%llu), movie %.1f ms, outside the "
                "meters %.1f ms\n",
                vblank, gw::level(), s.waited, dwaited, s.pass_disp, s.pass_disp - last.pass_disp, s.pass_pkt,
                s.pass_pkt - last.pass_pkt, ms(s.wait_ns), ms(dwait), dwaited ? ms(dwait) / double(dwaited) : 0.0, ms(s.max_ns),
                ms(d[gw::kHook]), c[gw::kHook], ms(d[gw::kLagBound]), c[gw::kLagBound], ms(d[gw::kPacer]), c[gw::kPacer],
                ms(d[gw::kFeedFull]), ms(hook_rest), ms(d[gw::kCapQueue]), c[gw::kCapQueue], ms(d[gw::kCapJoin]), c[gw::kCapJoin],
                ms(d[gw::kAudioJoin]), c[gw::kAudioJoin], ms(d[gw::kMovie]), ms(outside));
    std::fflush(stdout);
    last = s;
    g_kick_split.max_ns = 0;   // the max is the window's
}
extern "C" std::uint32_t b3hw_cop0_count(void) { return b3host::backend().cop0_count(); }
