// The SPU2-equivalent mixer behind Spu2Mixer (docs/audio.md /): 2 cores x 24 voices, rendered sample by sample at 48
// kHz in the executor's virtual time, s16 stereo out.
//   [SPU2]  Sony "SPU2 Overview Manual" 6.0 (SDK 3.0.3 Docs&Training/HardwareManuals)
//   [spx]   psx-spx (psx-spx.consoledev.net "Sound Processing Unit (SPU)")
//   [libsd] the retail LIBSD.IRX ("PsIIlibsd 2800", game/IOP)
//   [L] / [G] mark choices where the documents are silent or disagree; the list is in spu2_mixer_impl.cpp.
//   - voices in order: ADPCM decoded one halfword (4 samples) at a time ahead of the pitch counter
//   - per core: MEMIN (BVOL), core 0's output into core 1 (AVOL), MMIX
//   - the output / MEMIN rings are written / read at the ring position
#ifndef B3_AUDIO_SPU2_MIXER_IMPL_H
#define B3_AUDIO_SPU2_MIXER_IMPL_H

#include "spu2_mixer.h"

#include <array>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <vector>

namespace b3audio {

// B3_SPU_STALE_LOG: a streamed wave's sound-RAM ring (RWA op 0x46: base, target length) -- the stale-replay report is
// limited to these rings (sound-effect caches replay their samples legitimately)
void spu2_mark_stream_ring(uint32_t base, uint32_t len);


// libsd's reverb presets, read from the game's own IOP/LIBSD.IRX (Sony data: never in the repo). Checked by an FNV-1a
// 64 of the bytes used; false if the file is missing or differs.
bool load_libsd_reverb_presets(const char* libsd_irx_path);
bool load_libsd_reverb_presets_bytes(const std::vector<uint8_t>& libsd_irx);   // the file's bytes
bool libsd_reverb_presets_loaded();


#if defined(B3_MIXFAST_PROF)
struct MixfastProf {   // mix_bench
    double voices_ns = 0, post_ns = 0, reverb_ns = 0;
    uint64_t voice_samples = 0, env_ticks = 0, decodes = 0, sweep_samples = 0, neon_voices = 0;
    uint64_t core_samples = 0, active_samples = 0, reverb_calls = 0;   // the post: core-samples, with the effect active
};
extern MixfastProf g_mixfast_prof;
#endif

class Spu2MixerImpl final : public Spu2Mixer {
public:
    static constexpr uint32_t kRamBytes = 0x200000;
    // Decoded samples kept ahead of the pitch counter: a halfword is decoded when at most this many are queued beyond
    // the 4-sample window's oldest
    static constexpr uint32_t kDecodeAhead = 12;

    explicit Spu2MixerImpl(size_t output_frames = 1u << 16);   // output ring capacity (oldest frames dropped)

    void set_param(uint64_t t, uint16_t entry, uint16_t value) override;
    void set_addr(uint64_t t, uint16_t entry, uint32_t addr) override;
    void set_switch(uint64_t t, uint16_t entry, uint32_t value) override;
    void set_core_attr(uint64_t t, uint16_t entry, uint16_t value) override;
    void set_effect_attr(uint64_t t, int core, const Spu2EffectAttr& a) override;
    void voice_trans(uint64_t t, int channel, uint32_t spu_addr, const uint8_t* src, uint32_t n) override;
    uint16_t get_param(uint64_t t, uint16_t entry) override;
    uint32_t get_addr(uint64_t t, uint16_t entry) override;
    uint32_t get_switch(uint64_t t, uint16_t entry) override;
    const uint8_t* sound_ram() const override { return ram_.data(); }
    uint64_t run(uint64_t t, uint32_t* irq_cores) override;
    size_t read_output(int16_t* lr, size_t max_frames) override;

