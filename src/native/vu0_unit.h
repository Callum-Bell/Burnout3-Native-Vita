// vu0_unit.h -- one VU0 in micro mode (vu0 lane): the 4 KB micro and data memories, a launch (VCALLMS / VCALLMSR) on a
// b3asm::State, VIF0's MPG, timing modes and counters.
#ifndef B3NATIVE_VU0_UNIT_H
#define B3NATIVE_VU0_UNIT_H

#include "vu0_aot_rt.h"
#include "b3host/eeasm.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>

namespace b3native {

class Vu0Unit {
public:
    enum class Timing { kPair, kHw, kBoth };
    // B3_VU0_AOT: 1 (the default; the only mode without the interpreter): a launch runs the generated program of the
    // image in micro memory; 0 (interpreter builds): the interpreter only
    enum class Aot { kOff, kOn, kCheck };
    static const bool kHasInterpreter;   // compiled with B3_VU0_INTERP=1
    Vu0Unit();                      // timing from B3_VU0_TIMING (pair by default)
    explicit Vu0Unit(Timing t);
    ~Vu0Unit();
    std::uint8_t* micro_bytes() { micro_changed(); upload_pairs_ = 512; return micro_; }   // 512 pairs, lower word first
    std::uint8_t* data_bytes() { return reinterpret_cast<std::uint8_t*>(data_); }   // 256 qwords
    void micro_changed() { ++micro_gen_; }
    void call(b3asm::State& s, std::uint32_t entry, std::uint32_t caller_pc = 0);
    void vif0_word(std::uint32_t addr, std::uint32_t w);   // dev builds (B3_VU0_INTERP)
    // a VIF0 transfer (CHCR, TADR; CGtVu0CodeManager's chain, CHCR 0x145) loads the retail VU0 image whose DMA chain is
    // at TADR -- one of the four the generated programs cover (0x4787D0,
    // 0x479610, 0x47F6D0, 0x4839E0) -- and the launches run its program; any other transfer is fatal. No microcode
    // word is read or kept: the micro memory's bytes are not written.
    void vif0_upload(std::uint32_t chcr, std::uint32_t tadr, const std::function<std::uint32_t(std::uint32_t)>& read32);
    std::uint64_t vif0_uploads() const { return vif0_uploads_; }
    std::uint64_t vif0_checked() const { return vif0_checked_; }
    // strict (native_play --strict): a launch without a generated program is fatal in an interpreter build too
    void set_strict(bool on) { strict_ = on; }
    Aot aot() const { return aot_; }
    std::uint64_t calls() const { return calls_; }
    std::uint64_t timing_diffs() const { return timing_diffs_; }
    std::uint64_t aot_launches() const { return generated_; }      // results from the generated programs
    std::uint64_t interpreted() const { return interpreted_; }     // results from the interpreter
    std::uint64_t uncovered() const { return uncovered_; }         // launches no generated program covers
    std::uint64_t aot_checked() const { return aot_checked_; }
    std::uint64_t aot_diffs() const { return aot_diffs_; }
    // specialised launches of image 004787D0 in place of the generated program where the generated programs run
    // (B3_VU0_AOT=1): entries 323 / 330 (IntersectFrustum, the extruded box) by hand (src/native/vu0_spec323.h)
    using SpecFn = unsigned (*)(b3asm::State&, vu0aot::Core&, std::uint32_t*);   // the State, the settled state, data memory
    void set_spec(bool on) { set_spec_entries(on ? "1" : nullptr); }
    void set_spec_entries(const char* list);
    bool spec() const { return spec_; }
    std::uint64_t spec_launches() const { return spec_launches_; }
    std::uint64_t spec_launches(unsigned entry) const { return spec_count_[entry & 511u]; }
    std::uint64_t spec_checked() const { return spec_checked_; }
    std::uint64_t spec_diffs() const { return spec_diffs_; }
    // the settled state between launches (tests): MAC / STATUS / CLIP / P / tpc / counters; its VF / VI / ACC / I / Q /
    // R are rewritten from the b3asm::State at every generic launch (and left stale by a specialised one)
    const vu0aot::Core& settled() const { return st_; }
    // src/native/native_hot/triclip.cpp, B3NATIVE_TRICLIP: func_00272EA0's launches (entries 338, 347 a plane, 437 /
    // 442 / 447) run as one host function on the b3asm::State, the settled state and the data memory.
    bool triclip_ready() { return triclip_ok_ && spec_img_ && aot_lookup() == spec_img_; }
    vu0aot::Core& core() { return st_; }
    // `image_b`: the launches were of image 004839E0 (the specialised counters' slot 512 + entry)
    void account(std::uint32_t entry, std::uint64_t launches, std::uint64_t pairs, bool image_b = false);
    // src/native/native_hot/spline.cpp, B3NATIVE_SPLINE: image 004839E0's entry 0 (the traffic spline cubic) as the
    // exact generated specialised launch (vu0_spec_gen.h spec_004839E0_0) straight on `s`
    unsigned spline_launch(b3asm::State& s);
    // src/native/native_hot/worldsphere.cpp: image 004787D0's `entry` (0 / 5: the sphere vs a u16 soup's triangle) run
    // straight on `s` through its specialised slot
    bool sphere_launch(b3asm::State& s, std::uint32_t entry);
    bool sphere_pure(std::uint32_t entry);
    // src/native/native_hot/sphere16.cpp: the kernel call() would run for image 004787D0's `entry` (0 /
    // vu0_native_gen.h; B3NM_VU0B) on sphere_launch's path (B3_VU0_AOT=1, no B3_VU0_SPEC_CHECK, image 004787D0 in micro
    // memory)
    // 5) now -- only when that is the native eboot's lazy or native kernel of that entry
    SpecFn sphere_kernel(std::uint32_t entry);
    // WP3 B3NATIVE_VU0_FAST (default 0): call()'s specialised path through a per-slot {kernel, native} table (fast_a_:
    // image 004787D0's entries, fast_b_: image 004839E0's)
    void call_fast(b3asm::State& s, std::uint32_t entry);
    bool fast() const { return fast_on_; }
    void report(std::FILE* out) const;   // B3_VU0_STATS=1: everything, per (caller pc, entry)
    // one line for an end-of-run log: "<prefix>vu0: N launches: G generated, I interpreted, U without a generated
    // program; aot on|check|off, interpreter compiled in|out[C checked against the interpreter, D differences]"
    void summary(std::FILE* out, const char* prefix) const;

