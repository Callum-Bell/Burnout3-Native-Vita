// vu0_unit.cpp -- see vu0_unit.h and platform_vu0.h.
#include "vu0_unit.h"

#include "sha256.h"
#include "vu0_spec323.h"
#include "../../gen/native/vu0/vu0_spec_gen.h"
#include "b3host/dataflow.h"   // B3_DATAFLOW (off: nothing)
#include "b3host/fenv.h"
#include "b3host/host.h"

#if !defined(B3_VU0_INTERP)
#define B3_VU0_INTERP 0
#endif
#if B3_VU0_INTERP
#include "b3asset/vif.h"
#include "b3asset/vu1.h"
#include "hw_model_dev.h"   // the dev DMA chain walker (H4's check against the SHA-256 path)
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <optional>

// native mode N4a / N4b: host-float kernels for image 004787D0's entries in place of the generated program
// (src/native/vu0_native.h); the native eboot's stages VU0A (323 / 330) and VU0B (0 / 5 / 113 / 114 / 170 / 123) only
#if (defined(B3NM_VU0A) && B3NM_VU0A) || (defined(B3NM_VU0B) && B3NM_VU0B)
#define B3_VU0_NATIVE_KERNELS 1
#include "../../gen/native/vu0/vu0_native_gen.h"
#include "../../gen/native/vu0/vu0_lazy_gen.h"   // L60 WP-7(b): tools/native/vu0_lazy.py
#include <atomic>
#include <cstdio>
#else
#define B3_VU0_NATIVE_KERNELS 0
#endif