    // ---- building blocks (public for the unit tests) ----
    // One envelope / sweep generator step per sample [spx "Envelope Operation"]: rate = shift << 2 | step index.
    static void env_step(int32_t& level, uint32_t& cnt, int rate, bool dec, bool expo);
    struct Adsr {
        enum Phase : uint8_t { Attack, Decay, Sustain, Release, Off };
        uint16_t adsr1 = 0, adsr2 = 0;
        Phase phase = Off;
        int32_t level = 0;
        uint32_t cnt = 0;
        void key_on() { phase = Attack; level = 0; cnt = 0; }
        void key_off() { if (phase != Off) { phase = Release; cnt = 0; } }
        void mute() { phase = Off; level = 0; cnt = 0; }
        void tick();
        // n ticks; equal to n tick() calls (the steps only, a fixed cycle in closed form)
        void ticks(uint32_t n);
    };
    struct Volume {   // VOLL / VOLR / MVOL: register and the current signed level
        uint16_t reg = 0;
        int32_t level = 0;
        uint32_t cnt = 0;
        void write(uint16_t v);
        void tick();
        bool sweeping() const { return (reg & 0x8000) != 0; }
    };
    // PS-ADPCM [spx]: decode the 4 samples of data halfword `hw` (0..6) of a 16-byte block.
    static void decode_halfword(const uint8_t* block, int hw, int32_t& h1, int32_t& h2, int16_t out[4]);
    static void decode_block(const uint8_t* block, int32_t& h1, int32_t& h2, int16_t out[28]);
    static const int16_t* gauss_table();   // 512 entries [spx]
    static int32_t gauss(uint32_t i, int32_t oldest, int32_t older, int32_t old, int32_t newest);
    static const int16_t* reverb_fir();    // 39 taps [spx]
    // the host's final output from the unclamped mix (Core::host_l / host_r) through a peak limiter instead of the
    // hardware's clamp
    static constexpr int32_t kSoftKnee = 29000;
    static constexpr double kReleaseSeconds = 0.08;
    static int16_t soft_limit(int64_t v);
    struct Limiter {
        static constexpr int kLookahead = 48;
        int64_t ring[kLookahead + 1][2] = {};
        double need[kLookahead + 1] = {};
        int pos = 0;
        double g = 1.0;
        Limiter() { for (double& n : need) n = 1.0; }
        // one frame of the mix in; the frame kLookahead + 1 earlier out, limited
        void step(int64_t l, int64_t r, int16_t& out_l, int16_t& out_r);
    };
    void set_hard_clip(bool on) {   // (B3_AUDIO_HARD_CLIP=1 keeps it on)
        const bool h = on || hard_env_;
        if (h != hard_clip_) limiter_ = Limiter{};   // a switch starts the limiter afresh (no old frames played)
        hard_clip_ = h;
    }