    struct EntryStats { std::uint64_t calls = 0, pairs = 0, stall_cycles = 0, prelaunch_flag_reads = 0; };

private:
    alignas(16) std::uint32_t data_[256 * 4] = {};
    alignas(16) std::uint8_t micro_[4096] = {};
    vu0aot::Core st_;                     // the settled state between launches (flags persist across them)
    Timing timing_;
    Aot aot_;
    bool strict_ = false;
    std::uint64_t calls_ = 0, timing_diffs_ = 0;
    std::uint64_t generated_ = 0, interpreted_ = 0, uncovered_ = 0, aot_checked_ = 0, aot_diffs_ = 0;
    bool spec_ = false;
    const vu0aot::Image* spec_img_ = nullptr;     // image 004787D0 in the generated table, or null
    const vu0aot::Image* spec_img_b_ = nullptr;   // image 004839E0 (the traffic spline), or null
    std::uint64_t spec_launches_ = 0, spec_checked_ = 0, spec_diffs_ = 0;
    // the specialised entries by slot: entry e of spec_img_ at e, of spec_img_b_ at 512 + e (null: the generated
    // program)
    SpecFn spec_fn_[1024] = {};
    std::uint64_t spec_count_[1024] = {}, spec_pairs_[1024] = {};   // launches and pairs per specialised slot
    bool spec_check_ = false;                     // B3_VU0_SPEC_CHECK=1: compared with the generated program
    bool triclip_ok_ = false;                     // see triclip_ready (update_triclip_ok)
    bool spline_ok_ = false;                      // see spline_launch (update_triclip_ok)
    void update_triclip_ok();
    alignas(16) std::uint32_t spec_chk_data_[256 * 4] = {};
    void spec_compare(SpecFn sf, b3asm::State in_s, vu0aot::Core in_c, const b3asm::State& s, std::uint32_t e, std::uint32_t caller_pc);
    // WP3 B3NATIVE_VU0_FAST (call_fast): a slot's specialised launch and whether it is a native / lazy kernel
    // (run_spec's test); null fn: call() decides
    struct FastSlot { SpecFn fn = nullptr; bool native = false; };
    FastSlot fast_a_[512] = {}, fast_b_[512] = {};
    const FastSlot* fast_tab_ = nullptr;          // fast_a_ / fast_b_ for the image in micro memory, or null
    std::uint64_t fast_gen_ = 0;                  // fast_tab_ is valid for micro generation fast_gen_ (0: none)
    bool fast_on_ = false;
    bool entry_stats_ = true;                     // by_entry_ kept (false: VU0_FAST on, B3_VU0_STATS unset)
    EntryStats es_sink_;                          // the per-entry counters' target when by_entry_ is not kept
    void rebuild_fast();                          // after spec_fn_ changes
    void fast_select() {                          // after a lookup (aot_gen_ == micro_gen_): the table for aot_image_
        fast_tab_ = aot_image_ && aot_image_ == spec_img_ ? fast_a_ : aot_image_ && aot_image_ == spec_img_b_ ? fast_b_ : nullptr;
        fast_gen_ = aot_gen_;
    }
    EntryStats& entry_stats(std::uint64_t key);   // by_entry_[key] (the last key remembered), or es_sink_
    std::map<std::uint64_t, EntryStats> by_entry_;   // (caller pc << 16) | entry
    std::uint64_t es_key_ = ~0ull;                   // the last launch's key and its entry (map nodes are stable)
    EntryStats* es_last_ = nullptr;
    std::uint32_t vif_mpg_left_ = 0, vif_mpg_addr_ = 0, vif_mpg_lower_ = 0;
    bool vif_mpg_have_lower_ = false;
    std::uint64_t vif_mpg_pairs_ = 0, vif_words_ = 0;
    std::uint32_t upload_pairs_ = 0;      // pairs 0 .. upload_pairs_-1 written since the last MPG to pair 0
    std::uint64_t micro_gen_ = 1, aot_gen_ = 0;   // aot_image_ is valid for micro generation aot_gen_
    const vu0aot::Image* aot_image_ = nullptr;    // the generated image the micro memory holds, or null
    std::unordered_map<std::uint64_t, const vu0aot::Image*> seen_;   // a hash of all 4 KB -> its match (or null)
    std::uint64_t sha_lookups_ = 0;
    std::uint64_t vif0_uploads_ = 0, vif0_checked_ = 0;
    const vu0aot::Image* aot_lookup();
    [[noreturn]] void no_program(std::uint32_t entry, std::uint32_t caller_pc, const vu0aot::Image* img) const;
    struct Interp;                        // the interpreter cores (B3_VU0_INTERP=1 only; null otherwise)
    std::unique_ptr<Interp> interp_;
};

// launches and pairs so far (vu0_unit.cpp; the Vita meter's vu= field, WP3's totals line)
extern std::uint64_t g_vu0_launches, g_vu0_pairs;

// tools/native/track_lite.h, B3NATIVE_TRACK_LITE_VU=lean: image 004787D0 entry 323's vi1 (0 culled, 1 clipped, 2
// inside) for the 4 box quads and the 6 frustum quads RenderMesh loads
int frustum323_lean(const unsigned char* box, const unsigned char* frustum);

}  // namespace b3native

#endif