namespace b3native {
namespace {
#if B3_VU0_NATIVE_KERNELS
// B3NM_VU0_ENTRIES: unset = every kernel this build has; "0" = none; else a comma list of entries ("0,5,323")
bool native_selected(unsigned entry) {
    const char* e = std::getenv("B3NM_VU0_ENTRIES");
    if (!e || !*e) return true;
    if (std::strcmp(e, "0") == 0) return false;
    for (const char* p = e; *p;) {
        char* end = nullptr;
        const unsigned long v = std::strtoul(p, &end, 10);
        if (end == p) break;
        if (v == entry) return true;
        p = *end == ',' ? end + 1 : end;
        if (*end && *end != ',') break;
    }
    return false;
}
// L60 WP-7(b) (crash game thread): B3NM_VU0_LAZY=1: the path-specialised kernels of gen/native/vu0/vu0_lazy_gen.h
int lazy_mode() {
    static const int v = [] { const char* e = std::getenv("B3NM_VU0_LAZY"); return e && *e ? std::atoi(e) : 1; }();   // default 1 (1.77M compared, 0 differ; hashes agree)
    return v;
}
std::atomic<unsigned long long> g_lazy_checked{0}, g_lazy_diffs{0};
template <unsigned K>
unsigned lazy_checked(b3asm::State& s, vu0aot::Core& c, std::uint32_t* data) {
    const vu0native::LazyKernel& k = vu0native::kLazyKernels[K];
    b3asm::State s2 = s;
    vu0aot::Core c2 = c;
    const unsigned n = k.native(s, c, data);
    const unsigned n2 = k.fn(s2, c2, data);
    g_lazy_checked.fetch_add(1, std::memory_order_relaxed);
    if (n != n2 || c.mac != c2.mac || std::memcmp(&s, &s2, sizeof s) != 0) {
        if (g_lazy_diffs.fetch_add(1, std::memory_order_relaxed) < 20)
            std::fprintf(stderr, "vu0: WP-7 lazy kernel entry %u differs from the native one (%u / %u pairs, MAC %08X / %08X)\n", k.entry, n, n2,
                         c.mac, c2.mac);
    }
    return n;
}
using LazyFn = unsigned (*)(b3asm::State&, vu0aot::Core&, std::uint32_t*);
constexpr LazyFn kLazyChecked[] = {&lazy_checked<0>, &lazy_checked<1>};   // one per kLazyKernels row (its last: the end)
bool is_native_kernel(unsigned (*fn)(b3asm::State&, vu0aot::Core&, std::uint32_t*)) {
    for (const auto& k : vu0native::kKernels)
        if (k.fn && k.fn == fn) return true;
    if (lazy_mode() > 0) {   // L60 WP-7(b): host floats as well
        for (const auto& k : vu0native::kLazyKernels)
            if (k.fn && k.fn == fn) return true;
        for (LazyFn f : kLazyChecked)
            if (f == fn) return true;
    }
    return false;
}
#endif

std::string hex(std::uint32_t x) {
    char b[16];
    std::snprintf(b, sizeof b, "%08X", x);
    return b;
}
const char* const kNoInterp = "this build has no VU0 interpreter (the shipped game runs the generated programs only; "
                              "a dev build with it: make VU0_INTERP=1)";

Vu0Unit::Timing timing_from_env() {
    const char* e = std::getenv("B3_VU0_TIMING");
    if (!e || !*e || std::strcmp(e, "pair") == 0) return Vu0Unit::Timing::kPair;
    if (std::strcmp(e, "hw") == 0) return Vu0Unit::Timing::kHw;
    if (std::strcmp(e, "both") == 0) return Vu0Unit::Timing::kBoth;
    b3host::fatal(std::string("vu0: B3_VU0_TIMING: unknown value ") + e + " (pair, hw, both)");
}
Vu0Unit::Aot aot_from_env() {
    const char* e = std::getenv("B3_VU0_AOT");
    // without the interpreter the generated programs are the only way; with it, 0 stays the default (native_boot,
    // mini_check: the reference) and native_play sets 1
    if (!e || !*e) return B3_VU0_INTERP ? Vu0Unit::Aot::kOff : Vu0Unit::Aot::kOn;
    if (std::strcmp(e, "1") == 0) return Vu0Unit::Aot::kOn;
    Vu0Unit::Aot a;
    if (std::strcmp(e, "0") == 0) a = Vu0Unit::Aot::kOff;
    else if (std::strcmp(e, "check") == 0) a = Vu0Unit::Aot::kCheck;
    else b3host::fatal(std::string("vu0: B3_VU0_AOT: unknown value ") + e + " (0, 1, check)");
    if (!B3_VU0_INTERP) b3host::fatal(std::string("vu0: B3_VU0_AOT=") + e + " needs the interpreter: " + kNoInterp);
    return a;
}

// the register files as block copies (were loops of word copies: ~400 instructions a launch, 3,500 launches a race
// frame); the same values (both sides are contiguous: 32 x 16 bytes of VF, 16 x 2 bytes of VI)
static_assert(sizeof(vu0aot::Core::vf) == sizeof(b3asm::State::vf) && sizeof(b3asm::State::vf[0]) == 16);
static_assert(sizeof(vu0aot::Core::vi) == sizeof(b3asm::State::vi) && sizeof(b3asm::State::vi[0]) == 2);
static_assert(std::is_trivially_copyable_v<std::remove_all_extents_t<decltype(b3asm::State::vf)>>);
void regs_in(vu0aot::Core& c, const b3asm::State& s) {
    // B3_DATAFLOW (off: nothing): these copies are not the launch's reads; the tracker moves the registers' shadow
    B3_DATAFLOW_SUSPEND;
    B3_DATAFLOW_DO(b3dataflow::vu0_regs_in(&c, &s));
    std::memcpy(c.vf, s.vf, sizeof c.vf);
    c.vf[0][0] = c.vf[0][1] = c.vf[0][2] = 0;
    c.vf[0][3] = 0x3F800000u;
    std::memcpy(c.vi, s.vi, sizeof c.vi);
    c.vi[0] = 0;
    for (unsigned l = 0; l < 4; ++l) c.acc[l] = s.acc.w[l];
    c.I = s.i;
    c.Q = s.q;
    c.R = s.r;
}
void regs_out(const vu0aot::Core& c, b3asm::State& s) {
    B3_DATAFLOW_SUSPEND;   // as regs_in
    B3_DATAFLOW_DO(b3dataflow::vu0_regs_out(&c, &s));
    std::memcpy(&s.vf[1], &c.vf[1], 31 * sizeof s.vf[0]);
    std::memcpy(&s.vi[1], &c.vi[1], 15 * sizeof s.vi[0]);
    for (unsigned l = 0; l < 4; ++l) s.acc.w[l] = c.acc[l];
    s.i = c.I;
    s.q = c.Q;
    s.r = c.R;
}

// one 64-bit hash of the whole micro memory (the lookup cache's key; a miss is settled by SHA-256)
std::uint64_t fnv64(const std::uint8_t* p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t k = 0; k + 8 <= n; k += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + k, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

#if B3_VU0_INTERP
template <class A, class B>
void copy_arch(const A& from, B& to) {
    std::memcpy(to.vf, from.vf, sizeof to.vf);
    std::memcpy(to.vi, from.vi, sizeof to.vi);
    std::memcpy(to.acc, from.acc, sizeof to.acc);
    to.I = from.I; to.Q = from.Q; to.P = from.P; to.R = from.R;
    to.mac = from.mac; to.status = from.status; to.clip = from.clip;
}
#endif

// the architectural state two runs of a launch can differ in: the first difference, or "" when equal
template <class A, class B>
std::string first_difference(const A& a, const std::uint32_t* am, const B& b, const std::uint32_t* bm) {
    for (unsigned r = 1; r < 32; ++r)
        for (unsigned l = 0; l < 4; ++l)
            if (a.vf[r][l] != b.vf[r][l]) return "vf" + std::to_string(r) + "[" + std::to_string(l) + "] " + hex(a.vf[r][l]) + " vs " + hex(b.vf[r][l]);
    for (unsigned r = 1; r < 16; ++r)
        if (a.vi[r] != b.vi[r]) return "vi" + std::to_string(r) + " " + hex(a.vi[r]) + " vs " + hex(b.vi[r]);
    for (unsigned l = 0; l < 4; ++l)
        if (a.acc[l] != b.acc[l]) return "acc[" + std::to_string(l) + "]";
    if (a.Q != b.Q) return "Q " + hex(a.Q) + " vs " + hex(b.Q);
    if (a.I != b.I) return "I";
    if (a.P != b.P) return "P";
    if (a.R != b.R) return "R";
    if (a.mac != b.mac) return "MAC " + hex(a.mac) + " vs " + hex(b.mac);
    // vu0flags: STATUS's I / D bits and their sticky copies (DIV / SQRT / RSQRT); its Z S U O bits and theirs are not
    // kept up by the generated programs' unobservable flag pushes
    if ((a.status & 0xC30u) != (b.status & 0xC30u)) return "STATUS " + hex(a.status) + " vs " + hex(b.status);
    if (a.clip != b.clip) return "CLIP " + hex(a.clip) + " vs " + hex(b.clip);
    for (unsigned k = 0; k < 256 * 4; ++k)
        if (am[k] != bm[k]) return "data qword " + std::to_string(k / 4) + " lane " + std::to_string(k % 4);
    if (a.tpc != b.tpc) return "tpc " + std::to_string(a.tpc) + " vs " + std::to_string(b.tpc);
    return "";
}

// the generated program's float operations on the host's unit (b3fp::vufast / hw: ps2float_hw.h)
void run_generated(const vu0aot::Image& img, vu0aot::Core& c, std::uint32_t* data, std::uint32_t entry) {
    [[maybe_unused]] std::optional<b3host::Ps2FloatEnv> fenv;
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (b3fp::vufast::kHw) fenv.emplace();
#endif
    if (!img.run(c, data, entry)) b3host::fatal(std::string("vu0: generated program ") + img.name + ": entry " + std::to_string(entry) + " refused");
}
// a specialised launch (the hand-written entry 323, vu0_spec323.h, or a generated one, gen/native/vu0/vu0_spec_gen.h)
// under the same float environment as run_generated; its pair count
unsigned hand_004787D0_323(b3asm::State& s, vu0aot::Core& c, std::uint32_t*) { return vu0spec::run_004787D0_323(s, c); }
unsigned hand_004787D0_330(b3asm::State& s, vu0aot::Core& c, std::uint32_t*) { return vu0spec::run_004787D0_330(s, c); }
// a specialised entry's slot in Vu0Unit::spec_fn_ (image 004839E0 at 512 + entry)
unsigned spec_slot(const char* image, unsigned entry) { return (std::strcmp(image, "004839E0") == 0 ? 512u : 0u) + (entry & 511u); }
// the hand versions (vu0_spec323.h: the frustum entries, whose generated forms unroll both passes: ~3x the code)
Vu0Unit::SpecFn hand_spec(unsigned long e) { return e == 323 ? hand_004787D0_323 : e == 330 ? hand_004787D0_330 : nullptr; }
unsigned run_spec(unsigned (*fn)(b3asm::State&, vu0aot::Core&, std::uint32_t*), b3asm::State& s, vu0aot::Core& c, std::uint32_t* data) {
#if B3_VU0_NATIVE_KERNELS
    if (is_native_kernel(fn)) return fn(s, c, data);   // host floats in the thread's own mode: no environment switch
#endif
    [[maybe_unused]] std::optional<b3host::Ps2FloatEnv> fenv;
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (b3fp::vufast::kHw) fenv.emplace();
#endif
    return fn(s, c, data);
}
// B3NATIVE_VU0_FAST: run_spec for a kernel already known not to be a native / lazy one (FastSlot::native false)
unsigned run_spec_env(unsigned (*fn)(b3asm::State&, vu0aot::Core&, std::uint32_t*), b3asm::State& s, vu0aot::Core& c, std::uint32_t* data) {
    [[maybe_unused]] std::optional<b3host::Ps2FloatEnv> fenv;
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (b3fp::vufast::kHw) fenv.emplace();
#endif
    return fn(s, c, data);
}
// B3_VU0_SPEC_CHECK=1: with B3_VU0_SPEC=1, the specialised launches are compared with the generated program (read once)
bool spec_check_from_env() {
    static const bool on = [] { const char* e = std::getenv("B3_VU0_SPEC_CHECK"); return e && std::strcmp(e, "1") == 0; }();
    return on;
}
}  // namespace

#if B3_VU0_INTERP
const bool Vu0Unit::kHasInterpreter = true;
// a build without the generated programs (mini_check, test programs) links this empty table; only interpreter builds
// may (without the interpreter the strong one in gen/native/vu0/vu0_aot_gen.cpp must be linked)
__attribute__((weak)) const vu0aot::Image* vu0aot::images(unsigned* n) { *n = 0; return nullptr; }

// the shared VU core with VU0's sizes, run on copies of the settled state (Vu0Unit::st_) and the data memory
struct Vu0Unit::Interp {
    b3asset::VuMemory mem, alt_mem;
    b3asset::VuMicroprogram prog;
    std::uint64_t prog_gen = 0;
    b3asset::Vu1 core{mem};
    std::unique_ptr<b3asset::Vu1> alt;   // B3_VU0_TIMING=both: the stall model on a copy
    Interp(bool pair_timing, bool both) {
        core.pc_mask = 511;
        core.qw_mask = 255;
        core.pair_timing = pair_timing;
        if (both) {
            alt = std::make_unique<b3asset::Vu1>(alt_mem);
            alt->pc_mask = 511;
            alt->qw_mask = 255;
            alt->pair_timing = false;
        }
    }
    void load(const std::uint8_t* micro, std::uint64_t gen) {
        if (prog_gen == gen) return;
        for (unsigned k = 0; k < 512; ++k) {
            std::memcpy(&prog.lower[k], micro + 8 * k, 4);
            std::memcpy(&prog.upper[k], micro + 8 * k + 4, 4);
        }
        prog.loaded = 512;
        prog_gen = gen;
    }
};
#else
const bool Vu0Unit::kHasInterpreter = false;
struct Vu0Unit::Interp {};
#endif

Vu0Unit::Vu0Unit() : Vu0Unit(timing_from_env()) {}
Vu0Unit::Vu0Unit(Timing t) : timing_(t) {
    aot_ = aot_from_env();
    set_spec_entries(std::getenv("B3_VU0_SPEC"));
    spec_check_ = spec_check_from_env();
    {
        unsigned n = 0;
        const vu0aot::Image* im = vu0aot::images(&n);
        for (unsigned k = 0; k < n; ++k) {
            if (!spec_img_ && std::strcmp(im[k].name, "004787D0") == 0 && im[k].pairs > 447u) spec_img_ = &im[k];
            if (!spec_img_b_ && std::strcmp(im[k].name, "004839E0") == 0) spec_img_b_ = &im[k];   // the spline image
        }
    }
#if B3_VU0_NATIVE_KERNELS
    // native mode: the kernels take their entries of image 004787D0 (over B3_VU0_SPEC's choice for those entries)
    if (spec_img_ && aot_ == Aot::kOn)
        for (const auto& k : vu0native::kKernels)
            if (k.fn && std::strcmp(k.image, spec_img_->name) == 0 && native_selected(k.entry)) {
                spec_fn_[k.entry & 511u] = k.fn;
                spec_ = true;
            }
    // L60 WP-7(b): B3NM_VU0_LAZY (above) over the native kernels it was made from (where those took their entry)
    if (spec_img_ && aot_ == Aot::kOn && lazy_mode() > 0) {
        static_assert(sizeof vu0native::kLazyKernels / sizeof vu0native::kLazyKernels[0] == sizeof kLazyChecked / sizeof kLazyChecked[0] + 1,
                      "vu0_unit.cpp: kLazyChecked needs a slot per lazy kernel");
        unsigned i = 0;
        for (const auto& k : vu0native::kLazyKernels) {
            if (k.fn && std::strcmp(k.image, spec_img_->name) == 0 && spec_fn_[k.entry & 511u] == k.native)
                spec_fn_[k.entry & 511u] = lazy_mode() == 2 && i < sizeof kLazyChecked / sizeof kLazyChecked[0] ? kLazyChecked[i] : k.fn;
            ++i;
        }
    }
#endif
    if (aot_ != Aot::kOff && timing_ != Timing::kPair)
        b3host::fatal("vu0: the generated programs (B3_VU0_AOT=1 / check) reproduce the pair timing only (B3_VU0_TIMING=pair)");
#if B3_VU0_INTERP
    interp_ = std::make_unique<Interp>(timing_ != Timing::kHw, timing_ == Timing::kBoth);
#else
    if (timing_ != Timing::kPair) b3host::fatal(std::string("vu0: B3_VU0_TIMING=hw / both needs the interpreter: ") + kNoInterp);
#endif
    update_triclip_ok();
    // WP3 B3NATIVE_VU0_FAST (vu0_unit.h call_fast): on with the generated programs, no compare of specialised launches,
    // no comparing lazy wrapper (B3NM_VU0_LAZY=2), no per-entry statistics (B3_VU0_STATS=1)
    {
        const char* f = std::getenv("B3NATIVE_VU0_FAST");
        const char* st = std::getenv("B3_VU0_STATS");
        bool on = f && std::strcmp(f, "1") == 0 && aot_ == Aot::kOn && !spec_check_ && !(st && *st == '1');
#if B3_VU0_NATIVE_KERNELS
        if (lazy_mode() == 2) on = false;
#endif
        fast_on_ = on;
        entry_stats_ = !on;
        rebuild_fast();
    }
}
Vu0Unit::~Vu0Unit() = default;

// the tables from spec_fn_ (each image's entries below its pair count) with the native flag run_spec computes at every
// launch; the image's table is picked again at the next lookup
void Vu0Unit::rebuild_fast() {
    for (auto& f : fast_a_) f = FastSlot{};
    for (auto& f : fast_b_) f = FastSlot{};
    fast_tab_ = nullptr;
    fast_gen_ = 0;
    if (!fast_on_ || !spec_) return;
    auto fill = [this](FastSlot* tab, const vu0aot::Image* img, unsigned base) {
        if (!img) return;
        for (unsigned e = 0; e < 512u && e < img->pairs; ++e) {
            const SpecFn f = spec_fn_[base + e];
            if (!f) continue;
            tab[e].fn = f;
#if B3_VU0_NATIVE_KERNELS
            tab[e].native = is_native_kernel(f);
#endif
        }
    };
    fill(fast_a_, spec_img_, 0u);
    fill(fast_b_, spec_img_b_, 512u);
    if (aot_gen_ == micro_gen_) fast_select();
}
// the per-entry counters of a launch: by_entry_'s (the last key remembered: map nodes are stable), or a sink nobody
// reads
Vu0Unit::EntryStats& Vu0Unit::entry_stats(std::uint64_t key) {
    if (!entry_stats_) return es_sink_;
    if (es_key_ != key || !es_last_) {
        es_last_ = &by_entry_[key];
        es_key_ = key;
    }
    return *es_last_;
}

// the generated programs run (B3_VU0_AOT=1, image 004787D0 known), no compare of specialised launches
void Vu0Unit::update_triclip_ok() {
    bool ok = spec_img_ != nullptr && aot_ == Aot::kOn && !spec_check_;
    static constexpr unsigned kEntries[] = {338u, 347u, 437u, 442u, 447u};
    for (unsigned e : kEntries) {
        const SpecFn f = spec_fn_[e];
        if (!f) continue;
        bool gen = false;
        for (const auto& g : vu0spec::kGenSpecs)
            if (g.fn == f && g.entry == e && std::strcmp(g.image, "004787D0") == 0) gen = true;
        if (!gen) ok = false;
    }
    triclip_ok_ = ok;
    // image 004839E0 known, the generated programs, no compare, entry 0's slot generic or the generated specialised
    // launch (B3_VU0_SPEC=1 / s0), which is what spline_launch runs (exact: B3_VU0_SPEC_CHECK's proof)
    const SpecFn s0 = spec_fn_[512u];
    bool s0_ok = s0 == nullptr;
    for (const auto& g : vu0spec::kGenSpecs)
        if (g.fn == s0 && g.entry == 0u && std::strcmp(g.image, "004839E0") == 0) s0_ok = true;
    spline_ok_ = spec_img_b_ != nullptr && aot_ == Aot::kOn && !spec_check_ && s0_ok;
}

unsigned Vu0Unit::spline_launch(b3asm::State& s) {
    if (!spline_ok_ || aot_lookup() != spec_img_b_) return 0u;
    const unsigned n = vu0spec::spec_004839E0_0(s, st_, data_);
    account(0u, 1u, n, true);
    return n;
}

const vu0aot::Image* Vu0Unit::aot_lookup() {
    if (aot_gen_ == micro_gen_) {
        if (fast_on_ && fast_gen_ != aot_gen_) fast_select();   // an image set without a lookup
        return aot_image_;
    }
    aot_gen_ = micro_gen_;
    const std::uint64_t key = fnv64(micro_, sizeof micro_);
    if (auto it = seen_.find(key); it != seen_.end()) {
        aot_image_ = it->second;
        if (fast_on_) fast_select();
        return aot_image_;
    }
    ++sha_lookups_;
    aot_image_ = nullptr;
    unsigned n = 0;
    const vu0aot::Image* im = vu0aot::images(&n);
    for (unsigned k = 0; k < n && !aot_image_; ++k)
        if (sha256_hex(sha256(micro_, 8u * im[k].pairs)) == im[k].sha256) aot_image_ = &im[k];
    if (seen_.size() >= 256) seen_.clear();   // retail switches between four images: a handful of keys
    seen_.emplace(key, aot_image_);
    if (fast_on_) fast_select();
    return aot_image_;
}

void Vu0Unit::no_program(std::uint32_t entry, std::uint32_t caller_pc, const vu0aot::Image* img) const {
    std::string m = "vu0: VCALLMS entry " + std::to_string(entry) + " from pc " + hex(caller_pc) + ": ";
    if (img) {
        m += "the micro memory holds image " + std::string(img->name) + " (" + img->sha256 + "), whose generated program covers pairs 0.." +
             std::to_string(img->pairs - 1) + " only";
    } else {
        const std::uint32_t up = upload_pairs_ ? upload_pairs_ : 512u;
        m += "no generated program for the VU0 micro image in micro memory (pairs 0.." + std::to_string(up - 1) + " sha256 " +
             sha256_hex(sha256(micro_, 8u * up)) + "; all 512 pairs sha256 " + sha256_hex(sha256(micro_, sizeof micro_)) + "); generated:";
        unsigned n = 0;
        const vu0aot::Image* im = vu0aot::images(&n);
        for (unsigned k = 0; k < n; ++k) m += std::string(k ? ", " : " ") + im[k].name + " (" + std::to_string(im[k].pairs) + " pairs, " + im[k].sha256 + ")";
        if (n == 0) m += " none (no gen/native/vu0/vu0_aot_gen.cpp linked)";
    }
    m += B3_VU0_INTERP ? "; native_play --strict: every launch must run a generated program" : std::string("; ") + kNoInterp;
    b3host::fatal(m);
}

// for the Vita build's meter and sampler (vita_main.cpp): whether a launch is running (the sampler counts the game
// thread's samples inside one), launches and pairs so far. Plain stores: one game thread launches.
volatile int g_vu0_busy = 0;
std::uint64_t g_vu0_launches = 0, g_vu0_pairs = 0;
namespace {
struct BusyScope {
    BusyScope() { g_vu0_busy = 1; ++g_vu0_launches; }
    ~BusyScope() { g_vu0_busy = 0; }
};
}  // namespace

void Vu0Unit::call(b3asm::State& s, std::uint32_t entry, std::uint32_t caller_pc) {
    BusyScope busy;
    ++calls_;
    const std::uint32_t e = entry & 511u;
    const vu0aot::Image* found = aot_lookup();
    const vu0aot::Image* img = found && e < found->pairs ? found : nullptr;
    if (!img) {
        ++uncovered_;
        if (!B3_VU0_INTERP || strict_) no_program(e, caller_pc, found);
        if (aot_ != Aot::kOff && uncovered_ == 1)
            std::fprintf(stderr, "vu0: launch %llu (entry %u from pc %s): no generated program, the interpreter runs it (counted)\n",
                         static_cast<unsigned long long>(calls_), e, hex(caller_pc).c_str());
    }
    // the per-entry statistics: a std::map lookup a launch, so the last entry is remembered (map nodes are stable;
    // consecutive launches from one call site are the common case)
    EntryStats& es = entry_stats((std::uint64_t(caller_pc) << 16) | (entry & 0xFFFFu));
    ++es.calls;
    // a specialised launch (B3_VU0_SPEC): the State and st_'s MAC / STATUS / tpc / counters as the generated program
    // leaves them; no regs_in / regs_out (st_'s registers are rewritten at the next generic launch)
    const unsigned slot = img == spec_img_ ? e : 512u + e;
    const SpecFn sf = spec_ && img && (img == spec_img_ || img == spec_img_b_) ? spec_fn_[slot] : nullptr;
    const bool spec = sf != nullptr;
    if (spec && aot_ == Aot::kOn && !spec_check_) {
        ++generated_;
        ++spec_launches_;
        const unsigned n = run_spec(sf, s, st_, data_);
        ++spec_count_[slot];
        spec_pairs_[slot] += n;
        es.pairs += n;
        g_vu0_pairs += n;
        return;
    }
    regs_in(st_, s);
    if (img && aot_ == Aot::kOn) {
        ++generated_;
        // B3_VU0_SPEC_CHECK=1 (any build): the generated program stays authoritative, the specialised launch runs on
        // copies of the State, the settled state and data memory, and everything is compared after the launch
        std::optional<b3asm::State> spec_s;
        std::optional<vu0aot::Core> spec_c;
        if (spec) {
            spec_s.emplace(s);
            spec_c.emplace(st_);
            std::memcpy(spec_chk_data_, data_, sizeof data_);
        }
        const std::uint64_t pairs0 = st_.stats.pairs, flag0 = st_.stats.flag_reads_prelaunch;
        run_generated(*img, st_, data_, e);
        es.pairs += st_.stats.pairs - pairs0;
        g_vu0_pairs += st_.stats.pairs - pairs0;
        es.prelaunch_flag_reads += st_.stats.flag_reads_prelaunch - flag0;
        regs_out(st_, s);
        if (spec) spec_compare(sf, *spec_s, *spec_c, s, slot, caller_pc);
        return;
    }
#if B3_VU0_INTERP
    ++interpreted_;
    Interp& in = *interp_;
    in.load(micro_, micro_gen_);
    b3asset::Vu1& c = in.core;
    copy_arch(st_, c);
    std::memcpy(in.mem.w, data_, sizeof data_);
    // check: the generated program on a copy, from the same state
    std::optional<vu0aot::Core> chk;
    alignas(16) std::uint32_t chk_data[256 * 4];
    if (img) {
        chk.emplace(st_);
        std::memcpy(chk_data, data_, sizeof data_);
    }
    // check + B3_VU0_SPEC=1: the specialised launch on copies of the State and the settled state
    std::optional<vu0aot::Core> spec_c;
    alignas(16) std::uint32_t spec_data[256 * 4];
    std::optional<b3asm::State> spec_s;
    if (spec) {
        spec_c.emplace(st_);
        spec_s.emplace(s);
        std::memcpy(spec_data, data_, sizeof data_);
    }
    if (in.alt) {
        copy_arch(st_, *in.alt);
        std::memcpy(in.alt_mem.w, data_, sizeof data_);
    }
    const std::uint64_t pairs0 = c.stats.pairs, stall0 = c.stats.stall_cycles, flag0 = c.stats.flag_reads_prelaunch;
    std::string why;
    // a runaway guard: 4096 pairs per launch as cycles here (stalls count), with headroom
    if (!c.run(in.prog, e, 0, 0, nullptr, &why, 4096u * 64u))
        b3host::fatal("vu0: VCALLMS microprogram at pair " + std::to_string(entry) + " from pc " + hex(caller_pc) + ": " + why);
    c.settle();
    copy_arch(c, st_);
    st_.tpc = c.tpc;
    std::memcpy(data_, in.mem.w, sizeof data_);
    es.pairs += c.stats.pairs - pairs0;
    es.stall_cycles += c.stats.stall_cycles - stall0;
    es.prelaunch_flag_reads += c.stats.flag_reads_prelaunch - flag0;
    if (chk) {
        ++aot_checked_;
        run_generated(*img, *chk, chk_data, e);
        const std::string d = first_difference(st_, data_, *chk, chk_data);
        if (!d.empty() && ++aot_diffs_ <= 20)
            std::fprintf(stderr, "vu0: aot vs interpreter differ: call %llu image %s entry %u from pc %s: %s\n",
                         static_cast<unsigned long long>(calls_), img->name, e, hex(caller_pc).c_str(), d.c_str());
        if (spec_c) {   // against the generated program (data memory: the launch's, which the specialised one leaves)
            ++spec_checked_;
            const unsigned n = run_spec(sf, *spec_s, *spec_c, spec_data);
            ++spec_count_[slot];
            spec_pairs_[slot] += n;
            regs_in(*spec_c, *spec_s);
            std::string sd = first_difference(*chk, chk_data, *spec_c, spec_data);
            if (sd.empty() && std::memcmp(&chk->stats, &spec_c->stats, sizeof chk->stats) != 0) sd = "counters";
            if (!sd.empty() && ++spec_diffs_ <= 20)
                std::fprintf(stderr, "vu0: specialised vs generated differ: call %llu image %s entry %u from pc %s: %s\n",
                             static_cast<unsigned long long>(calls_), img->name, e, hex(caller_pc).c_str(), sd.c_str());
        }
    }
    if (in.alt) {
        const std::uint64_t astall0 = in.alt->stats.stall_cycles;
        if (!in.alt->run(in.prog, e, 0, 0, nullptr, &why, 4096u * 64u))
            b3host::fatal("vu0: VCALLMS microprogram (hw timing copy) at pair " + std::to_string(entry) + ": " + why);
        in.alt->settle();
        in.alt->tpc = c.tpc;   // (the comparison is of registers, flags and memory)
        es.stall_cycles += in.alt->stats.stall_cycles - astall0;
        const std::string d = first_difference(c, in.mem.w, *in.alt, in.alt_mem.w);
        if (!d.empty() && ++timing_diffs_ <= 20)
            std::fprintf(stderr, "vu0: timing pair vs hw differ: call %llu entry %u from pc %s: %s\n",
                         static_cast<unsigned long long>(calls_), entry, hex(caller_pc).c_str(), d.c_str());
    }
    regs_out(st_, s);
#else
    b3host::fatal("vu0: unreachable: no generated program and no interpreter");
#endif
}

// WP3 B3NATIVE_VU0_FAST: call()'s specialised path (caller pc 0) from the table of the image looked up for this micro
// generation; anything else through call().
void Vu0Unit::call_fast(b3asm::State& s, std::uint32_t entry) {
    const std::uint32_t e = entry & 511u;
    if (fast_gen_ == micro_gen_) [[likely]] {
        if (const FastSlot* const t = fast_tab_) [[likely]] {
            const FastSlot& f = t[e];
            if (f.fn) [[likely]] {
                BusyScope busy;
                ++calls_;
                ++generated_;
                ++spec_launches_;
                const unsigned n = f.native ? f.fn(s, st_, data_) : run_spec_env(f.fn, s, st_, data_);
                const unsigned slot = t == fast_b_ ? 512u + e : e;
                ++spec_count_[slot];
                spec_pairs_[slot] += n;
                g_vu0_pairs += n;
                return;
            }
        }
    }
    call(s, entry, 0);
}

// call()'s specialised path for image 004787D0's `entry`, line for line (the counters included)
bool Vu0Unit::sphere_launch(b3asm::State& s, std::uint32_t entry) {
    const std::uint32_t e = entry & 511u;
    // B3NATIVE_VU0_FAST: the table of the image looked up (fast_a_: image 004787D0) -- the same conditions and counters
    // as below, without the lookups, the per-entry map and run_spec's kernel scan
    if (fast_gen_ == micro_gen_) {
        if (fast_tab_ != fast_a_) return false;
        const FastSlot& f = fast_a_[e];
        if (!f.fn) return false;
        BusyScope busy;
        ++calls_;
        ++generated_;
        ++spec_launches_;
        const unsigned n = f.native ? f.fn(s, st_, data_) : run_spec_env(f.fn, s, st_, data_);
        ++spec_count_[e];
        spec_pairs_[e] += n;
        g_vu0_pairs += n;
        return true;
    }
    if (!spec_ || aot_ != Aot::kOn || spec_check_ || !spec_img_) return false;
    const vu0aot::Image* found = aot_lookup();
    if (found != spec_img_ || e >= found->pairs) return false;
    const SpecFn sf = spec_fn_[e];
    if (!sf) return false;
    BusyScope busy;
    ++calls_;
    EntryStats& es = entry_stats(entry & 0xFFFFu);   // caller pc 0
    ++es.calls;
    ++generated_;
    ++spec_launches_;
    const unsigned n = run_spec(sf, s, st_, data_);
    ++spec_count_[e];
    spec_pairs_[e] += n;
    es.pairs += n;
    g_vu0_pairs += n;
    return true;
}
bool Vu0Unit::sphere_pure(std::uint32_t entry) {
#if B3_VU0_NATIVE_KERNELS
    const std::uint32_t e = entry & 511u;
    if (fast_gen_ == micro_gen_) return fast_tab_ == fast_a_ && fast_a_[e].fn && fast_a_[e].native;   // as below
    if (!spec_ || aot_ != Aot::kOn || spec_check_ || !spec_img_) return false;
    const vu0aot::Image* found = aot_lookup();
    if (found != spec_img_ || e >= found->pairs) return false;
    const SpecFn sf = spec_fn_[e];
    return sf != nullptr && is_native_kernel(sf);
#else
    (void)entry;
    return false;
#endif
}
// sphere_launch's conditions, and the slot holding entry 0's / 5's own lazy or native kernel
Vu0Unit::SpecFn Vu0Unit::sphere_kernel(std::uint32_t entry) {
#if B3_VU0_NATIVE_KERNELS && defined(B3NM_VU0B) && B3NM_VU0B
    const std::uint32_t e = entry & 511u;
    if (e != 0u && e != 5u) return nullptr;
    if (!spec_ || aot_ != Aot::kOn || spec_check_ || !spec_img_) return nullptr;
    const vu0aot::Image* found = aot_lookup();
    if (found != spec_img_ || e >= found->pairs) return nullptr;
    const SpecFn sf = spec_fn_[e];
    if (e == 0u && (sf == &vu0native::lazy_004787D0_0 || sf == &vu0native::native_004787D0_0)) return sf;
    if (e == 5u && (sf == &vu0native::lazy_004787D0_5 || sf == &vu0native::native_004787D0_5)) return sf;
    return nullptr;
#else
    (void)entry;
    return nullptr;
#endif
}

// what Vu0Unit::call's counting does for `launches` launches of `entry` (caller pc 0: b3asm::vcallms's) with `pairs`
// pairs in all -- the specialised counters too where that entry's launch is a specialised one
void Vu0Unit::account(std::uint32_t entry, std::uint64_t launches, std::uint64_t pairs, bool image_b) {
    if (launches == 0) return;
    const std::uint32_t e = (image_b ? 512u : 0u) + (entry & 511u);   // the specialised slot (image 004839E0 at 512 + entry)
    calls_ += launches;
    generated_ += launches;
    g_vu0_launches += launches;
    g_vu0_pairs += pairs;
    if (entry_stats_) {   // B3NATIVE_VU0_FAST: only under B3_VU0_STATS there
        EntryStats& es = by_entry_[entry & 0xFFFFu];
        es.calls += launches;
        es.pairs += pairs;
    }
    if (spec_ && spec_fn_[e]) {
        spec_launches_ += launches;
        spec_count_[e] += launches;
        spec_pairs_[e] += pairs;
    }
}

#if B3_VU0_INTERP
// dev builds: one word of a VIF0 stream (the dev walker's, vif0_upload's check): MPG writes micro memory
void Vu0Unit::vif0_word(std::uint32_t addr, std::uint32_t w) {
    ++vif_words_;
    if (vif_mpg_left_) {   // MPG payload: lower word, then upper word, per pair
        if (!vif_mpg_have_lower_) { vif_mpg_lower_ = w; vif_mpg_have_lower_ = true; return; }
        const std::uint32_t a = (vif_mpg_addr_ & 511u) * 8u;
        std::memcpy(micro_ + a, &vif_mpg_lower_, 4);
        std::memcpy(micro_ + a + 4, &w, 4);
        vif_mpg_have_lower_ = false;
        ++vif_mpg_addr_;
        ++vif_mpg_pairs_;
        --vif_mpg_left_;
        ++micro_gen_;
        return;
    }
    const std::uint32_t cmd = (w >> 24) & 0x7Fu, num = (w >> 16) & 0xFFu, imm = w & 0xFFFFu;
    switch (cmd) {
    case 0x00: case 0x01: case 0x04: case 0x05: case 0x07: case 0x10:   // NOP STCYCL ITOP STMOD MARK FLUSHE
        return;
    case 0x4A: {   // MPG: num pairs (0 = 256) at pair address imm; the payload starts at the next 64-bit boundary
        if (((addr + 4u) & 7u) != 0) b3host::fatal("vu0: VIF0 MPG at " + hex(addr) + " with its payload off a 64-bit boundary");
        vif_mpg_left_ = num ? num : 256u;
        vif_mpg_addr_ = imm;
        vif_mpg_have_lower_ = false;
        if ((imm & 511u) == 0) upload_pairs_ = 0;   // (for the message of an unknown image: what this upload wrote)
        const std::uint32_t end = (imm & 511u) + vif_mpg_left_;
        upload_pairs_ = std::max(upload_pairs_, end > 512u ? 512u : end);
        return;
    }
    default:
        b3host::fatal("vu0: VIF0 code " + hex(w) + " at " + hex(addr) + " (only MPG and the no-effect codes are modelled)");
    }
}
#else
void Vu0Unit::vif0_word(std::uint32_t, std::uint32_t) {
    b3host::fatal(std::string("vu0: VIF0 words: the shipped game loads VU0 images by address (vif0_upload); ") + kNoInterp);
}
#endif

void Vu0Unit::vif0_upload(std::uint32_t chcr, std::uint32_t tadr, const std::function<std::uint32_t(std::uint32_t)>& read32) {
    ++vif0_uploads_;
    unsigned n = 0;
    const vu0aot::Image* im = vu0aot::images(&n);
    const vu0aot::Image* by_addr = nullptr;
    if (((chcr >> 2) & 3u) == 1u)   // chain mode: TADR is the image's DMA chain
        for (unsigned k = 0; k < n && !by_addr; ++k)
            if (std::strtoul(im[k].name, nullptr, 16) == (tadr & 0x01FFFFF0u)) by_addr = &im[k];
#if B3_VU0_INTERP
    // dev: the words through VIF0's MPG into micro memory (the interpreter's program), then the SHA-256 path's image
    // must be the address's (an address that is none of the four: both none)
    std::uint32_t regs[4] = {chcr, 0, 0, tadr};
    walk_source_chain(regs, "VIF0", read32, [this](std::uint32_t a, std::uint32_t w) { vif0_word(a, w); });
    const vu0aot::Image* by_sha = aot_lookup();
    ++vif0_checked_;
    if (by_sha != by_addr)
        b3host::fatal(std::string("vu0: VIF0 upload from ") + hex(tadr) + ": the address gives image " + (by_addr ? by_addr->name : "none") +
                      ", the micro memory's SHA-256 " + (by_sha ? by_sha->name : "none"));
#else
    (void)read32;
    if (!by_addr)
        b3host::fatal("vu0: VIF0 transfer CHCR " + hex(chcr) + " TADR " + hex(tadr) +
                      ": not an upload of one of retail's four VU0 images (the only VIF0 transfers the game makes)");
    ++micro_gen_;
    aot_gen_ = micro_gen_;   // the micro memory now holds this image: no lookup
    aot_image_ = by_addr;
    upload_pairs_ = by_addr->pairs;
    if (fast_on_) fast_select();
#endif
}

// B3_VU0_SPEC_CHECK=1: the specialised launch on the copies `in_s` / `in_c` (the State and settled state before the
// launch; spec_chk_data_ the data memory) against the generated program's results (`s`, st_, data_)
void Vu0Unit::spec_compare(SpecFn sf, b3asm::State in_s, vu0aot::Core in_c, const b3asm::State& s, std::uint32_t e,
                           std::uint32_t caller_pc) {
    ++spec_checked_;
    const b3asm::State in0 = in_s;
    const std::uint32_t mac0 = in_c.mac, status0 = in_c.status;
    const unsigned n = run_spec(sf, in_s, in_c, spec_chk_data_);
    ++spec_count_[e & 1023u];   // e is the slot (512 + entry: image 004839E0)
    spec_pairs_[e & 1023u] += n;
    regs_in(in_c, in_s);
    vu0aot::Core gen = st_;
    regs_in(gen, s);
    std::string d = first_difference(gen, data_, in_c, spec_chk_data_);
    if (d.empty() && std::memcmp(&gen.stats, &in_c.stats, sizeof gen.stats) != 0) d = "counters";
    if (d.empty() && std::memcmp(&s, &in_s, sizeof s) != 0) d = "other State bytes";
    if (d.empty()) return;
    if (++spec_diffs_ > 20) return;
    std::fprintf(stderr, "vu0: specialised vs generated differ: call %llu image %s entry %u from pc %s (%u pairs): %s; MAC/STATUS in %08X %08X; inputs:",
                 static_cast<unsigned long long>(calls_), e >= 512u ? "004839E0" : "004787D0", e & 511u, hex(caller_pc).c_str(), n,
                 d.c_str(), mac0, status0);
    for (unsigned r = 0; r < 32; ++r) {
        std::fprintf(stderr, " vf%u", r);
        for (unsigned l = 0; l < 4; ++l) std::fprintf(stderr, "%c%08X", l ? ',' : '=', in0.vf[r].w[l]);
    }
    std::fprintf(stderr, " vi");
    for (unsigned r = 0; r < 16; ++r) std::fprintf(stderr, "%c%04X", r ? ',' : '=', unsigned(in0.vi[r]));
    std::fprintf(stderr, " acc=%08X,%08X,%08X,%08X I=%08X Q=%08X R=%08X\n", in0.acc.w[0], in0.acc.w[1], in0.acc.w[2], in0.acc.w[3], in0.i,
                 in0.q, in0.r);
}

// B3_VU0_SPEC: unset, empty or 0: none; 1: every specialised entry of image 004787D0 (323 and 330: the hand versions)
// and of image 004839E0
void Vu0Unit::set_spec_entries(const char* list) {
    for (auto& f : spec_fn_) f = nullptr;
    spec_ = false;
    if (!list || !*list || std::strcmp(list, "0") == 0) { update_triclip_ok(); rebuild_fast(); return; }
    const bool all = std::strcmp(list, "1") == 0;
    if (all) {
        for (const auto& g : vu0spec::kGenSpecs) spec_fn_[spec_slot(g.image, g.entry)] = g.fn;
        spec_fn_[323] = hand_004787D0_323;
        spec_fn_[330] = hand_004787D0_330;
    } else {
        for (const char* p = list; *p;) {
            const char* q = std::strchr(p, ',');
            const std::string tok(p, q ? std::size_t(q - p) : std::strlen(p));
            p = q ? q + 1 : p + tok.size();
            const bool spline = !tok.empty() && tok[0] == 's';   // image 004839E0
            const char* const image = spline ? "004839E0" : "004787D0";
            const char* const num = tok.c_str() + (spline ? 1 : 0);
            char* end = nullptr;
            const unsigned long e = std::strtoul(num, &end, 10);
            const bool gen = end && std::strcmp(end, "g") == 0;
            if (tok.empty() || end == num || (*end && !gen) || e > 511)
                b3host::fatal("vu0: B3_VU0_SPEC: bad entry '" + tok + "' (1, or a list such as 0,5,323)");
            SpecFn f = gen || spline ? nullptr : hand_spec(e);
            for (const auto& g : vu0spec::kGenSpecs)
                if (!f && g.entry == e && std::strcmp(g.image, image) == 0) f = g.fn;
            if (!f) b3host::fatal("vu0: B3_VU0_SPEC: entry " + tok + " has no specialised launch");
            spec_fn_[spec_slot(image, unsigned(e))] = f;
        }
    }
    spec_ = true;
    update_triclip_ok();
    rebuild_fast();
}

void Vu0Unit::summary(std::FILE* out, const char* prefix) const {
    std::fprintf(out, "%svu0: %llu launches: %llu generated, %llu interpreted, %llu without a generated program; aot %s, interpreter %s",
                 prefix, static_cast<unsigned long long>(calls_), static_cast<unsigned long long>(generated_),
                 static_cast<unsigned long long>(interpreted_), static_cast<unsigned long long>(uncovered_),
                 aot_ == Aot::kOn ? "on" : aot_ == Aot::kCheck ? "check" : "off", B3_VU0_INTERP ? "compiled in" : "compiled out");
    if (aot_ == Aot::kCheck)
        std::fprintf(out, "; %llu checked against the interpreter, %llu differences", static_cast<unsigned long long>(aot_checked_),
                     static_cast<unsigned long long>(aot_diffs_));
    if (spec_) {   // B3_VU0_SPEC only (the line is unchanged otherwise)
        std::fprintf(out, "; specialised: %llu launches (", static_cast<unsigned long long>(spec_launches_));
        bool first = true;
        for (unsigned k = 0; k < 1024; ++k)
            if (spec_fn_[k]) {
                std::fprintf(out, "%sentry %s%u%s: %llu, %.1f pairs", first ? "" : "; ", k >= 512 ? "s" : "", k & 511u,
                             k < 512 && hand_spec(k) == spec_fn_[k] ? " (hand)" : "",
                             static_cast<unsigned long long>(spec_count_[k]), spec_count_[k] ? double(spec_pairs_[k]) / double(spec_count_[k]) : 0.0);
                first = false;
            }
        std::fprintf(out, "), %llu checked against the generated program, %llu differences", static_cast<unsigned long long>(spec_checked_),
                     static_cast<unsigned long long>(spec_diffs_));
    }
    std::fprintf(out, "\n");
#if B3_VU0_NATIVE_KERNELS
    if (lazy_mode() > 0)   // L60 WP-7(b)
        std::fprintf(out, "%svu0: WP-7 lazy kernels (B3NM_VU0_LAZY %d, entries 0 / 5; their launches: the specialised counts above): "
                          "%llu compared with the native kernel, %llu differ\n",
                     prefix, lazy_mode(), static_cast<unsigned long long>(g_lazy_checked.load()),
                     static_cast<unsigned long long>(g_lazy_diffs.load()));
#endif
}

void Vu0Unit::report(std::FILE* out) const {
    std::fprintf(out, "vu0: %llu VIF0 uploads by address (%llu checked against the SHA-256 path)\n",
                 static_cast<unsigned long long>(vif0_uploads_), static_cast<unsigned long long>(vif0_checked_));
    std::fprintf(out, "vu0: %llu launches, timing %s, %llu timing differences; VIF0 %llu words, %llu MPG pairs; %llu image lookups by SHA-256\n",
                 static_cast<unsigned long long>(calls_),
                 timing_ == Timing::kHw ? "hw" : timing_ == Timing::kBoth ? "pair (+hw compared)" : "pair",
                 static_cast<unsigned long long>(timing_diffs_), static_cast<unsigned long long>(vif_words_),
                 static_cast<unsigned long long>(vif_mpg_pairs_), static_cast<unsigned long long>(sha_lookups_));
    summary(out, "");
    for (const auto& [k, e] : by_entry_)
        std::fprintf(out, "vu0: pc %08X entry %3u: %llu launches, %llu pairs, %llu stall cycles (hw), %llu pre-launch flag reads\n",
                     static_cast<unsigned>(k >> 16), static_cast<unsigned>(k & 0xFFFFu), static_cast<unsigned long long>(e.calls),
                     static_cast<unsigned long long>(e.pairs), static_cast<unsigned long long>(e.stall_cycles),
                     static_cast<unsigned long long>(e.prelaunch_flag_reads));
}

namespace {
[[gnu::noinline]] int frustum323_lean_body(const unsigned char* box, const unsigned char* frustum) {
    return vu0spec::frustum323_lean(box, frustum);
}
}  // namespace
int frustum323_lean(const unsigned char* box, const unsigned char* frustum) {
    [[maybe_unused]] std::optional<b3host::Ps2FloatEnv> fenv;   // as run_spec
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (b3fp::vufast::kHw) fenv.emplace();
#endif
    return frustum323_lean_body(box, frustum);
}

}  // namespace b3native