    // vita1, the split mixer (spu2_mixer_split.h): state-only mode keeps what the IOP and the EE can observe
    void set_state_only(bool on) { state_only_ = on; }
    // native mode, B3NATIVE_AUDIOFAST; the split mixer's audio side, spu2_mixer_split.h: audio-only mode.
    void set_audio_fast(bool on) { audio_fast_ = on; }
    // B3NATIVE_AUDIO_NEON, default on; read at construction: the audio-only blocks through NEON passes
    void set_voice_neon(bool on) { voice_neon_ = on; }
    void set_phase_marks(bool on) { phase_marks_ = on; }   // b3host_phase (the Vita's sampler): off on a worker thread
    uint64_t unsafe_events() const { return unsafe_; }
    // the audio-only blocks' lengths (ablk_hist_) and the state-only side's blocks / samples one by one
    const uint64_t* audio_block_hist() const { return ablk_hist_; }
    uint64_t audio_block_samples() const { return ablk_samples_; }
    // platform_rwa.cpp B3NATIVE_AUDIO_TIMES=3: the audio-only blocks' time by part, by `clock` (ns)
    struct PartProbe {
        uint64_t voices_ns = 0, post_ns = 0, voice_samples = 0, blocks = 0;
    };
    void set_part_probe(uint64_t (*clock)()) { part_clock_ = clock; }
    PartProbe take_part_probe() {
        const PartProbe p = part_;
        part_ = PartProbe{};
        return p;
    }
    uint32_t audio_block_cap() const { return blk_a_; }
    uint64_t state_blocks() const { return sblk_n_; }
    uint64_t state_ones() const { return sone_n_; }
    uint64_t state_undos() const { return block_undos_; }
    // unsafe events by kind: [0] a voice entered a block in a full-only area (the rings / an enabled reverb area: its
    // flags byte is mixer output), [1] the IOP read full-only sound RAM
    uint64_t unsafe_kind(int k) const { return unsafe_k_[k & 3]; }
    // false when it cannot (then counted unsafe). Set: such reads are exact, counted in fetched().
    using FlagFetch = bool (*)(void* ctx, uint64_t s, uint32_t lo, uint32_t n, int core, bool in_sample, uint8_t* dst);
    void set_fetch(FlagFetch f, void* ctx) { fetch_ = f; fetch_ctx_ = ctx; }
    uint64_t fetched() const { return fetched_; }
    // the audio side (audio-only blocks): write the voice / MEMOUT / core 0 output rings as render_one does (the full
    // mode always does)
    void set_ring_writes(bool on) { ring_writes_ = on; }
    // the audio side answering a fetch: renders up to s (or s + 1) and copies the bytes as seen (see FlagFetch); false
    // when it already stands past what it can answer
    bool bytes_seen(uint64_t s, uint32_t lo, uint32_t n, int core, bool in_sample, uint8_t* dst);
    void note_sram_read(uint32_t spu, uint32_t n) override;

    // ---- inspection ----
    uint64_t time() const { return t_; }
    uint64_t dropped_frames() const { return dropped_; }
    uint64_t irqs() const { return irq_count_; }
    // run()'s blocks that took the undo snapshot, and those undone (an IRQ before the block's end)
    uint64_t block_snapshots() const { return block_snaps_; }
    uint64_t block_undos() const { return block_undos_; }
    const Adsr& envelope(int hw) const { return core_[hw / 24].v[hw % 24].env; }
    uint32_t nax(int hw) const { return core_[hw / 24].v[hw % 24].nax; }
    uint32_t lsax(int hw) const { return core_[hw / 24].v[hw % 24].lsax; }
    uint32_t endx(int core) const { return core_[core & 1].endx; }
    uint32_t esa(int core) const { return core_[core & 1].esa; }
    uint32_t eea(int core) const { return core_[core & 1].eea; }
    const std::array<uint16_t, 32>& reverb_regs(int core) const { return core_[core & 1].rv; }
    int32_t mvol_level(int core, int ch) const { return core_[core & 1].mvol[ch & 1].level; }
    int32_t core_out(int core, int ch) const { return ch ? core_[core & 1].out_r : core_[core & 1].out_l; }   // the last sample's output (after MVOL)
    uint16_t mmix(int core) const { return core_[core & 1].mmix; }
    int32_t bvol(int core, int ch) const { return core_[core & 1].bvol[ch & 1]; }
    friend struct Spu2MixerTestAccess;   // tests/test_spu2_voice_kernel.cpp (state pokes, the two kernels)

private:
    struct Voice {
        uint16_t pitch = 0;
        Adsr env;
        Volume vol[2];
        uint32_t ssa = 0, lsax = 0;
        bool lsax_written = false;   // LSAX written since key-on: the waveform's loop-start flags are ignored [SPU2 1.3.3]
        uint64_t kon_t = 0;
        bool keyed = false;          // ever keyed on (for the 4-Ts LSAX rule)
        uint32_t block = 0, nax = 2; // current block, next data halfword (byte addresses)
        int32_t h1 = 0, h2 = 0;      // ADPCM predictor history
        std::array<int16_t, 32> q{}; // decoded samples
        uint32_t rd = 0, wr = 0;     // q[rd..rd+3] = oldest..new
        uint32_t counter = 0;        // pitch counter, 12-bit fraction
        int32_t outx = 0;            // last output after the envelope (OUTX)
    };
    struct Core {
        std::array<Voice, 24> v{};
        uint32_t vmix[4] = {0, 0, 0, 0};   // VMIXL, VMIXR, VMIXEL, VMIXER = dry L, dry R, wet L, wet R
        uint32_t pmon = 0, non = 0, endx = 0, kon = 0, koff = 0;
        uint16_t mmix = 0;
        Volume mvol[2];
        int32_t evol[2] = {0, 0}, avol[2] = {0, 0}, bvol[2] = {0, 0};
        bool fx_enable = false, irq_enable = false, mute = false;
        uint16_t noise_clk = 0, spdif = 0;
        uint32_t irqa = 0, tsa = 0, esa = 0, eea = 0x1FFFF, rev_cur = 0;   // byte addresses; rev_cur in words
        std::array<uint16_t, 32> rv{};     // reverb registers, psx-spx order, address fields in 8-byte units
        Spu2EffectAttr fx{};
        // 24 kHz reverb: FIR histories at 48 kHz (input wet L/R, zero-stuffed output L/R).
        std::array<int16_t, 64> fin_l{}, fin_r{}, fout_l{}, fout_r{};
        // noise generator [spx "SPU Noise Generator"]
        int32_t noise_timer = 0;
        uint16_t noise_level = 0;
        int32_t out_l = 0, out_r = 0;      // this sample's core output (after MVOL)
        // the same without the clamps of the dry sums and the output (host only: the sound the player hears; no
        // game-visible state comes from it), for the soft limit of the final output (soft_limit)
        int64_t host_l = 0, host_r = 0;
    };

    // the audio-only block's most samples. PL-1: 256 (was 64), and B3NATIVE_AUDIO_BLOCK=<1..256> (read at construction;
    // default 256, 64 = the old blocks) caps it at run time
    static constexpr uint32_t kBlockA = 256;
    uint32_t blk_a_ = kBlockA;
    alignas(16) int32_t ab_c0_[2][kBlockA] = {}, ab_mv_[2][kBlockA] = {}, ab_bus_[4][kBlockA] = {}, ab_hist_[2][kBlockA + 4] = {},
                        ab_o13_[2][kBlockA] = {};
    alignas(16) int16_t ab_noise_[kBlockA] = {};
    // the audio-only blocks by length (bucket b: [2^b, 2^(b+1)); 8: 256) and their samples, for the probe
    uint64_t ablk_hist_[9] = {}, ablk_samples_ = 0;
    uint64_t (*part_clock_)() = nullptr;
    PartProbe part_;
    void advance(uint64_t t);   // render samples up to t; IRQs on the way are latched into pending_
    void render_one();
    void voice_sample(Core& k, int vi, int32_t prev_outx, int32_t mix[4]);
    void enter_block(Voice& v, uint32_t addr);
    void decode_next(Core& k, int vi);
    static void noise_tick(Core& k);
    void reverb_step(Core& k, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r);
    void render_one_state();
    // audio-only blocks (set_audio_fast)
    bool audio_fast_ = false;
    void render_block_audio(uint32_t n);
    void voice_block_audio(Core& k, int vi, uint32_t n, const int16_t* noise, const int32_t* prev_outx, int32_t* outx,
                           int32_t (*bus)[kBlockA]);
    void decode_next_audio(Core& k, int vi);
    // one halfword decoded into s4 (v.wr / NAX / the block advanced); true at a non-repeating end (the caller mutes the
    // envelope)
    bool decode_chunk_audio(Core& k, int vi, int16_t s4[4]);
    bool voice_neon_ = true;
    // voice_block_audio's work for a voice that is on, not noise, not pitch-modulated (the caller checks); outx as
    // there (nullptr: not kept)
    void voice_block_neon(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]);
    // B3NATIVE_SPU_FAST=1, default 0; read at construction; the audio-only blocks only: voice_block_neon's voices
    void voice_block_fast(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]);
    void voice_block_check(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]);
    bool spu_fast_ = false, spu_check_ = false, spu_said_ = false;
    uint64_t chk_limit_ = 0;   // B3_SPU_FAST_CHECK_BLOCKS=N: the check for the first N audio-only blocks
    struct FastCheck {
        uint64_t blocks = 0, differ = 0, voice_blocks = 0, voice_differ = 0, voice_samples = 0, words = 0, word_differ = 0;
        uint64_t samples = 0, ref_ns = 0, fast_ns = 0;   // (the times: with B3NATIVE_AUDIO_TIMES=3's clock only)
        uint32_t details = 0;
        bool block_bad = false;
    };
    FastCheck fchk_;
    uint64_t fast_zero_ = 0, fast_nofeed_ = 0;   // voice-blocks skipped (envelope 0 / nothing fed)
    alignas(16) int32_t chk_bus_[4][kBlockA] = {}, chk_ox_[kBlockA + 4] = {};
    Voice chk_v0_{}, chk_vr_{};
    void check_report();
    // >= 32 + (0xFFF + (kBlockA + 3) * 0x4000) / 4096 + 4 + kDecodeAhead + 4 (from kBlockA; 320 at 64), whole 16s
    static constexpr uint32_t kLinN = (32 + (0xFFF + (kBlockA + 3) * 0x4000) / 4096 + 4 + kDecodeAhead + 4 + 15) / 16 * 16;
    alignas(16) int16_t nlin_[kLinN] = {};   // the voice's samples rd..: members, not stack (Vita: auto-var zero-init)
    alignas(16) int32_t nlev_[kBlockA + 4] = {}, nvol_[2][kBlockA + 4] = {}, nox_[kBlockA + 4] = {};
    // the audio-only block's per-core mixing after the voices (bus saturation, MEMIN, AVOL, MMIX, the FIRs, the reverb,
    // EVOL, MVOL, the output) in passes over the block; the same arithmetic as render_block_audio's loop
    void post_block_fast(int c, uint32_t n, int32_t (*bus)[kBlockA], int32_t (*mv)[kBlockA], int32_t (*c0)[kBlockA]);
    // the reverb's 28 work-area accesses as offsets from rev_cur - ESA, normalised to [0, size): one compare a sample
    // instead of the wrap; kept per core while ESA / EEA / the registers stay
    struct RevPlan {
        bool valid = false;
        uint32_t esa = 0, eea = 0, sz = 0;
        std::array<uint16_t, 32> rv{};
        uint32_t o[28] = {};
    };
    RevPlan rplan_[2];
    void reverb_fast(Core& k, const RevPlan& p, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r);
    static constexpr uint32_t kHist = 64;   // FIR history kept in front of the block in the linear buffers
    alignas(16) int16_t pin_[2][kHist + kBlockA + 8] = {}, pout_[2][kHist + kBlockA + 8] = {};
    alignas(16) int32_t pdry_[2][kBlockA] = {}, pmin_[2][kBlockA] = {}, prev_[2][kBlockA] = {};
    template <bool kTouch> void reverb_core(Core& k, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r);
    // state-only mode, n (1..kBlock) samples at once, voice by voice (spu2_mixer_impl.cpp).
    static constexpr uint32_t kBlock = 64;
    bool render_block_state(uint32_t n, bool stop_at_irq);
    // whether a block of n samples from now can be refused (render_block_state's undo): an armed core's ring position
    // before its last sample, or a voice fetch / block entry or a reverb access that can reach an armed IRQA
    bool block_ring_hit_before_end(uint32_t n) const;
    bool block_access_may_hit(uint32_t n) const;
    uint64_t block_snaps_ = 0, block_undos_ = 0;
    uint64_t sblk_n_ = 0, sone_n_ = 0;   // state-only blocks taken, samples one by one
    bool vita4_off_ = false;
    bool block_ok() const {
        return state_only_ && !stale_log_ && core_[0].pmon == 0 && core_[1].pmon == 0 && !(fetch_ && voices_near_full_only());
    }
    bool voices_near_full_only() const;
    // a block's flags byte in state-only mode (exact through the fetch source when the block is full-only)
    uint8_t state_flags(uint32_t blk, int core, bool in_sample);
    FlagFetch fetch_ = nullptr;
    void* fetch_ctx_ = nullptr;
    bool in_sample_ = false, in_block_ = false;
    uint64_t fetched_ = 0;
    // the audio side: the output rings written (ring_writes_), the 14 ring words of the last sample rendered for a
    // fetch (bytes_seen) before they were overwritten
    bool ring_writes_ = false;
    uint64_t saved_s_ = ~0ull;
    uint16_t saved_[14] = {};
    void write_rings(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3, const int32_t (*c0)[kBlockA]);
    void write_rings_fast(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3, const int32_t (*c0)[kBlockA]);
    void write_rings_check(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3, const int32_t (*c0)[kBlockA]);
    bool hit_mode_ = false;      // touch() records the first access per core (hit_[c]) instead of firing
    bool hit_armed_[2] = {false, false};
    uint32_t hit_[2] = {0, 0}, cur_j_ = 0, block_hit_ = 0;
    void voice_state(Core& k, int vi);
    // one voice's n samples in render_block_state; _ref is the sample-by-sample loop it replaces (kept for the
    // differential test and B3_SPU_VOICE_REF=1)
    void voice_block_state(Core& k, int vi, uint32_t n);
    void voice_block_state_ref(Core& k, int vi, uint32_t n);
    bool voice_touch_hot(uint32_t nax, uint32_t end) const;
    bool voice_ref_ = false;
    void decode_next_state(Core& k, int vi);
    void reverb_touch(Core& k);
    bool full_only_area(uint32_t a, uint32_t n) const;   // bytes [a, a + n) hold what only the full mixer writes
    bool state_only_ = false, phase_marks_ = true;
    uint64_t unsafe_ = 0;
    uint64_t unsafe_k_[4] = {0, 0, 0, 0};
    uint64_t unsafe_log_ = std::getenv("B3_SPU_UNSAFE_LOG") ? std::strtoull(std::getenv("B3_SPU_UNSAFE_LOG"), nullptr, 0) + 1 : 0;   // log from sample n-1
    uint32_t unsafe_logged_ = 0;
    void touch(uint32_t byte_addr);   // an SPU2 access: IRQA match
    uint16_t rd16(uint32_t word) const { return static_cast<uint16_t>(ram_[(word * 2) & (kRamBytes - 1)] | ram_[(word * 2 + 1) & (kRamBytes - 1)] << 8); }
    void wr16(uint32_t word, int32_t v) {
        const uint32_t a = (word * 2) & (kRamBytes - 1);
        ram_[a] = static_cast<uint8_t>(v);
        ram_[a + 1] = static_cast<uint8_t>(v >> 8);
    }
    Voice& voice(uint16_t entry) { return core_[entry & 1].v[(entry >> 1) & 0x1F]; }
    void key_on(int c, uint32_t mask);
    void key_off(int c, uint32_t mask);

    std::vector<uint8_t> ram_;
    bool hard_clip_ = false;   // audioq (limit)
    bool hard_env_ = false;    // B3_AUDIO_HARD_CLIP=1
    Limiter limiter_;          // audioq
    // B3_SPU_STALE_LOG=1: a voice entering a 16-byte block it (or another voice) already played since that block was
    // last uploaded, in a region uploaded more than once (a stream's ring, not a sound bank)
    bool stale_log_ = false;
    std::vector<uint32_t> wgen_, pgen_;
    uint64_t stale_count_ = 0, stale_last_t_ = 0;
    std::array<Core, 2> core_{};
    uint64_t t_ = 0;
    uint32_t pending_ = 0;
    uint64_t irq_count_ = 0;
    std::map<uint16_t, uint32_t> regs_;   // anything not modelled, for read-back
    // output ring
    std::vector<int16_t> out_;
    size_t out_cap_, out_head_ = 0, out_size_ = 0;
    uint64_t dropped_ = 0;
};

}  // namespace b3audio

#endif
