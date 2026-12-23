// The SPU2-equivalent mixer (spu2_mixer_impl.h). Sources and tags as listed there. Where the sources disagree or are
// silent, the choice made here:
//   - Decode timing: the ADPCM decoder runs ahead of the pitch counter
//   - LSAX: key-on copies SSA to LSAX [spx]; a block with LOOP/START latches its address into LSAX unless LSAX was
//   - Non-repeating end (flags 1): ENDX, jump to LSAX
//   - ADPCM: filters 0-4 [spx]; filters 5-15 decode as filter 0 [G]
//   - Pitch: step > 0x3FFF becomes 0x4000 [spx; SPU2 2.1.2 gives 0x3FFF as the maximum]
//   - Gaussian: the 512-entry table of spx (rows sum to 0x7F7F..0x7F81)
//   - Envelope / sweep rate: spx's cycles / step rule
//   - Volume sweeps: magnitude stepped like the envelope
//   - Mixing: per voice (out * vol) >> 15 into the four buses by VMIX
//   - Reverb: spx's formula on the SPU2 work area ESA..EEA (word addresses, wrap inside it)
#include "spu2_mixer_impl.h"
// sub-phases of RW Audio's time for the Vita's sampler (src/b3host/hw.cpp b3host_phase): 7 the voices, 8 the effect
// (FIRs, reverb); the rest of the mixer and the executor stay 5 (platform_rwa.cpp)
#if defined(__vita__)
extern "C" volatile int b3host_phase;
#define B3_AUDIO_PHASE(p) (phase_marks_ ? (void)(b3host_phase = (p)) : (void)0)
#else
#define B3_AUDIO_PHASE(p) ((void)0)
#endif
#include "b3port/fileio.h"   // UTF-8 paths
#include <vector>
#include <array>
#include <optional>
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace b3audio {

namespace {
#include "spu2_tables.inc"

constexpr int32_t clamp16(int32_t v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : v); }
// clamp16 as one instruction on the A9
inline int32_t sat16(int32_t v) {
#if defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH >= 6
    int32_t r;
    __asm__("ssat %0, #16, %1" : "=r"(r) : "r"(v));
    return r;
#else
    return clamp16(v);
#endif
}
constexpr uint32_t kMask = Spu2MixerImpl::kRamBytes - 1;
constexpr uint32_t floor16(uint32_t a) { return a & (Spu2MixerImpl::kRamBytes - 16); }   // sceSdSetAddr [libsd 0x37DC]

// Reverb register indices, psx-spx order (spu2_tables.inc).
enum Rv {
    dAPF1, dAPF2, vIIR, vCOMB1, vCOMB2, vCOMB3, vCOMB4, vWALL, vAPF1, vAPF2, mLSAME, mRSAME, mLCOMB1, mRCOMB1, mLCOMB2,
    mRCOMB2, dLSAME, dRSAME, mLDIFF, mRDIFF, mLCOMB3, mRCOMB3, mLCOMB4, mRCOMB4, dLDIFF, dRDIFF, mLAPF1, mRAPF1,
    mLAPF2, mRAPF2, vLIN, vRIN
};
}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Building blocks

void Spu2MixerImpl::env_step(int32_t& level, uint32_t& cnt, int rate, bool dec, bool expo) {
    if (rate >= 0x7F) return;
    const int shift = rate >> 2;
    const int32_t base = dec ? -8 + (rate & 3) : 7 - (rate & 3);
    uint32_t cycles = 1u << (shift > 11 ? shift - 11 : 0);
    int32_t step = base * (1 << (shift < 11 ? 11 - shift : 0));
    if (expo && !dec && level > 0x6000) cycles <<= 2;
    if (expo && dec) step = (step * level) >> 15;
    if (++cnt < cycles) return;
    cnt = 0;
    level = std::clamp(level + step, 0, 0x7FFF);
}

void Spu2MixerImpl::Adsr::tick() {
    switch (phase) {
    case Attack:
        env_step(level, cnt, (adsr1 >> 8) & 0x7F, false, adsr1 & 0x8000);
        if (level >= 0x7FFF) { phase = Decay; cnt = 0; }
        break;
    case Decay:
        env_step(level, cnt, ((adsr1 >> 4) & 0xF) << 2, true, true);
        if (level <= ((adsr1 & 0xF) + 1) * 0x800) { phase = Sustain; cnt = 0; }
        break;
    case Sustain:
        env_step(level, cnt, (adsr2 >> 6) & 0x7F, adsr2 & 0x4000, adsr2 & 0x8000);
        break;
    case Release:
        env_step(level, cnt, (adsr2 & 0x1F) << 2, true, adsr2 & 0x20);
        if (level <= 0) mute();
        break;
    case Off: break;
    }
}

// n tick() calls by their steps. Between two steps a tick only counts (++cnt) and the level, hence the phase's exit
// test (Attack: level >= 0x7FFF, Decay: level <= the sustain level, Release: level <= 0), stays as it was
void Spu2MixerImpl::Adsr::ticks(uint32_t n) {
    while (n) {
        int rate;
        bool dec, expo, exits;
        switch (phase) {
        case Attack: rate = (adsr1 >> 8) & 0x7F; dec = false; expo = adsr1 & 0x8000; exits = level >= 0x7FFF; break;
        case Decay: rate = ((adsr1 >> 4) & 0xF) << 2; dec = true; expo = true; exits = level <= ((adsr1 & 0xF) + 1) * 0x800; break;
        case Sustain: rate = (adsr2 >> 6) & 0x7F; dec = adsr2 & 0x4000; expo = adsr2 & 0x8000; exits = false; break;
        case Release: rate = (adsr2 & 0x1F) << 2; dec = true; expo = adsr2 & 0x20; exits = level <= 0; break;
        default: return;   // Off
        }
        if (exits) { tick(); --n; continue; }
        if (rate >= 0x7F) return;   // env_step leaves level and cnt; the exit test stays false
        const int shift = rate >> 2;
        uint32_t cycles = 1u << (shift > 11 ? shift - 11 : 0);
        if (expo && !dec && level > 0x6000) cycles <<= 2;
        const uint32_t k = cnt + 1 >= cycles ? 1 : cycles - cnt;   // ticks up to and including the next step
        if (k > n) { cnt += n; return; }
        cnt += k - 1;
        n -= k;
        const Phase p0 = phase;
        const int32_t l0 = level;
        tick();   // the step
        if (phase == p0 && level == l0) { cnt = n & (cycles - 1); return; }
    }
}

void Spu2MixerImpl::Volume::write(uint16_t v) {
    reg = v;
    cnt = 0;
    if (!(v & 0x8000)) level = static_cast<int16_t>(v << 1);   // fixed: volume / 2, 15-bit signed [SPU2, spx]
}

void Spu2MixerImpl::Volume::tick() {
    if (!(reg & 0x8000)) return;
    const bool expo = reg & 0x4000, dec = reg & 0x2000;
    const bool neg = (expo && dec) ? level < 0 : (reg & 0x1000) != 0;
    int32_t mag = std::min(level < 0 ? -level : level, 0x7FFF);
    env_step(mag, cnt, reg & 0x7F, dec, expo);
    level = neg ? -mag : mag;
}

void Spu2MixerImpl::decode_halfword(const uint8_t* block, int hw, int32_t& h1, int32_t& h2, int16_t out[4]) {
    static const int32_t f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    int shift = block[0] & 0xF;
    if (shift > 12) shift = 9;
    int filter = (block[0] >> 4) & 0xF;
    if (filter > 4) filter = 0;
    const uint32_t d = static_cast<uint32_t>(block[2 + 2 * hw] | block[3 + 2 * hw] << 8);
    // the predictor in locals (through the references the A9 code reloaded / stored them every sample); the nibble's
    // (int16)(nibble << 12) >> shift as (int32)(nibble at bits 28..31) >> (16 + shift) (shift <= 12: exact)
    const int32_t a = f0[filter], b = f1[filter];
    const uint32_t d28 = d << 16;   // nibble i at bits 16 + 4i .. 19 + 4i
    const int sh = 16 + shift;
    int32_t p1 = h1, p2 = h2;
    for (int i = 0; i < 4; ++i) {
        const int32_t t = static_cast<int32_t>((d28 << (12 - 4 * i)) & 0xF0000000u) >> sh;
        const int32_t s = sat16(t + ((p1 * a + p2 * b + 32) >> 6));
        out[i] = static_cast<int16_t>(s);
        p2 = p1;
        p1 = s;
    }
    h1 = p1;
    h2 = p2;
}

void Spu2MixerImpl::decode_block(const uint8_t* block, int32_t& h1, int32_t& h2, int16_t out[28]) {
    for (int hw = 0; hw < 7; ++hw) decode_halfword(block, hw, h1, h2, out + 4 * hw);
}

const int16_t* Spu2MixerImpl::gauss_table() { return kGauss; }
const int16_t* Spu2MixerImpl::reverb_fir() { return kReverbFir; }

int16_t Spu2MixerImpl::soft_limit(int64_t v) {
    const int64_t a = v < 0 ? -v : v;
    if (a <= kSoftKnee) return static_cast<int16_t>(v);
    const double room = 32767.0 - kSoftKnee;
    const double y = kSoftKnee + room * std::tanh(double(a - kSoftKnee) / room);   // slope 1 at the knee, 32767 at infinity
    const int32_t r = std::min(32767, int32_t(std::lround(y)));
    return static_cast<int16_t>(v < 0 ? -r : r);
}

void Spu2MixerImpl::Limiter::step(int64_t l, int64_t r, int16_t& out_l, int16_t& out_r) {
    static const double kRelease = 1.0 - std::exp(-1.0 / (kReleaseSeconds * 48000.0));
    static const double kAttack = 1.0 - std::exp(-5.0 / kLookahead);   // ~99 % of the way within the lookahead
    // the oldest frame goes out; the new one takes its place
    const int64_t ol = ring[pos][0], orr = ring[pos][1];
    ring[pos][0] = l;
    ring[pos][1] = r;
    const int64_t peak = std::max(l < 0 ? -l : l, r < 0 ? -r : r);
    need[pos] = peak > kSoftKnee ? double(kSoftKnee) / double(peak) : 1.0;
    pos = (pos + 1) % (kLookahead + 1);
    double gmin = 1.0;
    for (const double n : need) gmin = std::min(gmin, n);   // the lowest gain the coming millisecond needs
    if (gmin < g) g += (gmin - g) * kAttack;
    else if (g < 1.0) g = 1.0 - g < 1e-6 ? 1.0 : std::min(1.0, g + (1.0 - g) * kRelease);   // release (to exactly 1)
    if (g >= 1.0) {   // (the identity: the hardware's value whenever it was in range)
        out_l = soft_limit(ol);
        out_r = soft_limit(orr);
        return;
    }
    out_l = soft_limit(std::llround(double(ol) * g));
    out_r = soft_limit(std::llround(double(orr) * g));
}

int32_t Spu2MixerImpl::gauss(uint32_t i, int32_t oldest, int32_t older, int32_t old, int32_t newest) {
    i &= 0xFF;
    return ((kGauss[0x0FF - i] * oldest) >> 15) + ((kGauss[0x1FF - i] * older) >> 15) +
           ((kGauss[0x100 + i] * old) >> 15) + ((kGauss[i] * newest) >> 15);
}

// ---------------------------------------------------------------------------------------------------------------
// Construction, time, output

Spu2MixerImpl::Spu2MixerImpl(size_t output_frames)
    : ram_(kRamBytes, 0), out_(std::max<size_t>(1, output_frames) * 2, 0), out_cap_(std::max<size_t>(1, output_frames)) {
    const char* e = std::getenv("B3_SPU_STALE_LOG");
    stale_log_ = e && *e && *e != '0';
    const char* r = std::getenv("B3_SPU_VOICE_REF");   // the sample-by-sample voice loop (A/B)
    voice_ref_ = r && *r && *r != '0';
    const char* c = std::getenv("B3_SPU_BLOCK_CLIP");
    vita4_off_ = c && c[0] == '0' && c[1] == 0;
    const char* nn = std::getenv("B3NATIVE_AUDIO_NEON");   // 0 = the scalar voice loop (A/B)
    voice_neon_ = !(nn && nn[0] == '0' && nn[1] == 0);
    {   // spu2_mixer_impl.h voice_block_fast: default off; the check implies it
        const char* f = std::getenv("B3NATIVE_SPU_FAST");
        const char* ck = std::getenv("B3_SPU_FAST_CHECK");
        spu_check_ = ck && ck[0] == '1' && ck[1] == 0;
        spu_fast_ = spu_check_ || (f && f[0] == '1' && f[1] == 0);
        const char* cb = std::getenv("B3_SPU_FAST_CHECK_BLOCKS");   // the check's N blocks (0 / unset: every block)
        chk_limit_ = cb && *cb ? std::strtoull(cb, nullptr, 0) : 0;
    }
    if (const char* b = std::getenv("B3NATIVE_AUDIO_BLOCK"); b && *b) {   // the audio-only block's cap
        const long v = std::strtol(b, nullptr, 10);
        blk_a_ = static_cast<uint32_t>(std::min<long>(std::max<long>(v, 1), kBlockA));
    }
    {   // B3_AUDIO_HARD_CLIP=1: the output clamped as the hardware's (no soft limit)
        const char* h = std::getenv("B3_AUDIO_HARD_CLIP");
#if defined(__vita__)
        // merge: the Vita keeps the hardware's clamped output (SOUND OUTPUT: Original) whatever the setting: the
        // limiter's per-sample double maths and 1 ms delay are not taken there; B3_AUDIO_HARD_CLIP=0 tries Clean
        hard_env_ = hard_clip_ = !(h && h[0] == '0' && h[1] == 0);
#else
        hard_env_ = hard_clip_ = h && *h == '1';
#endif
    }
    if (stale_log_) { wgen_.assign(kRamBytes / 16, 0); pgen_.assign(kRamBytes / 16, 0); }
}

void Spu2MixerImpl::advance(uint64_t t) {
    if (audio_fast_) {
        while (t_ < t) render_block_audio(static_cast<uint32_t>(std::min<uint64_t>(t - t_, blk_a_)));
        return;
    }
    if (state_only_)
        while (t_ < t) {
            if (block_ok()) render_block_state(static_cast<uint32_t>(std::min<uint64_t>(t - t_, kBlock)), false);
            else render_one_state();
        }
    else
        while (t_ < t) render_one();
}

uint64_t Spu2MixerImpl::run(uint64_t t, uint32_t* irq_cores) {
    *irq_cores = 0;
    if (audio_fast_) {   // audio only, no IRQ (set_audio_fast)
        advance(t);
        pending_ = 0;
        return t_;
    }
    if (state_only_)
        while (pending_ == 0 && t_ < t) {
            if (block_ok()) {
                // a block ends at the first armed ring position (its hit is then the block's last sample: never
                // undone).
                uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(t - t_, kBlock));
                for (int c = 0; c < 2 && !vita4_off_; ++c) {
                    if (!core_[c].irq_enable) continue;
                    const int rp = sd::ring_irq_pos(core_[c].irqa);
                    if (rp < 0) continue;
                    const uint32_t j = (static_cast<uint32_t>(rp) - static_cast<uint32_t>(t_ & 511)) & 511u;
                    if (j + 1 < n) n = j + 1;
                }
                if (render_block_state(n, true)) {
                    ++sblk_n_;
                    continue;
                }
            }
            // a block refused (an IRQ inside it) or not possible: sample by sample up to the access (or one sample)
            const uint32_t m = block_ok() ? block_hit_ + 1 : 1;
            for (uint32_t j = 0; j < m && pending_ == 0 && t_ < t; ++j) {
                render_one_state();
                ++sone_n_;
            }
        }
    else
        while (pending_ == 0 && t_ < t) render_one();
    if (pending_ != 0) {
        *irq_cores = pending_;
        pending_ = 0;
        ++irq_count_;
    }
    return t_;
}

size_t Spu2MixerImpl::read_output(int16_t* lr, size_t max_frames) {
    const size_t n = std::min(max_frames, out_size_);
    for (size_t k = 0; k < n; ++k) {
        const size_t i = (out_head_ + k) % out_cap_;
        lr[2 * k] = out_[2 * i];
        lr[2 * k + 1] = out_[2 * i + 1];
    }
    out_head_ = (out_head_ + n) % out_cap_;
    out_size_ -= n;
    return n;
}

void Spu2MixerImpl::touch(uint32_t a) {
    if (hit_mode_) {   // render_block_state: the first access per armed core, by sample index
        for (int c = 0; c < 2; ++c)
            if (hit_armed_[c] && core_[c].irqa == a && cur_j_ < hit_[c]) hit_[c] = cur_j_;
        return;
    }
    if (!core_[0].irq_enable && !core_[1].irq_enable) return;   // nothing armed (most samples): no compare
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        if (k.irq_enable && k.irqa == a) {
            k.irq_enable = false;
            pending_ |= 1u << c;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Voices

namespace {
std::vector<std::pair<uint32_t, uint32_t>> g_stream_rings;   // [base, end) in bytes
bool in_stream_ring(uint32_t a) {
    for (const auto& r : g_stream_rings) if (a >= r.first && a < r.second) return true;
    return false;
}
}  // namespace
void spu2_mark_stream_ring(uint32_t base, uint32_t len) {
    for (const auto& r : g_stream_rings) if (r.first == base && r.second == base + len) return;
    g_stream_rings.emplace_back(base, base + len);
    if (std::getenv("B3_SPU_STALE_LOG")) std::fprintf(stderr, "spu2: stream ring 0x%05X..0x%05X\n", base, base + len);
}
void Spu2MixerImpl::enter_block(Voice& v, uint32_t addr) {
    v.block = floor16(addr);
    touch(v.block);
    if (state_only_ && unsafe_log_ && t_ + 1 >= unsafe_log_ && full_only_area(v.block, 16) && unsafe_logged_ < 400) {   // B3_SPU_UNSAFE_LOG=<from sample>
        ++unsafe_logged_;
        std::fprintf(stderr, "spu2 unsafe: t %llu voice block 0x%05X env %d level %d flags %02X\n", (unsigned long long)t_,
                     v.block & kMask, int(v.env.phase), int(v.env.level), ram_[(v.block & kMask) + 1]);
    }
    if (stale_log_) {
        static const struct Tr { uint32_t lo = 0, hi = 0; double from = 0, to = 0; } tr = [] {
            Tr x; const char* e = std::getenv("B3_SPU_TRACE_RING");
            if (e) std::sscanf(e, "%x,%x,%lf,%lf", &x.lo, &x.hi, &x.from, &x.to);
            return x; }();
        const double ts = double(t_) / 48000.0;
        if (tr.hi && (v.block & kMask) >= tr.lo && (v.block & kMask) < tr.hi && ts >= tr.from && ts < tr.to && (v.block & 0xFF) == 0)
            std::fprintf(stderr, "spu2 trace: t %.3f play 0x%05X env %d lvl %d nax 0x%05X\n", ts, v.block & kMask, int(v.env.phase), int(v.env.level), v.nax & kMask);
        const uint32_t b = (v.block & kMask) >> 4;
        const bool audible = v.env.phase != Adsr::Off && v.env.level > 0;
        if (audible && v.pitch == 0x0AAA && wgen_[b] >= 2 && pgen_[b] == wgen_[b] + 1 && in_stream_ring(v.block & kMask) &&
            std::getenv("B3_SPU_STALE_32K")) {   // the 32 kHz (music / speech) voices' stale blocks
            static int last_s = -1, last_v = -1;
            static unsigned n = 0;
            const int sec = int(t_ / 48000), vi = int(&v - &core_[0].v[0]);
            if (sec != last_s || vi != last_v) {
                if (n) std::fprintf(stderr, "spu2: 32k stale voice %d second %d (VBlank ~%d): %u blocks\n", last_v, last_s, last_s * 60, n);
                last_s = sec; last_v = vi; n = 0;
            }
            ++n;
        }
        if (audible && wgen_[b] >= 2 && pgen_[b] == wgen_[b] + 1 && in_stream_ring(v.block & kMask)) {
            ++stale_count_;
            if (t_ >= stale_last_t_ + 48000 || stale_count_ == 1) {   // at most a line a second
                std::fprintf(stderr, "spu2: stale replay: block 0x%05X (uploaded %u times) played again without a new upload, "
                             "t %.2f s (VBlank ~%.0f), %llu so far; pitch 0x%04X env %d level %d voice %d\n", v.block & kMask, wgen_[b],
                             double(t_) / 48000.0, double(t_) / 800.0, static_cast<unsigned long long>(stale_count_), v.pitch,
                             int(v.env.phase), int(v.env.level),
                             int(&v - &core_[0].v[0]) < 24 && int(&v - &core_[0].v[0]) >= 0 ? int(&v - &core_[0].v[0]) : 100 + int(&v - &core_[1].v[0]));
                stale_last_t_ = t_;
            }
        }
        if (audible) pgen_[b] = wgen_[b] + 1;   // a silent pass (released, off) is not a play
    }
    // LOOP/START (in state-only mode through state_flags: exact in the rings / an enabled reverb area)
    const uint8_t fl = state_only_ ? state_flags(v.block, &v >= &core_[1].v[0] ? 1 : 0, in_sample_) : ram_[v.block + 1];
    if ((fl & 4) && !v.lsax_written) v.lsax = v.block;
    v.nax = v.block + 2;
}

void Spu2MixerImpl::decode_next(Core& k, int vi) {
    Voice& v = k.v[vi];
    const uint32_t blk = v.block;
    touch(v.nax);
    int16_t s4[4] = {0, 0, 0, 0};
    if (v.env.phase != Adsr::Off) decode_halfword(&ram_[blk], static_cast<int>((v.nax - blk) / 2 - 1), v.h1, v.h2, s4);
    for (int i = 0; i < 4; ++i) v.q[(v.wr + i) & 31] = s4[i];
    v.wr += 4;
    v.nax += 2;
    if (v.nax < blk + 16) return;
    const uint8_t flags = ram_[blk + 1];
    uint32_t next = blk + 16;
    if (flags & 1) {   // LOOP/END
        k.endx |= 1u << vi;
        next = v.lsax;
        if (!(flags & 2)) v.env.mute();
    }
    enter_block(v, next & kMask);
}

void Spu2MixerImpl::noise_tick(Core& k) {
    const int shift = (k.noise_clk >> 2) & 0xF, step = (k.noise_clk & 3) + 4;
    k.noise_timer -= step;
    const uint16_t l = k.noise_level;
    const uint16_t parity = ((l >> 15) ^ (l >> 12) ^ (l >> 11) ^ (l >> 10) ^ 1) & 1;
    if (k.noise_timer < 0) {
        k.noise_level = static_cast<uint16_t>(l << 1 | parity);
        k.noise_timer += 0x20000 >> shift;
        if (k.noise_timer < 0) k.noise_timer += 0x20000 >> shift;
    }
}

void Spu2MixerImpl::voice_sample(Core& k, int vi, int32_t prev_outx, int32_t mix[4]) {
    Voice& v = k.v[vi];
    if (v.vol[0].sweeping()) v.vol[0].tick();
    if (v.vol[1].sweeping()) v.vol[1].tick();
    if (v.wr - v.rd <= kDecodeAhead) decode_next(k, vi);
    v.outx = 0;
    if (v.env.phase != Adsr::Off) {
        const int32_t s = (k.non >> vi & 1) ? static_cast<int16_t>(k.noise_level)
                                            : gauss((v.counter >> 4) & 0xFF, v.q[v.rd & 31], v.q[(v.rd + 1) & 31],
                                                    v.q[(v.rd + 2) & 31], v.q[(v.rd + 3) & 31]);
        v.env.tick();
        v.outx = (s * v.env.level) >> 15;
    }
    uint32_t step = v.pitch;
    if (vi > 0 && (k.pmon >> vi & 1)) {   // [spx "Pitch Counter"]
        const int32_t f = prev_outx + 0x8000;
        step = static_cast<uint32_t>((static_cast<int32_t>(static_cast<int16_t>(v.pitch)) * f) >> 15) & 0xFFFF;
    }
    if (step > 0x3FFF) step = 0x4000;
    v.counter += step;
    v.rd += v.counter >> 12;
    v.counter &= 0xFFF;
    if (v.outx == 0) return;
    const int32_t l = (v.outx * v.vol[0].level) >> 15, r = (v.outx * v.vol[1].level) >> 15;
    const uint32_t bit = 1u << vi;
    if (k.vmix[0] & bit) mix[0] += l;
    if (k.vmix[1] & bit) mix[1] += r;
    if (k.vmix[2] & bit) mix[2] += l;
    if (k.vmix[3] & bit) mix[3] += r;
}

void Spu2MixerImpl::key_on(int c, uint32_t mask) {
    Core& k = core_[c];
    for (int vi = 0; vi < 24; ++vi) {
        if (!(mask & (1u << vi))) continue;
        Voice& v = k.v[vi];
        if (stale_log_ && in_stream_ring(v.ssa & kMask))
            std::fprintf(stderr, "spu2: key on core %d voice %d ssa 0x%05X pitch 0x%04X t %.2f s (VBlank ~%.0f)\n", c, vi,
                         v.ssa & kMask, v.pitch, double(t_) / 48000.0, double(t_) / 800.0);
        v.env.key_on();
        v.lsax = v.ssa;   // [spx "Key ON ... copies Voice Start Address to Voice Repeat Address"]
        v.lsax_written = false;
        v.kon_t = t_;
        v.keyed = true;
        v.h1 = v.h2 = 0;
        v.q.fill(0);
        v.rd = v.wr = 0;
        v.counter = 0;
        v.outx = 0;
        k.endx &= ~(1u << vi);
        enter_block(v, v.ssa);
    }
}

void Spu2MixerImpl::key_off(int c, uint32_t mask) {
    for (int vi = 0; vi < 24; ++vi)
        if (mask & (1u << vi)) {
            Voice& v = core_[c].v[vi];
            if (stale_log_ && in_stream_ring(v.block & kMask))
                std::fprintf(stderr, "spu2: key off core %d voice %d at 0x%05X t %.2f s (VBlank ~%.0f)\n", c, vi, v.block & kMask,
                             double(t_) / 48000.0, double(t_) / 800.0);
            v.env.key_off();
        }
}

// ---------------------------------------------------------------------------------------------------------------
// Reverb [spx "SPU Reverb Formula"] at 24 kHz on the core's work area.

// the body, with (kTouch) or without (the audio-only mode) its IRQ accesses
template <bool kTouch>
void Spu2MixerImpl::reverb_core(Core& k, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r) {
    const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
    out_l = out_r = 0;
    if (eea < esa) return;
    const int64_t size = static_cast<int64_t>(eea) - esa + 1;
    const bool en = k.fx_enable;
    // the work-area address in 32-bit arithmetic, one wrap (the int64 % was a libgcc division on 32-bit ARM, ~30 a
    // reverb sample: ~8 ms a VBlank on the Vita); the % only when an offset spans the area more than once.
    const int32_t sz = static_cast<int32_t>(size);
    const auto addr = [&](int64_t off) -> uint32_t {
        int32_t x = static_cast<int32_t>(k.rev_cur) - static_cast<int32_t>(esa) + static_cast<int32_t>(off);
        if (x >= sz) {
            x -= sz;
            if (x >= sz) x %= sz;
        } else if (x < 0) {
            x += sz;
            if (x < 0) {
                x %= sz;
                if (x < 0) x += sz;
            }
        }
        return esa + static_cast<uint32_t>(x);
    };
    const auto rd = [&](int64_t off) -> int32_t {
        const uint32_t a = addr(off);
        if (kTouch && en) touch((a * 2) & kMask);
        return static_cast<int16_t>(rd16(a));
    };
    const auto wr = [&](int64_t off, int32_t v) {
        const uint32_t a = addr(off);
        if (kTouch) touch((a * 2) & kMask);
        wr16(a, clamp16(v));
    };
    const auto vol = [&](int i) -> int32_t { return static_cast<int16_t>(k.rv[i]); };
    const auto ofs = [&](int i) -> int64_t { return static_cast<int64_t>(k.rv[i]) * 4; };   // 8-byte units -> words
    const auto mul = [](int32_t a, int32_t b) -> int32_t { return (a * b) >> 15; };

    const int32_t lin = mul(vol(vLIN), in_l), rin = mul(vol(vRIN), in_r);
    if (en) {
        const auto same_diff = [&](int m, int d, int32_t in) {
            const int32_t prev = rd(ofs(m) - 1);
            wr(ofs(m), mul(in + mul(rd(ofs(d)), vol(vWALL)) - prev, vol(vIIR)) + prev);
        };
        same_diff(mLSAME, dLSAME, lin);
        same_diff(mRSAME, dRSAME, rin);
        same_diff(mLDIFF, dRDIFF, lin);
        same_diff(mRDIFF, dLDIFF, rin);
    }
    int32_t l = mul(vol(vCOMB1), rd(ofs(mLCOMB1))) + mul(vol(vCOMB2), rd(ofs(mLCOMB2))) +
                mul(vol(vCOMB3), rd(ofs(mLCOMB3))) + mul(vol(vCOMB4), rd(ofs(mLCOMB4)));
    int32_t r = mul(vol(vCOMB1), rd(ofs(mRCOMB1))) + mul(vol(vCOMB2), rd(ofs(mRCOMB2))) +
                mul(vol(vCOMB3), rd(ofs(mRCOMB3))) + mul(vol(vCOMB4), rd(ofs(mRCOMB4)));
    const auto apf = [&](int32_t x, int m, int d, int v) -> int32_t {
        const int32_t t = rd(ofs(m) - ofs(d));
        x = clamp16(x - mul(vol(v), t));
        if (en) wr(ofs(m), x);
        return clamp16(mul(x, vol(v)) + t);
    };
    l = apf(l, mLAPF1, dAPF1, vAPF1);
    r = apf(r, mRAPF1, dAPF1, vAPF1);
    l = apf(l, mLAPF2, dAPF2, vAPF2);
    r = apf(r, mRAPF2, dAPF2, vAPF2);
    out_l = clamp16(l);
    out_r = clamp16(r);
}

void Spu2MixerImpl::reverb_step(Core& k, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r) {
    reverb_core<true>(k, in_l, in_r, out_l, out_r);
}

// ---------------------------------------------------------------------------------------------------------------
// One output sample

void Spu2MixerImpl::render_one() {
    const uint32_t pos = static_cast<uint32_t>(t_ & 511), hi = static_cast<uint32_t>(t_ & 63);
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        noise_tick(k);
        if (k.mvol[0].sweeping()) k.mvol[0].tick();
        if (k.mvol[1].sweeping()) k.mvol[1].tick();
        int32_t mix[4] = {0, 0, 0, 0};
        int32_t prev = 0;   // the previous voice's OUTX before this sample (PMON, 1 Ts before)
        B3_AUDIO_PHASE(7);
        for (int vi = 0; vi < 24; ++vi) {
            const int32_t old = k.v[vi].outx;
            voice_sample(k, vi, prev, mix);
            prev = old;
        }
        B3_AUDIO_PHASE(5);
        const int32_t vdl = clamp16(mix[0]), vdr = clamp16(mix[1]), vwl = clamp16(mix[2]), vwr = clamp16(mix[3]);
        // Output rings [SPU2 2.3]: voice 1 / 3 OUTX, then the mixed voice buses (MEMOUT).
        const uint32_t vo = c ? 0xC00 : 0x400, mo = c ? 0x1800 : 0x1000, mi = c ? 0x2400 : 0x2000;
        wr16(vo + pos, k.v[1].outx);
        wr16(vo + 0x200 + pos, k.v[3].outx);
        wr16(mo + pos, vdl);
        wr16(mo + 0x200 + pos, vdr);
        wr16(mo + 0x400 + pos, vwl);
        wr16(mo + 0x600 + pos, vwr);
        // Sound data input (MEMIN) through BVOL; core 1's external input = core 0's output through AVOL [SPU2 2.4].
        const int32_t min_l = (static_cast<int16_t>(rd16(mi + pos)) * k.bvol[0]) >> 15;
        const int32_t min_r = (static_cast<int16_t>(rd16(mi + 0x200 + pos)) * k.bvol[1]) >> 15;
        int32_t sin_l = 0, sin_r = 0;
        int64_t hsin_l = 0, hsin_r = 0;   // core 0's unclamped output through AVOL (the host's path)
        if (c == 1) {
            wr16(0x800 + pos, core_[0].out_l);
            wr16(0xA00 + pos, core_[0].out_r);
            sin_l = (core_[0].out_l * k.avol[0]) >> 15;
            sin_r = (core_[0].out_r * k.avol[1]) >> 15;
            hsin_l = (core_[0].host_l * k.avol[0]) >> 15;
            hsin_r = (core_[0].host_r * k.avol[1]) >> 15;
        }
        const uint16_t m = k.mmix;   // sdmacro SD_MMIX_*: 0x800 MSNDL .. 0x100 MSNDER, 0x80 MINL .., 0x8 SINL ..
        const int32_t dry_l = clamp16((m & 0x800 ? vdl : 0) + (m & 0x80 ? min_l : 0) + (m & 0x8 ? sin_l : 0));
        const int32_t dry_r = clamp16((m & 0x400 ? vdr : 0) + (m & 0x40 ? min_r : 0) + (m & 0x4 ? sin_r : 0));
        const int32_t wet_l = clamp16((m & 0x200 ? vwl : 0) + (m & 0x20 ? min_l : 0) + (m & 0x2 ? sin_l : 0));
        const int32_t wet_r = clamp16((m & 0x100 ? vwr : 0) + (m & 0x10 ? min_r : 0) + (m & 0x1 ? sin_r : 0));
        // Effect: 48 -> 24 kHz FIR, the reverb on even samples, 24 -> 48 kHz FIR, EVOL.
        B3_AUDIO_PHASE(8);
        k.fin_l[hi] = static_cast<int16_t>(wet_l);
        k.fin_r[hi] = static_cast<int16_t>(wet_r);
        int32_t rev_l = 0, rev_r = 0;
        const bool active = k.fx_enable || k.evol[0] != 0 || k.evol[1] != 0;
        if ((t_ & 1) == 0) {
            int32_t ol = 0, orr = 0;
            if (active) {
                int32_t il = 0, ir = 0;
                for (int j = 0; j < 39; ++j) {
                    if (kReverbFir[j] == 0) continue;
                    il += kReverbFir[j] * k.fin_l[(t_ - j) & 63];
                    ir += kReverbFir[j] * k.fin_r[(t_ - j) & 63];
                }
                reverb_step(k, clamp16(il >> 15), clamp16(ir >> 15), ol, orr);
            }
            k.fout_l[hi] = static_cast<int16_t>(ol);
            k.fout_r[hi] = static_cast<int16_t>(orr);
            const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
            k.rev_cur = (k.rev_cur + 1 > eea || k.rev_cur < esa) ? esa : k.rev_cur + 1;
        } else {
            k.fout_l[hi] = 0;
            k.fout_r[hi] = 0;
        }
        if (active) {
            int32_t yl = 0, yr = 0;
            for (int j = 0; j < 39; ++j) {
                if (kReverbFir[j] == 0) continue;
                yl += kReverbFir[j] * k.fout_l[(t_ - j) & 63];
                yr += kReverbFir[j] * k.fout_r[(t_ - j) & 63];
            }
            rev_l = clamp16(yl >> 14);
            rev_r = clamp16(yr >> 14);
        }
        B3_AUDIO_PHASE(5);
        int32_t out_l = clamp16(dry_l + ((rev_l * k.evol[0]) >> 15));
        int32_t out_r = clamp16(dry_r + ((rev_r * k.evol[1]) >> 15));
        out_l = clamp16((out_l * k.mvol[0].level) >> 15);
        out_r = clamp16((out_r * k.mvol[1].level) >> 15);
        if (k.mute) out_l = out_r = 0;
        k.out_l = out_l;
        k.out_r = out_r;
        {   // the host's path, the same sums without the dry and output clamps (the wet path is the hardware's)
            const int64_t hd_l = (m & 0x800 ? int64_t(mix[0]) : 0) + (m & 0x80 ? min_l : 0) + (m & 0x8 ? hsin_l : 0);
            const int64_t hd_r = (m & 0x400 ? int64_t(mix[1]) : 0) + (m & 0x40 ? min_r : 0) + (m & 0x4 ? hsin_r : 0);
            k.host_l = k.mute ? 0 : ((hd_l + ((rev_l * k.evol[0]) >> 15)) * k.mvol[0].level) >> 15;
            k.host_r = k.mute ? 0 : ((hd_r + ((rev_r * k.evol[1]) >> 15)) * k.mvol[1].level) >> 15;
        }
    }
    // The rings were accessed at `pos` this sample.
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        if (k.irq_enable && sd::ring_irq_pos(k.irqa) == static_cast<int>(pos)) {
            k.irq_enable = false;
            pending_ |= 1u << c;
        }
    }
    // Output frame (core 1). vita1: a compare instead of % (a software divide on the A9, every sample): head < cap,
    // size <= cap
    size_t i = out_head_ + out_size_;
    if (i >= out_cap_) i -= out_cap_;
    if (out_size_ == out_cap_) {   // full: drop the oldest
        if (++out_head_ == out_cap_) out_head_ = 0;
        ++dropped_;
    } else {
        ++out_size_;
    }
    // the host's output through the limiter (the hardware's clamped value with hard_clip_)
    if (hard_clip_) {
        out_[2 * i] = static_cast<int16_t>(core_[1].out_l);
        out_[2 * i + 1] = static_cast<int16_t>(core_[1].out_r);
    } else {
        limiter_.step(core_[1].host_l, core_[1].host_r, out_[2 * i], out_[2 * i + 1]);
    }
    ++t_;
}

// ---------------------------------------------------------------------------------------------------------------
// the audio-only mode (set_audio_fast; the split mixer's audio side in native mode). render_one's output, sample for
// sample, in blocks of up to kBlockA samples (between two writes: a block never spans one), voice by voice:
//   - a voice whose envelope is off adds nothing (OUTX 0) and its decode schedule / pitch counter only matter after
//   - the envelope steps run-length (the rule of Adsr::ticks: between steps a tick only counts);
//   - the FIRs polyphase: the 48 -> 24 kHz FIR at even samples has 21 non-zero taps (the even ones and the centre)
//   - no IRQ (touch), no output / MEMOUT ring writes (spu2_mixer_impl.h set_audio_fast).

#if defined(B3_MIXFAST_PROF)
// tools/native/mix_bench.cpp only (-DB3_MIXFAST_PROF): the audio-only blocks' time by part, active voice-samples
}  // namespace b3audio
#include <chrono>
namespace b3audio {
MixfastProf g_mixfast_prof;
namespace {
struct ProfSpan {
    double& acc;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit ProfSpan(double& a) : acc(a) {}
    ~ProfSpan() { acc += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count(); }
};
}  // namespace
#define B3_MIXFAST_SPAN(field) ProfSpan b3_prof_span_(g_mixfast_prof.field)
#else
#define B3_MIXFAST_SPAN(field) ((void)0)
#endif

namespace {

// The ticks from now that only count (++cnt, no step, the phase's exit test false); `counts` false when tick() does
// nothing at all until a register write (envelope off, rate 0x7F), which comes between blocks
uint32_t env_pure(const Spu2MixerImpl::Adsr& e, bool& counts) {
    using A = Spu2MixerImpl::Adsr;
    int rate;
    bool dec, expo, exits;
    switch (e.phase) {
    case A::Attack: rate = (e.adsr1 >> 8) & 0x7F; dec = false; expo = e.adsr1 & 0x8000; exits = e.level >= 0x7FFF; break;
    case A::Decay: rate = ((e.adsr1 >> 4) & 0xF) << 2; dec = true; expo = true; exits = e.level <= ((e.adsr1 & 0xF) + 1) * 0x800; break;
    case A::Sustain: rate = (e.adsr2 >> 6) & 0x7F; dec = e.adsr2 & 0x4000; expo = e.adsr2 & 0x8000; exits = false; break;
    case A::Release: rate = (e.adsr2 & 0x1F) << 2; dec = true; expo = e.adsr2 & 0x20; exits = e.level <= 0; break;
    default: counts = false; return ~0u;
    }
    counts = true;
    if (exits) return 0;
    if (rate >= 0x7F) {
        counts = false;
        return ~0u;
    }
    const int shift = rate >> 2;
    uint32_t cycles = 1u << (shift > 11 ? shift - 11 : 0);
    if (expo && !dec && e.level > 0x6000) cycles <<= 2;
    return e.cnt + 1 >= cycles ? 0u : cycles - e.cnt - 1;
}

}  // namespace

bool Spu2MixerImpl::decode_chunk_audio(Core& k, int vi, int16_t s4[4]) {
    Voice& v = k.v[vi];
    const uint32_t blk = v.block;
#if defined(B3_MIXFAST_PROF)
    ++g_mixfast_prof.decodes;
#endif
    decode_halfword(&ram_[blk], static_cast<int>((v.nax - blk) / 2 - 1), v.h1, v.h2, s4);   // the voice is on
    v.wr += 4;
    v.nax += 2;
    if (v.nax < blk + 16) return false;
    const uint8_t flags = ram_[blk + 1];
    uint32_t next = blk + 16;
    bool mute = false;
    if (flags & 1) {   // LOOP/END
        k.endx |= 1u << vi;
        next = v.lsax;
        mute = !(flags & 2);
    }
    v.block = floor16(next & kMask);   // enter_block without its IRQ access and diagnostics
    if ((ram_[v.block + 1] & 4) && !v.lsax_written) v.lsax = v.block;   // LOOP/START
    v.nax = v.block + 2;
    return mute;
}

void Spu2MixerImpl::decode_next_audio(Core& k, int vi) {
    Voice& v = k.v[vi];
    const uint32_t w = v.wr;
    int16_t s4[4];
    const bool mute = decode_chunk_audio(k, vi, s4);
    for (int i = 0; i < 4; ++i) v.q[(w + i) & 31] = s4[i];
    if (mute) v.env.mute();
}

// One voice's n samples: voice_sample's arithmetic. prev (PMON on this voice): the previous voice's OUTX before each
// sample; outx (PMON on this core): this voice's OUTX after each sample.
void Spu2MixerImpl::voice_block_audio(Core& k, int vi, uint32_t n, const int16_t* noise, const int32_t* prev, int32_t* outx,
                                      int32_t (*bus)[kBlockA]) {
    Voice& v = k.v[vi];
    uint32_t j = 0;
    int32_t last = 0;
#if defined(B3_MIXFAST_PROF)
    if (v.env.phase != Adsr::Off) g_mixfast_prof.voice_samples += n;
#endif
    if (v.env.phase != Adsr::Off) {
        const bool sw0 = v.vol[0].sweeping(), sw1 = v.vol[1].sweeping();
        const uint32_t bit = 1u << vi;
        int32_t* const b0 = (k.vmix[0] & bit) ? bus[0] : nullptr;
        int32_t* const b1 = (k.vmix[1] & bit) ? bus[1] : nullptr;
        int32_t* const b2 = (k.vmix[2] & bit) ? bus[2] : nullptr;
        int32_t* const b3 = (k.vmix[3] & bit) ? bus[3] : nullptr;
        const bool nz = (k.non >> vi) & 1;
        const uint32_t step0 = v.pitch > 0x3FFF ? 0x4000u : v.pitch;
        bool counts;
        uint32_t pure = env_pure(v.env, counts);
        uint32_t rd = v.rd, cnt = v.counter;
        while (j < n) {
            if (sw0) v.vol[0].tick();
            if (sw1) v.vol[1].tick();
            if (v.wr - rd <= kDecodeAhead) {
                decode_next_audio(k, vi);
                if (v.env.phase == Adsr::Off) {   // muted by a non-repeating end: OUTX 0 from this sample on
                    if (outx) outx[j] = 0;
                    ++j;
                    last = 0;
                    break;
                }
            }
            int32_t s;
            if (nz) {
                s = noise[j];
            } else {
                const uint32_t i = (cnt >> 4) & 0xFF;
                s = ((kGauss[0x0FF - i] * v.q[rd & 31]) >> 15) + ((kGauss[0x1FF - i] * v.q[(rd + 1) & 31]) >> 15) +
                    ((kGauss[0x100 + i] * v.q[(rd + 2) & 31]) >> 15) + ((kGauss[i] * v.q[(rd + 3) & 31]) >> 15);
            }
            if (pure) {
                --pure;
                if (counts) ++v.env.cnt;
            } else {
                v.env.tick();
                pure = env_pure(v.env, counts);
            }
            const int32_t ox = (s * v.env.level) >> 15;
            if (outx) outx[j] = ox;
            uint32_t step = step0;
            if (prev) {   // [spx "Pitch Counter"]
                const int32_t f = prev[j] + 0x8000;
                step = static_cast<uint32_t>((static_cast<int32_t>(static_cast<int16_t>(v.pitch)) * f) >> 15) & 0xFFFF;
                if (step > 0x3FFF) step = 0x4000;
            }
            cnt += step;
            rd += cnt >> 12;
            cnt &= 0xFFF;
            if (ox != 0) {
                const int32_t l = (ox * v.vol[0].level) >> 15, r = (ox * v.vol[1].level) >> 15;
                if (b0) b0[j] += l;
                if (b1) b1[j] += r;
                if (b2) b2[j] += l;
                if (b3) b3[j] += r;
            }
            last = ox;
            ++j;
            if (v.env.phase == Adsr::Off) break;   // released to 0: OUTX 0 from the next sample on
        }
        v.rd = rd;
        v.counter = cnt;
    }
    if (j < n) {   // off for the rest of the block
        last = 0;
        if (outx) std::fill(outx + j, outx + n, 0);
        for (int ch = 0; ch < 2; ++ch)
            if (v.vol[ch].sweeping())
                for (uint32_t m = j; m < n; ++m) v.vol[ch].tick();
    }
    v.outx = last;
}

// voice_block_audio for a voice that is on, plays ADPCM (not noise) and is not pitch-modulated, in passes: The same
// values, operations and order as voice_block_audio: the same buses, OUTX and voice state.
//   1. VOLL / VOLR: n ticks (a level array when sweeping);
//   2. the envelope over the block (run-length as there)
//   3. the decode schedule up to there: the pitch counter in closed form
//   4. the samples 4 at a time: per sample its 4 queued samples and its row of the Gaussian table
//   5. the ring rebuilt from the buffer (its last 32 samples), rd / counter where the loop left them.
}  // namespace b3audio
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
namespace b3audio {
namespace {
namespace nq {
using S16x4 = int16x4_t;
using S32x4 = int32x4_t;
inline S16x4 ld16x4(const int16_t* p) { return vld1_s16(p); }
inline S32x4 mull(S16x4 a, S16x4 b) { return vmull_s16(a, b); }
inline S32x4 sra15(S32x4 a) { return vshrq_n_s32(a, 15); }
inline S32x4 hsum4(S32x4 a, S32x4 b, S32x4 c, S32x4 d) {   // {sum a, sum b, sum c, sum d}
    const int32x2_t ab = vpadd_s32(vadd_s32(vget_low_s32(a), vget_high_s32(a)), vadd_s32(vget_low_s32(b), vget_high_s32(b)));
    const int32x2_t cd = vpadd_s32(vadd_s32(vget_low_s32(c), vget_high_s32(c)), vadd_s32(vget_low_s32(d), vget_high_s32(d)));
    return vcombine_s32(ab, cd);
}
inline S32x4 ld32(const int32_t* p) { return vld1q_s32(p); }
inline void st32(int32_t* p, S32x4 a) { vst1q_s32(p, a); }
inline S32x4 dup32(int32_t x) { return vdupq_n_s32(x); }
inline S32x4 mul32(S32x4 a, S32x4 b) { return vmulq_s32(a, b); }
inline S32x4 add32(S32x4 a, S32x4 b) { return vaddq_s32(a, b); }
}  // namespace nq
}  // namespace
}  // namespace b3audio
#else
namespace b3audio {
namespace {
namespace nq {
typedef int16_t S16x4 __attribute__((vector_size(8)));
typedef int32_t S32x4 __attribute__((vector_size(16)));
inline S16x4 ld16x4(const int16_t* p) { S16x4 r; std::memcpy(&r, p, sizeof r); return r; }
inline S32x4 mull(S16x4 a, S16x4 b) { return __builtin_convertvector(a, S32x4) * __builtin_convertvector(b, S32x4); }
inline S32x4 sra15(S32x4 a) { return a >> 15; }
inline S32x4 hsum4(S32x4 a, S32x4 b, S32x4 c, S32x4 d) {
    return S32x4{(a[0] + a[2]) + (a[1] + a[3]), (b[0] + b[2]) + (b[1] + b[3]), (c[0] + c[2]) + (c[1] + c[3]),
                 (d[0] + d[2]) + (d[1] + d[3])};
}
inline S32x4 ld32(const int32_t* p) { S32x4 r; std::memcpy(&r, p, sizeof r); return r; }
inline void st32(int32_t* p, S32x4 a) { std::memcpy(p, &a, sizeof a); }
inline S32x4 dup32(int32_t x) { return S32x4{x, x, x, x}; }
inline S32x4 mul32(S32x4 a, S32x4 b) { return a * b; }
inline S32x4 add32(S32x4 a, S32x4 b) { return a + b; }
}  // namespace nq
}  // namespace
}  // namespace b3audio
#endif
namespace b3audio {
namespace {
// the Gaussian table by fraction, in the taps' order (oldest .. newest): one 64-bit load a sample
struct Gauss4 {
    alignas(16) int16_t row[256][4];
    Gauss4() {
        for (int i = 0; i < 256; ++i) {
            row[i][0] = kGauss[0x0FF - i];
            row[i][1] = kGauss[0x1FF - i];
            row[i][2] = kGauss[0x100 + i];
            row[i][3] = kGauss[i];
        }
    }
};
const Gauss4 kGauss4;

// n (> 0) values from p, rounded up to 4 (the arrays have the room)
inline void fill32(int32_t* p, int32_t x, uint32_t n) {
    const nq::S32x4 v = nq::dup32(x);
    for (uint32_t m = 0; m < n; m += 4) nq::st32(p + m, v);
}

// a voice's OUTX (n4 samples, a multiple of 4) times VOLL or VOLR (>> 15) into one or two buses
template <bool kSweep>
inline void mix_bus(const int32_t* ox, const int32_t* vol, int32_t level, int32_t* ba, int32_t* bb, uint32_t n4) {
    const nq::S32x4 vc = nq::dup32(level);
    if (ba && bb) {
        for (uint32_t j = 0; j < n4; j += 4) {
            const nq::S32x4 l = nq::sra15(nq::mul32(nq::ld32(ox + j), kSweep ? nq::ld32(vol + j) : vc));
            nq::st32(ba + j, nq::add32(nq::ld32(ba + j), l));
            nq::st32(bb + j, nq::add32(nq::ld32(bb + j), l));
        }
    } else if (ba || bb) {
        int32_t* const b = ba ? ba : bb;
        for (uint32_t j = 0; j < n4; j += 4)
            nq::st32(b + j, nq::add32(nq::ld32(b + j), nq::sra15(nq::mul32(nq::ld32(ox + j), kSweep ? nq::ld32(vol + j) : vc))));
    }
}
}  // namespace

void Spu2MixerImpl::voice_block_neon(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]) {
    Voice& v = k.v[vi];
#if defined(B3_MIXFAST_PROF)
    g_mixfast_prof.voice_samples += n;
    ++g_mixfast_prof.neon_voices;
    g_mixfast_prof.sweep_samples += (v.vol[0].sweeping() + v.vol[1].sweeping()) * n;
#endif
    // 1. VOLL / VOLR
    const bool sw0 = v.vol[0].sweeping(), sw1 = v.vol[1].sweeping();
    if (sw0) for (uint32_t j = 0; j < n; ++j) { v.vol[0].tick(); nvol_[0][j] = v.vol[0].level; }
    if (sw1) for (uint32_t j = 0; j < n; ++j) { v.vol[1].tick(); nvol_[1][j] = v.vol[1].level; }
    // 2. the envelope
    uint32_t nend = n;
    {
        bool counts;
        uint32_t pure = env_pure(v.env, counts);
        for (uint32_t j = 0; j < nend;) {
            if (pure) {
                const uint32_t r = std::min(pure, nend - j);
                fill32(nlev_ + j, v.env.level, r);
                if (counts) v.env.cnt += r;
                pure -= r;
                j += r;
            } else {
                const Adsr::Phase p0 = v.env.phase;
                const int32_t l0 = v.env.level;
                v.env.tick();
#if defined(B3_MIXFAST_PROF)
                ++g_mixfast_prof.env_ticks;
#endif
                nlev_[j++] = v.env.level;
                if (v.env.phase == Adsr::Off) { nend = j; break; }
                if (v.env.phase == p0 && v.env.level == l0 && v.env.cnt == 0 && j < nend) {
                    // a step that changed nothing (a saturated level; or rate 0x7F): every later one does the same
                    // (Adsr::ticks): the level stays, ticks() keeps the counter
                    const uint32_t r = nend - j;
                    v.env.ticks(r);
                    fill32(nlev_ + j, l0, r);
                    break;
                }
                pure = env_pure(v.env, counts);
            }
        }
    }
    // 3. the decode schedule
    const uint32_t step = v.pitch > 0x3FFF ? 0x4000u : v.pitch;
    const uint32_t rd0 = v.rd, pos0 = v.counter;
    {
        const uint32_t h = rd0 & 31;
        std::memcpy(nlin_, v.q.data() + h, (32 - h) * sizeof(int16_t));
        std::memcpy(nlin_ + (32 - h), v.q.data(), h * sizeof(int16_t));
    }
    uint32_t pos = pos0;
    bool muted = false;
    for (uint32_t j = 0; j < nend;) {
        // the next decode: the first sample with wr - rd <= kDecodeAhead (wr - rd >= 0 throughout: at most 4 a sample
        // either way), i.e. pos >= thr
        const int32_t thr = static_cast<int32_t>(v.wr - rd0 - kDecodeAhead) * 4096;
        while (j + 4 <= nend && static_cast<int32_t>(pos + 3 * step) < thr) { pos += 4 * step; j += 4; }
        while (j < nend && static_cast<int32_t>(pos) < thr) { pos += step; ++j; }
        if (j == nend) break;
        if (decode_chunk_audio(k, vi, nlin_ + (v.wr - rd0))) {
            muted = true;   // OUTX 0 from this sample on
            nend = j;
            break;
        }
        pos += step;
        ++j;
    }
    // 4. OUTX, then the buses
    const uint32_t n4 = (nend + 3) & ~3u;
    for (uint32_t j = nend; j < n4; ++j) nlev_[j] = 0;
    int32_t* const ox = outx ? outx : nox_;
    {
        const int16_t* const lin = nlin_;
        const int16_t(*const g4)[4] = kGauss4.row;
        uint32_t p = pos0;
        for (uint32_t j = 0; j < n4; j += 4) {
            const nq::S32x4 m0 = nq::sra15(nq::mull(nq::ld16x4(lin + (p >> 12)), nq::ld16x4(g4[(p >> 4) & 0xFF])));
            p += step;
            const nq::S32x4 m1 = nq::sra15(nq::mull(nq::ld16x4(lin + (p >> 12)), nq::ld16x4(g4[(p >> 4) & 0xFF])));
            p += step;
            const nq::S32x4 m2 = nq::sra15(nq::mull(nq::ld16x4(lin + (p >> 12)), nq::ld16x4(g4[(p >> 4) & 0xFF])));
            p += step;
            const nq::S32x4 m3 = nq::sra15(nq::mull(nq::ld16x4(lin + (p >> 12)), nq::ld16x4(g4[(p >> 4) & 0xFF])));
            p += step;
            nq::st32(ox + j, nq::sra15(nq::mul32(nq::hsum4(m0, m1, m2, m3), nq::ld32(nlev_ + j))));
        }
    }
    {
        const uint32_t bit = 1u << vi;
        for (int ch = 0; ch < 2; ++ch) {   // VOLL into dry L / wet L, VOLR into dry R / wet R
            int32_t* const ba = (k.vmix[ch] & bit) ? bus[ch] : nullptr;
            int32_t* const bb = (k.vmix[ch + 2] & bit) ? bus[ch + 2] : nullptr;
            if (v.vol[ch].sweeping()) mix_bus<true>(ox, nvol_[ch], 0, ba, bb, n4);
            else mix_bus<false>(ox, nullptr, v.vol[ch].level, ba, bb, n4);
        }
    }
    if (outx) for (uint32_t j = n4; j < n; ++j) outx[j] = 0;
    v.outx = nend == n ? ox[n - 1] : 0;
    // 5. the ring (the buffer's last 32 samples), the counter
    {
        const uint32_t base = v.wr - rd0 > 32 ? v.wr - rd0 - 32 : 0, h = (rd0 + base) & 31;
        std::memcpy(v.q.data() + h, nlin_ + base, (32 - h) * sizeof(int16_t));
        std::memcpy(v.q.data(), nlin_ + base + (32 - h), h * sizeof(int16_t));
    }
    v.rd = rd0 + (pos >> 12);
    v.counter = pos & 0xFFF;
    if (muted) v.env.mute();
}

// B3NATIVE_SPU_FAST=1; spu2_mixer_impl.h: voice_block_neon's work with the same values in the same order. Passes 1, 2
// and 5 are voice_block_neon's (pass 2 also notes whether any envelope level is non-zero).
void Spu2MixerImpl::voice_block_fast(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]) {
    static const int32_t kF0[5] = {0, 60, 115, 98, 122}, kF1[5] = {0, 0, -52, -55, -60};   // (decode_halfword's)
    Voice& v = k.v[vi];
#if defined(B3_MIXFAST_PROF)
    g_mixfast_prof.voice_samples += n;
    ++g_mixfast_prof.neon_voices;
    g_mixfast_prof.sweep_samples += (v.vol[0].sweeping() + v.vol[1].sweeping()) * n;
#endif
    // 1. VOLL / VOLR
    const bool sw0 = v.vol[0].sweeping(), sw1 = v.vol[1].sweeping();
    if (sw0) for (uint32_t j = 0; j < n; ++j) { v.vol[0].tick(); nvol_[0][j] = v.vol[0].level; }
    if (sw1) for (uint32_t j = 0; j < n; ++j) { v.vol[1].tick(); nvol_[1][j] = v.vol[1].level; }
    // 2. the envelope
    uint32_t nend = n;
    bool any = false;   // a non-zero level in nlev_[0, nend)
    {
        bool counts;
        uint32_t pure = env_pure(v.env, counts);
        for (uint32_t j = 0; j < nend;) {
            if (pure) {
                const uint32_t r = std::min(pure, nend - j);
                fill32(nlev_ + j, v.env.level, r);
                any |= v.env.level != 0;
                if (counts) v.env.cnt += r;
                pure -= r;
                j += r;
            } else {
                const Adsr::Phase p0 = v.env.phase;
                const int32_t l0 = v.env.level;
                v.env.tick();
#if defined(B3_MIXFAST_PROF)
                ++g_mixfast_prof.env_ticks;
#endif
                nlev_[j++] = v.env.level;
                any |= v.env.level != 0;
                if (v.env.phase == Adsr::Off) { nend = j; break; }
                if (v.env.phase == p0 && v.env.level == l0 && v.env.cnt == 0 && j < nend) {
                    const uint32_t r = nend - j;
                    v.env.ticks(r);
                    fill32(nlev_ + j, l0, r);
                    any |= l0 != 0;
                    break;
                }
                pure = env_pure(v.env, counts);
            }
        }
    }
    // 3. the decode schedule, the halfwords decoded inline
    const uint32_t step = v.pitch > 0x3FFF ? 0x4000u : v.pitch;
    const uint32_t rd0 = v.rd, pos0 = v.counter;
    {
        const uint32_t h = rd0 & 31;
        std::memcpy(nlin_, v.q.data() + h, (32 - h) * sizeof(int16_t));
        std::memcpy(nlin_ + (32 - h), v.q.data(), h * sizeof(int16_t));
    }
    uint32_t pos = pos0;
    bool muted = false;
    {
        const uint8_t* const ram = ram_.data();
        uint32_t hblk = ~0u;   // the block whose header is parsed
        int32_t fa = 0, fb = 0;
        int fsh = 16;
        bool fz = true;
        int32_t h1 = v.h1, h2 = v.h2;
        for (uint32_t j = 0; j < nend;) {
            const int32_t thr = static_cast<int32_t>(v.wr - rd0 - kDecodeAhead) * 4096;
            while (j + 4 <= nend && static_cast<int32_t>(pos + 3 * step) < thr) { pos += 4 * step; j += 4; }
            while (j < nend && static_cast<int32_t>(pos) < thr) { pos += step; ++j; }
            if (j == nend) break;
            const uint32_t blk = v.block;
#if defined(B3_MIXFAST_PROF)
            ++g_mixfast_prof.decodes;
#endif
            if (blk != hblk) {   // decode_halfword's header rules
                hblk = blk;
                const uint8_t hd = ram[blk];
                int shift = hd & 0xF;
                if (shift > 12) shift = 9;
                int filter = (hd >> 4) & 0xF;
                if (filter > 4) filter = 0;
                fa = kF0[filter];
                fb = kF1[filter];
                fz = filter == 0;
                fsh = 16 + shift;
            }
            const int hw = static_cast<int>((v.nax - blk) / 2 - 1);
            const uint8_t* const b = ram + blk;
            const uint32_t d28 = static_cast<uint32_t>(b[2 + 2 * hw] | b[3 + 2 * hw] << 8) << 16;
            int16_t* const o = nlin_ + (v.wr - rd0);
            if (fz) {
                for (int i = 0; i < 4; ++i) o[i] = static_cast<int16_t>(static_cast<int32_t>((d28 << (12 - 4 * i)) & 0xF0000000u) >> fsh);
                h2 = o[2];
                h1 = o[3];
            } else {
                int32_t p1 = h1, p2 = h2;
                for (int i = 0; i < 4; ++i) {
                    const int32_t t = static_cast<int32_t>((d28 << (12 - 4 * i)) & 0xF0000000u) >> fsh;
                    const int32_t s = sat16(t + ((p1 * fa + p2 * fb + 32) >> 6));
                    o[i] = static_cast<int16_t>(s);
                    p2 = p1;
                    p1 = s;
                }
                h1 = p1;
                h2 = p2;
            }
            v.wr += 4;
            v.nax += 2;
            if (v.nax >= blk + 16) {   // decode_chunk_audio's block end
                const uint8_t flags = ram[blk + 1];
                uint32_t next = blk + 16;
                bool mute = false;
                if (flags & 1) {   // LOOP/END
                    k.endx |= 1u << vi;
                    next = v.lsax;
                    mute = !(flags & 2);
                }
                v.block = floor16(next & kMask);
                if ((ram[v.block + 1] & 4) && !v.lsax_written) v.lsax = v.block;   // LOOP/START
                v.nax = v.block + 2;
                if (mute) {
                    muted = true;   // OUTX 0 from this sample on
                    nend = j;
                    break;
                }
            }
            pos += step;
            ++j;
        }
        v.h1 = h1;
        v.h2 = h2;
    }
    // 4. OUTX, then the buses
    const uint32_t bit = 1u << vi;
    bool feed[2];
    for (int ch = 0; ch < 2; ++ch)
        feed[ch] = ((k.vmix[ch] | k.vmix[ch + 2]) & bit) != 0 && (v.vol[ch].sweeping() || v.vol[ch].level != 0);
    const int16_t(*const g4)[4] = kGauss4.row;
    if (!any || nend == 0) {   // OUTX 0 throughout; nothing added
        ++fast_zero_;
        if (outx) std::memset(outx, 0, n * sizeof(int32_t));
        v.outx = 0;
    } else if (!outx && !feed[0] && !feed[1]) {   // only the last OUTX
        ++fast_nofeed_;
        int32_t last = 0;
        if (nend == n) {
            const uint32_t p = pos0 + (n - 1) * step;   // (the pass's p after n - 1 steps, mod 2^32)
            const int16_t* const x = nlin_ + (p >> 12);
            const int16_t* const g = g4[(p >> 4) & 0xFF];
            const int32_t s = ((x[0] * g[0]) >> 15) + ((x[1] * g[1]) >> 15) + ((x[2] * g[2]) >> 15) + ((x[3] * g[3]) >> 15);
            last = (s * nlev_[n - 1]) >> 15;
        }
        v.outx = last;
    } else {
        const uint32_t n4 = (nend + 3) & ~3u;
        for (uint32_t j = nend; j < n4; ++j) nlev_[j] = 0;
        int32_t* const ox = outx ? outx : nox_;
        const int16_t* const lin = nlin_;
        uint32_t p = pos0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        for (uint32_t j = 0; j < n4; j += 4) {
            const uint32_t p0 = p, p1 = p0 + step, p2 = p1 + step, p3 = p2 + step;
            p = p3 + step;
            const int16x8_t x01 = vcombine_s16(vld1_s16(lin + (p0 >> 12)), vld1_s16(lin + (p1 >> 12)));
            const int16x8_t g01 = vcombine_s16(vld1_s16(g4[(p0 >> 4) & 0xFF]), vld1_s16(g4[(p1 >> 4) & 0xFF]));
            const int16x8_t x23 = vcombine_s16(vld1_s16(lin + (p2 >> 12)), vld1_s16(lin + (p3 >> 12)));
            const int16x8_t g23 = vcombine_s16(vld1_s16(g4[(p2 >> 4) & 0xFF]), vld1_s16(g4[(p3 >> 4) & 0xFF]));
            const int32x4_t a = vpaddlq_s16(vqdmulhq_s16(x01, g01));   // {s0 taps 0+1, 2+3, s1 taps 0+1, 2+3}
            const int32x4_t c = vpaddlq_s16(vqdmulhq_s16(x23, g23));
            const int32x4_t s = vcombine_s32(vpadd_s32(vget_low_s32(a), vget_high_s32(a)), vpadd_s32(vget_low_s32(c), vget_high_s32(c)));
            vst1q_s32(ox + j, vshrq_n_s32(vmulq_s32(s, vld1q_s32(nlev_ + j)), 15));
        }
#else
        for (uint32_t j = 0; j < n4; ++j, p += step) {
            const int16_t* const x = lin + (p >> 12);
            const int16_t* const g = g4[(p >> 4) & 0xFF];
            const int32_t s = ((x[0] * g[0]) >> 15) + ((x[1] * g[1]) >> 15) + ((x[2] * g[2]) >> 15) + ((x[3] * g[3]) >> 15);
            ox[j] = (s * nlev_[j]) >> 15;
        }
#endif
        for (int ch = 0; ch < 2; ++ch) {   // VOLL into dry L / wet L, VOLR into dry R / wet R
            if (!feed[ch]) continue;
            int32_t* const ba = (k.vmix[ch] & bit) ? bus[ch] : nullptr;
            int32_t* const bb = (k.vmix[ch + 2] & bit) ? bus[ch + 2] : nullptr;
            if (v.vol[ch].sweeping()) mix_bus<true>(ox, nvol_[ch], 0, ba, bb, n4);
            else mix_bus<false>(ox, nullptr, v.vol[ch].level, ba, bb, n4);
        }
        if (outx) for (uint32_t j = n4; j < n; ++j) outx[j] = 0;
        v.outx = nend == n ? ox[n - 1] : 0;
    }
    // 5. the ring (the buffer's last 32 samples), the counter
    {
        const uint32_t base = v.wr - rd0 > 32 ? v.wr - rd0 - 32 : 0, h = (rd0 + base) & 31;
        std::memcpy(v.q.data() + h, nlin_ + base, (32 - h) * sizeof(int16_t));
        std::memcpy(v.q.data(), nlin_ + base + (32 - h), h * sizeof(int16_t));
    }
    v.rd = rd0 + (pos >> 12);
    v.counter = pos & 0xFFF;
    if (muted) v.env.mute();
}

// B3_SPU_FAST_CHECK=1: voice_block_neon (the reference) on the voice as it is, its results kept, the voice put back,
// then voice_block_fast; every bus lane, OUTX and the voice's state compared.
void Spu2MixerImpl::voice_block_check(Core& k, int vi, uint32_t n, int32_t* outx, int32_t (*bus)[kBlockA]) {
    const uint32_t n4 = (n + 3) & ~3u;   // (the lanes the passes touch; cleared by render_block_audio)
    chk_v0_ = k.v[vi];
    const uint32_t e0 = k.endx;
    for (int r = 0; r < 4; ++r) std::memcpy(chk_bus_[r], bus[r], n4 * sizeof(int32_t));
    const uint64_t t0 = part_clock_ ? part_clock_() : 0;
    voice_block_neon(k, vi, n, outx ? chk_ox_ : nullptr, chk_bus_);
    const uint64_t t1 = part_clock_ ? part_clock_() : 0;
    chk_vr_ = k.v[vi];
    const uint32_t er = k.endx;
    k.v[vi] = chk_v0_;
    k.endx = e0;
    voice_block_fast(k, vi, n, outx, bus);
    const uint64_t t2 = part_clock_ ? part_clock_() : 0;
    fchk_.ref_ns += t1 - t0;
    fchk_.fast_ns += t2 - t1;
    ++fchk_.voice_blocks;
    fchk_.voice_samples += n;
    const Voice& a = chk_vr_;
    const Voice& f = k.v[vi];
    const char* what = nullptr;
    long long ra = 0, fa = 0;
    int at = -1;
    const auto diff = [&](const char* w, long long x, long long y, int j) {
        if (!what && x != y) { what = w; ra = x; fa = y; at = j; }
    };
    diff("pitch", a.pitch, f.pitch, -1);
    diff("env.adsr1", a.env.adsr1, f.env.adsr1, -1);
    diff("env.adsr2", a.env.adsr2, f.env.adsr2, -1);
    diff("env.phase", a.env.phase, f.env.phase, -1);
    diff("env.level", a.env.level, f.env.level, -1);
    diff("env.cnt", a.env.cnt, f.env.cnt, -1);
    for (int ch = 0; ch < 2; ++ch) {
        diff("vol.reg", a.vol[ch].reg, f.vol[ch].reg, ch);
        diff("vol.level", a.vol[ch].level, f.vol[ch].level, ch);
        diff("vol.cnt", a.vol[ch].cnt, f.vol[ch].cnt, ch);
    }
    diff("ssa", a.ssa, f.ssa, -1);
    diff("lsax", a.lsax, f.lsax, -1);
    diff("lsax_written", a.lsax_written, f.lsax_written, -1);
    diff("kon_t", static_cast<long long>(a.kon_t), static_cast<long long>(f.kon_t), -1);
    diff("keyed", a.keyed, f.keyed, -1);
    diff("block", a.block, f.block, -1);
    diff("nax", a.nax, f.nax, -1);
    diff("h1", a.h1, f.h1, -1);
    diff("h2", a.h2, f.h2, -1);
    for (int i = 0; i < 32; ++i) diff("q", a.q[i], f.q[i], i);
    diff("rd", a.rd, f.rd, -1);
    diff("wr", a.wr, f.wr, -1);
    diff("counter", a.counter, f.counter, -1);
    diff("outx (last)", a.outx, f.outx, -1);
    diff("endx", er, k.endx, -1);
    if (outx)
        for (uint32_t j = 0; j < n && !what; ++j) diff("OUTX", chk_ox_[j], outx[j], static_cast<int>(j));
    static const char* const kBus[4] = {"bus dry L", "bus dry R", "bus wet L", "bus wet R"};
    for (int r = 0; r < 4 && !what; ++r)
        for (uint32_t j = 0; j < n4 && !what; ++j) diff(kBus[r], chk_bus_[r][j], bus[r][j], static_cast<int>(j));
    if (!what) return;
    ++fchk_.voice_differ;
    fchk_.block_bad = true;
    if (fchk_.details < 8) {
        ++fchk_.details;
        std::printf("[b3native] SPU_FAST check: differ #%u at sample %llu (block of %u, core %d voice %d, pitch 0x%x, env phase %d, "
                    "filter byte 0x%02x): %s [%d] ref %lld fast %lld\n",
                    fchk_.details, (unsigned long long)t_, n, &k == &core_[1] ? 1 : 0, vi, chk_v0_.pitch, int(chk_v0_.env.phase),
                    ram_[chk_v0_.block & kMask], what, at, ra, fa);
        std::fflush(stdout);
    }
    k.v[vi] = chk_vr_;   // the reference's results stand
    k.endx = er;
    for (int r = 0; r < 4; ++r) std::memcpy(bus[r], chk_bus_[r], n4 * sizeof(int32_t));
    if (outx) std::memcpy(outx, chk_ox_, n4 * sizeof(int32_t));
}

void Spu2MixerImpl::check_report() {
    const FastCheck& c = fchk_;
    const double vs = c.voice_samples ? double(c.voice_samples) : 1.0;
    std::printf("[b3native] SPU_FAST check: %llu blocks, %llu differ (%llu voice-blocks / %llu voice-samples compared, %llu differ; "
                "%llu ring words, %llu differ; fast voice-blocks with nothing resampled: %llu envelope 0, %llu no bus fed; a "
                "voice-sample ref %.1f ns, fast %.1f ns wall%s)\n",
                (unsigned long long)c.blocks, (unsigned long long)c.differ, (unsigned long long)c.voice_blocks,
                (unsigned long long)c.voice_samples, (unsigned long long)c.voice_differ, (unsigned long long)c.words,
                (unsigned long long)c.word_differ, (unsigned long long)fast_zero_, (unsigned long long)fast_nofeed_,
                double(c.ref_ns) / vs, double(c.fast_ns) / vs, part_clock_ ? "" : " (no clock: B3NATIVE_AUDIO_TIMES 3 sets it)");
    std::fflush(stdout);
}

// write_rings 4 words at a time (the rings' words are 16-bit little-endian: a host store of the low 16 bits is wr16's
// two bytes).
namespace {
inline void ring_run(uint8_t* dst, const int32_t* src, uint32_t r, bool sat) {
    uint32_t m = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; m + 4 <= r; m += 4) {
        const int32x4_t x = vld1q_s32(src + m);
        const int16x4_t y = sat ? vqmovn_s32(x) : vmovn_s32(x);   // clamp16 / the low 16 bits
        std::memcpy(dst + 2 * m, &y, sizeof y);
    }
#endif
    for (; m < r; ++m) {
        const uint16_t y = static_cast<uint16_t>(sat ? clamp16(src[m]) : src[m]);
        std::memcpy(dst + 2 * m, &y, sizeof y);
    }
}
}  // namespace

void Spu2MixerImpl::write_rings_fast(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3,
                                     const int32_t (*c0)[kBlockA]) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const uint32_t vo = c ? 0xC00 : 0x400, mo = c ? 0x1800 : 0x1000;
    uint8_t* const ram = ram_.data();
    for (uint32_t j = 0; j < n;) {
        const uint32_t pos = static_cast<uint32_t>((t_ + j) & 511), r = std::min<uint32_t>(n - j, 512 - pos);
        ring_run(ram + 2 * (vo + pos), o1 + j, r, false);
        ring_run(ram + 2 * (vo + 0x200 + pos), o3 + j, r, false);
        for (int b = 0; b < 4; ++b) ring_run(ram + 2 * (mo + 0x200 * b + pos), bus[b] + j, r, true);
        if (c == 1) {
            ring_run(ram + 2 * (0x800 + pos), c0[0] + j, r, false);
            ring_run(ram + 2 * (0xA00 + pos), c0[1] + j, r, false);
        }
        j += r;
    }
#else
    write_rings(c, n, bus, o1, o3, c0);
#endif
}

// write_rings_fast, then every word against write_rings' value (a difference: counted, reported and the reference's
// value written)
void Spu2MixerImpl::write_rings_check(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3,
                                      const int32_t (*c0)[kBlockA]) {
    write_rings_fast(c, n, bus, o1, o3, c0);
    const uint32_t vo = c ? 0xC00 : 0x400, mo = c ? 0x1800 : 0x1000;
    const auto chk = [&](uint32_t w, int32_t want, uint32_t j) {
        ++fchk_.words;
        const uint16_t got = rd16(w), exp = static_cast<uint16_t>(want);
        if (got == exp) return;
        ++fchk_.word_differ;
        fchk_.block_bad = true;
        if (fchk_.details < 8) {
            ++fchk_.details;
            std::printf("[b3native] SPU_FAST check: differ #%u at sample %llu: ring word 0x%x (core %d, j %u) ref 0x%04x fast 0x%04x\n",
                        fchk_.details, (unsigned long long)(t_ + j), w, c, j, exp, got);
            std::fflush(stdout);
        }
        wr16(w, want);
    };
    for (uint32_t j = 0; j < n; ++j) {
        const uint32_t pos = static_cast<uint32_t>((t_ + j) & 511);
        chk(vo + pos, o1[j], j);
        chk(vo + 0x200 + pos, o3[j], j);
        chk(mo + pos, clamp16(bus[0][j]), j);
        chk(mo + 0x200 + pos, clamp16(bus[1][j]), j);
        chk(mo + 0x400 + pos, clamp16(bus[2][j]), j);
        chk(mo + 0x600 + pos, clamp16(bus[3][j]), j);
        if (c == 1) {
            chk(0x800 + pos, c0[0][j], j);
            chk(0xA00 + pos, c0[1][j], j);
        }
    }
}

// the per-core mixing after the voices, in passes over the block (render_block_audio's loop, the same arithmetic and
// order of the dependent steps): The FIR rings keep their meaning (slot = time & 63)
//   1. the buses saturated, MEMIN (BVOL), core 0's output (AVOL), MMIX into dry / wet, 4 samples at a time
//   2. at the even (24 kHz) samples, in order: the 48 -> 24 kHz FIR
//   3. the 24 -> 48 kHz FIR (even samples: the 20 even taps; odd: the centre tap);
//   4. EVOL, MVOL, the mute, 4 samples at a time; core 0 into core 1's input, core 1 into the output ring.
namespace {
namespace nq {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
inline S32x4 clamp16v(S32x4 a) { return vminq_s32(vmaxq_s32(a, vdupq_n_s32(-32768)), vdupq_n_s32(32767)); }
inline void st16n(int16_t* p, S32x4 a) { vst1_s16(p, vmovn_s32(a)); }   // values already in s16 range
// {sum_e f[e] * x0[2e], sum_e f[e] * x1[2e]}, e < 20 (x0 / x1 read up to [39])
inline void dot20e2(const int16_t* x0, const int16_t* x1, const int16_t* f, int32_t& s0, int32_t& s1) {
    const int16x8_t f0 = vld1q_s16(f), f1 = vld1q_s16(f + 8);
    const int16x4_t f2 = vld1_s16(f + 16);
    const auto one = [&](const int16_t* x) {
        const int16x8x2_t a = vld2q_s16(x), b = vld2q_s16(x + 16);
        const int16x4x2_t c = vld2_s16(x + 32);
        int32x4_t acc = vmull_s16(vget_low_s16(a.val[0]), vget_low_s16(f0));
        acc = vmlal_s16(acc, vget_high_s16(a.val[0]), vget_high_s16(f0));
        acc = vmlal_s16(acc, vget_low_s16(b.val[0]), vget_low_s16(f1));
        acc = vmlal_s16(acc, vget_high_s16(b.val[0]), vget_high_s16(f1));
        acc = vmlal_s16(acc, c.val[0], f2);
        return vadd_s32(vget_low_s32(acc), vget_high_s32(acc));
    };
    const int32x2_t r = vpadd_s32(one(x0), one(x1));
    s0 = vget_lane_s32(r, 0);
    s1 = vget_lane_s32(r, 1);
}
#else
inline S32x4 clamp16v(S32x4 a) {
    const S32x4 lo = dup32(-32768), hi = dup32(32767);
    a = a < lo ? lo : a;
    return a > hi ? hi : a;
}
inline void st16n(int16_t* p, S32x4 a) { for (int i = 0; i < 4; ++i) p[i] = static_cast<int16_t>(a[i]); }
inline void dot20e2(const int16_t* x0, const int16_t* x1, const int16_t* f, int32_t& s0, int32_t& s1) {
    int32_t a = 0, b = 0;
    for (int e = 0; e < 20; ++e) {
        a += f[e] * x0[2 * e];
        b += f[e] * x1[2 * e];
    }
    s0 = a;
    s1 = b;
}
#endif
}  // namespace nq

// the reverb FIR's even taps (0, 2, .., 38)
struct FirEven {
    alignas(16) int16_t t[20];
    FirEven() { for (int e = 0; e < 20; ++e) t[e] = kReverbFir[2 * e]; }
};
const FirEven kFirEven;

// dst[i] = ring[(h + i) & 63], i < 64
inline void ring_to_lin(int16_t* dst, const int16_t* ring, uint32_t h) {
    std::memcpy(dst, ring + h, (64 - h) * sizeof(int16_t));
    std::memcpy(dst + (64 - h), ring, h * sizeof(int16_t));
}
// ring[(h + i) & 63] = src[i], i < 64
inline void lin_to_ring(int16_t* ring, const int16_t* src, uint32_t h) {
    std::memcpy(ring + h, src, (64 - h) * sizeof(int16_t));
    std::memcpy(ring, src + (64 - h), h * sizeof(int16_t));
}
}  // namespace

void Spu2MixerImpl::reverb_fast(Core& k, const RevPlan& p, int32_t in_l, int32_t in_r, int32_t& out_l, int32_t& out_r) {
    uint8_t* const base = ram_.data() + 2 * p.esa;
    const uint32_t c = k.rev_cur - p.esa;
    const auto at = [&](int i) -> uint8_t* {
        uint32_t x = c + p.o[i];
        if (x >= p.sz) x -= p.sz;
        return base + 2 * x;
    };
    const auto rd = [&](int i) -> int32_t {
        int16_t v;
        std::memcpy(&v, at(i), sizeof v);
        return v;
    };
    const auto wr = [&](int i, int32_t v) {
        const int16_t s = static_cast<int16_t>(clamp16(v));
        std::memcpy(at(i), &s, sizeof s);
    };
    const auto vol = [&](int i) -> int32_t { return static_cast<int16_t>(k.rv[i]); };
    const auto mul = [](int32_t a, int32_t b) -> int32_t { return (a * b) >> 15; };
    const bool en = k.fx_enable;
    const int32_t lin = mul(vol(vLIN), in_l), rin = mul(vol(vRIN), in_r);
    if (en) {
        const int32_t wall = vol(vWALL), iir = vol(vIIR);
        const int32_t ins[4] = {lin, rin, lin, rin};
        for (int q = 0; q < 4; ++q) {   // LSAME, RSAME, LDIFF, RDIFF
            const int32_t prev = rd(3 * q);
            wr(3 * q + 2, mul(ins[q] + mul(rd(3 * q + 1), wall) - prev, iir) + prev);
        }
    }
    int32_t l = mul(vol(vCOMB1), rd(12)) + mul(vol(vCOMB2), rd(13)) + mul(vol(vCOMB3), rd(14)) + mul(vol(vCOMB4), rd(15));
    int32_t r = mul(vol(vCOMB1), rd(16)) + mul(vol(vCOMB2), rd(17)) + mul(vol(vCOMB3), rd(18)) + mul(vol(vCOMB4), rd(19));
    const auto apf = [&](int32_t x, int q, int v) -> int32_t {
        const int32_t t = rd(20 + 2 * q);
        x = clamp16(x - mul(vol(v), t));
        if (en) wr(21 + 2 * q, x);
        return clamp16(mul(x, vol(v)) + t);
    };
    l = apf(l, 0, vAPF1);
    r = apf(r, 1, vAPF1);
    l = apf(l, 2, vAPF2);
    r = apf(r, 3, vAPF2);
    out_l = clamp16(l);
    out_r = clamp16(r);
}

void Spu2MixerImpl::post_block_fast(int c, uint32_t n, int32_t (*bus)[kBlockA], int32_t (*mv)[kBlockA], int32_t (*c0)[kBlockA]) {
    Core& k = core_[c];
    const uint32_t n4 = (n + 3) & ~3u;
    const uint32_t mi = c ? 0x2400 : 0x2000;
    const uint16_t m = k.mmix;
    const bool active = k.fx_enable || k.evol[0] != 0 || k.evol[1] != 0;
    const bool memin = k.bvol[0] != 0 || k.bvol[1] != 0;
    const uint32_t h0 = static_cast<uint32_t>(t_ & 63);
#if defined(B3_MIXFAST_PROF)
    g_mixfast_prof.core_samples += n;
    if (active) g_mixfast_prof.active_samples += n;
#endif
    ring_to_lin(pin_[0], k.fin_l.data(), h0);
    ring_to_lin(pin_[1], k.fin_r.data(), h0);
    ring_to_lin(pout_[0], k.fout_l.data(), h0);
    ring_to_lin(pout_[1], k.fout_r.data(), h0);
    // 1. dry / wet
    if (memin) {
        for (uint32_t j = 0; j < n; ++j) {
            const uint32_t pos = static_cast<uint32_t>((t_ + j) & 511);
            pmin_[0][j] = (static_cast<int16_t>(rd16(mi + pos)) * k.bvol[0]) >> 15;
            pmin_[1][j] = (static_cast<int16_t>(rd16(mi + 0x200 + pos)) * k.bvol[1]) >> 15;
        }
        for (uint32_t j = n; j < n4; ++j) pmin_[0][j] = pmin_[1][j] = 0;
    }
    {
        const nq::S32x4 zero = nq::dup32(0), av0 = nq::dup32(k.avol[0]), av1 = nq::dup32(k.avol[1]);
        for (uint32_t j = 0; j < n4; j += 4) {
            const nq::S32x4 vdl = nq::clamp16v(nq::ld32(bus[0] + j)), vdr = nq::clamp16v(nq::ld32(bus[1] + j));
            const nq::S32x4 vwl = nq::clamp16v(nq::ld32(bus[2] + j)), vwr = nq::clamp16v(nq::ld32(bus[3] + j));
            const nq::S32x4 min_l = memin ? nq::ld32(pmin_[0] + j) : zero, min_r = memin ? nq::ld32(pmin_[1] + j) : zero;
            nq::S32x4 sin_l = zero, sin_r = zero;
            if (c == 1) {
                sin_l = nq::sra15(nq::mul32(nq::ld32(c0[0] + j), av0));
                sin_r = nq::sra15(nq::mul32(nq::ld32(c0[1] + j), av1));
            }
            const auto pick = [&](uint16_t bit, nq::S32x4 x) { return (m & bit) ? x : zero; };
            nq::st32(pdry_[0] + j, nq::clamp16v(nq::add32(nq::add32(pick(0x800, vdl), pick(0x80, min_l)), pick(0x8, sin_l))));
            nq::st32(pdry_[1] + j, nq::clamp16v(nq::add32(nq::add32(pick(0x400, vdr), pick(0x40, min_r)), pick(0x4, sin_r))));
            nq::st16n(pin_[0] + kHist + j, nq::clamp16v(nq::add32(nq::add32(pick(0x200, vwl), pick(0x20, min_l)), pick(0x2, sin_l))));
            nq::st16n(pin_[1] + kHist + j, nq::clamp16v(nq::add32(nq::add32(pick(0x100, vwr), pick(0x10, min_r)), pick(0x1, sin_r))));
        }
    }
    // 2. the reverb at the even samples
    const RevPlan* plan = nullptr;
    if (active) {
        RevPlan& p = rplan_[c];
        const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
        if (eea >= esa) {
            if (!p.valid || p.esa != esa || p.eea != eea || p.rv != k.rv) {
                p.valid = true;
                p.esa = esa;
                p.eea = eea;
                p.rv = k.rv;
                p.sz = eea - esa + 1;
                const int64_t sz = p.sz;
                const auto ofs = [&](int i) -> int64_t { return static_cast<int64_t>(k.rv[i]) * 4; };
                const auto norm = [&](int64_t off) { return static_cast<uint32_t>(((off % sz) + sz) % sz); };
                static constexpr int kSd[4][2] = {{mLSAME, dLSAME}, {mRSAME, dRSAME}, {mLDIFF, dRDIFF}, {mRDIFF, dLDIFF}};
                for (int q = 0; q < 4; ++q) {
                    p.o[3 * q] = norm(ofs(kSd[q][0]) - 1);
                    p.o[3 * q + 1] = norm(ofs(kSd[q][1]));
                    p.o[3 * q + 2] = norm(ofs(kSd[q][0]));
                }
                static constexpr int kComb[8] = {mLCOMB1, mLCOMB2, mLCOMB3, mLCOMB4, mRCOMB1, mRCOMB2, mRCOMB3, mRCOMB4};
                for (int q = 0; q < 8; ++q) p.o[12 + q] = norm(ofs(kComb[q]));
                static constexpr int kApf[4][2] = {{mLAPF1, dAPF1}, {mRAPF1, dAPF1}, {mLAPF2, dAPF2}, {mRAPF2, dAPF2}};
                for (int q = 0; q < 4; ++q) {
                    p.o[20 + 2 * q] = norm(ofs(kApf[q][0]) - ofs(kApf[q][1]));
                    p.o[21 + 2 * q] = norm(ofs(kApf[q][0]));
                }
            }
            plan = &p;
        }
    }
    const int32_t f19 = kReverbFir[19];
    for (uint32_t j = 0; j < n; ++j) {
        const uint32_t i = kHist + j;
        if (((t_ + j) & 1) == 0) {
            int32_t ol = 0, orr = 0;
            if (active) {
                int32_t il, ir;
                nq::dot20e2(pin_[0] + i - 38, pin_[1] + i - 38, kFirEven.t, il, ir);
                il += f19 * pin_[0][i - 19];
                ir += f19 * pin_[1][i - 19];
                B3_MIXFAST_SPAN(reverb_ns);
#if defined(B3_MIXFAST_PROF)
                ++g_mixfast_prof.reverb_calls;
#endif
                if (plan && k.rev_cur - plan->esa < plan->sz)
                    reverb_fast(k, *plan, clamp16(il >> 15), clamp16(ir >> 15), ol, orr);
                else
                    reverb_core<false>(k, clamp16(il >> 15), clamp16(ir >> 15), ol, orr);
            }
            pout_[0][i] = static_cast<int16_t>(ol);
            pout_[1][i] = static_cast<int16_t>(orr);
            const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
            k.rev_cur = (k.rev_cur + 1 > eea || k.rev_cur < esa) ? esa : k.rev_cur + 1;
        } else {
            pout_[0][i] = 0;
            pout_[1][i] = 0;
        }
    }
    // 3. the return FIR
    if (active) {
        for (uint32_t j = 0; j < n; ++j) {
            const uint32_t i = kHist + j;
            if (((t_ + j) & 1) == 0) {
                int32_t yl, yr;
                nq::dot20e2(pout_[0] + i - 38, pout_[1] + i - 38, kFirEven.t, yl, yr);
                prev_[0][j] = clamp16(yl >> 14);
                prev_[1][j] = clamp16(yr >> 14);
            } else {
                prev_[0][j] = clamp16((f19 * pout_[0][i - 19]) >> 14);
                prev_[1][j] = clamp16((f19 * pout_[1][i - 19]) >> 14);
            }
        }
        for (uint32_t j = n; j < n4; ++j) prev_[0][j] = prev_[1][j] = 0;
    }
    // 4. EVOL, MVOL, the output
    {
        const nq::S32x4 zero = nq::dup32(0), ev0 = nq::dup32(k.evol[0]), ev1 = nq::dup32(k.evol[1]);
        int32_t* const dl = c == 0 ? c0[0] : pdry_[0];
        int32_t* const dr = c == 0 ? c0[1] : pdry_[1];
        for (uint32_t j = 0; j < n4; j += 4) {
            nq::S32x4 ol = nq::ld32(pdry_[0] + j), orr = nq::ld32(pdry_[1] + j);
            if (active) {
                ol = nq::clamp16v(nq::add32(ol, nq::sra15(nq::mul32(nq::ld32(prev_[0] + j), ev0))));
                orr = nq::clamp16v(nq::add32(orr, nq::sra15(nq::mul32(nq::ld32(prev_[1] + j), ev1))));
            }   // else dry + 0: already saturated
            ol = nq::clamp16v(nq::sra15(nq::mul32(ol, nq::ld32(mv[0] + j))));
            orr = nq::clamp16v(nq::sra15(nq::mul32(orr, nq::ld32(mv[1] + j))));
            if (k.mute) ol = orr = zero;
            nq::st32(dl + j, ol);
            nq::st32(dr + j, orr);
        }
        if (c == 1 && out_size_ + n <= out_cap_) {   // room: no drops, at most one wrap
            size_t i = out_head_ + out_size_;
            if (i >= out_cap_) i -= out_cap_;
            out_size_ += n;
            for (uint32_t j = 0; j < n; ++j) {
                out_[2 * i] = static_cast<int16_t>(dl[j]);
                out_[2 * i + 1] = static_cast<int16_t>(dr[j]);
                if (++i == out_cap_) i = 0;
            }
        } else if (c == 1)
            for (uint32_t j = 0; j < n; ++j) {
                size_t i = out_head_ + out_size_;
                if (i >= out_cap_) i -= out_cap_;
                if (out_size_ == out_cap_) {
                    if (++out_head_ == out_cap_) out_head_ = 0;
                    ++dropped_;
                } else {
                    ++out_size_;
                }
                out_[2 * i] = static_cast<int16_t>(dl[j]);
                out_[2 * i + 1] = static_cast<int16_t>(dr[j]);
            }
        k.out_l = dl[n - 1];
        k.out_r = dr[n - 1];
    }
    // the FIR rings: slot (time & 63) of the last 64 times
    const uint32_t h1 = (h0 + n) & 63;
    lin_to_ring(k.fin_l.data(), pin_[0] + n, h1);
    lin_to_ring(k.fin_r.data(), pin_[1] + n, h1);
    lin_to_ring(k.fout_l.data(), pout_[0] + n, h1);
    lin_to_ring(k.fout_r.data(), pout_[1] + n, h1);
}

void Spu2MixerImpl::render_block_audio(uint32_t n) {
    // the 39-tap FIR's non-zero taps: the even ones (0, 2, .., 38) and the centre (19)
    static constexpr int kEven = 20;
    ++ablk_hist_[std::min(8, 31 - __builtin_clz(n | 1u))];   // the block's length
    ablk_samples_ += n;
    if (part_clock_) ++part_.blocks;
    // the work arrays are members (no zeroing a block); every lane read was written first, as on the PC, where the
    // locals were never zeroed. The buses are cleared over the block's lanes (and the vector tail) only.
    int32_t (&c0)[2][kBlockA] = ab_c0_;   // core 0's output, core 1's input (AVOL)
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        int16_t (&noise)[kBlockA] = ab_noise_;
        for (uint32_t j = 0; j < n; ++j) {
            noise_tick(k);
            noise[j] = static_cast<int16_t>(k.noise_level);
        }
        int32_t (&mv)[2][kBlockA] = ab_mv_;
        for (int ch = 0; ch < 2; ++ch)
            for (uint32_t j = 0; j < n; ++j) {
                if (k.mvol[ch].sweeping()) k.mvol[ch].tick();
                mv[ch][j] = k.mvol[ch].level;
            }
        int32_t (&bus)[4][kBlockA] = ab_bus_;
        {
            const uint32_t lanes = std::min<uint32_t>(kBlockA, ((n + 3) & ~3u) + 4);   // (the vector passes' lanes past n too)
            for (int r = 0; r < 4; ++r) std::memset(bus[r], 0, lanes * sizeof(int32_t));
        }
        const bool pm = (k.pmon & 0xFFFFFEu) != 0;
        int32_t (&hist)[2][kBlockA + 4] = ab_hist_;   // PMON: a voice's OUTX before the block, then after each sample
        int32_t (&o13)[2][kBlockA] = ab_o13_;         // voices 1 and 3's OUTX
        uint64_t part_t = part_clock_ ? part_clock_() : 0;   // the voices' start
        {
        B3_MIXFAST_SPAN(voices_ns);
        for (int vi = 0; vi < 24; ++vi) {
            const int32_t* prev = nullptr;
            int32_t* outs = nullptr;
            if (pm) {
                int32_t* cur = hist[vi & 1];
                cur[0] = k.v[vi].outx;
                outs = cur + 1;
                if (vi > 0 && (k.pmon >> vi & 1)) prev = hist[(vi - 1) & 1];
            }
            const bool keep = ring_writes_ && (vi == 1 || vi == 3);
            if (keep && !outs) outs = o13[vi >> 1];
            const Voice& v = k.v[vi];
            if (part_clock_ && v.env.phase != Adsr::Off) part_.voice_samples += n;
            if (voice_neon_ && !prev && v.env.phase != Adsr::Off && !((k.non >> vi) & 1) && v.wr - v.rd <= 32) {
                if (!spu_fast_) voice_block_neon(k, vi, n, outs, bus);
                else if (spu_check_) voice_block_check(k, vi, n, outs, bus);
                else voice_block_fast(k, vi, n, outs, bus);
            } else {
                voice_block_audio(k, vi, n, noise, prev, outs, bus);
            }
            if (keep && outs != o13[vi >> 1]) std::memcpy(o13[vi >> 1], outs, n * sizeof(int32_t));
        }
        if (ring_writes_) {
            if (!spu_fast_) write_rings(c, n, bus, o13[0], o13[1], c0);
            else if (spu_check_) write_rings_check(c, n, bus, o13[0], o13[1], c0);
            else write_rings_fast(c, n, bus, o13[0], o13[1], c0);
        }
        }
        if (part_clock_) {   // the voices' end, the mixing's start
            const uint64_t t1 = part_clock_();
            part_.voices_ns += t1 - part_t;
            part_t = t1;
        }
        struct PostLap {   // the per-core mixing's end (this core's iteration, by either path)
            Spu2MixerImpl& m;
            uint64_t t0;
            ~PostLap() {
                if (m.part_clock_) m.part_.post_ns += m.part_clock_() - t0;
            }
        } post_lap{*this, part_t};
        B3_MIXFAST_SPAN(post_ns);
        if (voice_neon_) {   // mixneon
            for (int ch = 0; ch < 2; ++ch)
                for (uint32_t j = n; j < ((n + 3) & ~3u); ++j) mv[ch][j] = k.mvol[ch].level;   // vector lanes past n
            post_block_fast(c, n, bus, mv, c0);
            continue;
        }
        const uint32_t mi = c ? 0x2400 : 0x2000;
        const uint16_t m = k.mmix;
        const bool active = k.fx_enable || k.evol[0] != 0 || k.evol[1] != 0;
        const bool memin = k.bvol[0] != 0 || k.bvol[1] != 0;
        int32_t out_l = k.out_l, out_r = k.out_r;
        for (uint32_t j = 0; j < n; ++j) {
            const uint64_t tj = t_ + j;
            const uint32_t pos = static_cast<uint32_t>(tj & 511), hi = static_cast<uint32_t>(tj & 63);
            const int32_t vdl = clamp16(bus[0][j]), vdr = clamp16(bus[1][j]), vwl = clamp16(bus[2][j]), vwr = clamp16(bus[3][j]);
            int32_t min_l = 0, min_r = 0;
            if (memin) {
                min_l = (static_cast<int16_t>(rd16(mi + pos)) * k.bvol[0]) >> 15;
                min_r = (static_cast<int16_t>(rd16(mi + 0x200 + pos)) * k.bvol[1]) >> 15;
            }
            int32_t sin_l = 0, sin_r = 0;
            if (c == 1) {
                sin_l = (c0[0][j] * k.avol[0]) >> 15;
                sin_r = (c0[1][j] * k.avol[1]) >> 15;
            }
            const int32_t dry_l = clamp16((m & 0x800 ? vdl : 0) + (m & 0x80 ? min_l : 0) + (m & 0x8 ? sin_l : 0));
            const int32_t dry_r = clamp16((m & 0x400 ? vdr : 0) + (m & 0x40 ? min_r : 0) + (m & 0x4 ? sin_r : 0));
            const int32_t wet_l = clamp16((m & 0x200 ? vwl : 0) + (m & 0x20 ? min_l : 0) + (m & 0x2 ? sin_l : 0));
            const int32_t wet_r = clamp16((m & 0x100 ? vwr : 0) + (m & 0x10 ? min_r : 0) + (m & 0x1 ? sin_r : 0));
            k.fin_l[hi] = static_cast<int16_t>(wet_l);
            k.fin_r[hi] = static_cast<int16_t>(wet_r);
            int32_t rev_l = 0, rev_r = 0;
            if ((tj & 1) == 0) {
                int32_t ol = 0, orr = 0;
                if (active) {
                    int32_t il = kReverbFir[19] * k.fin_l[(tj - 19) & 63], ir = kReverbFir[19] * k.fin_r[(tj - 19) & 63];
                    for (int e = 0; e < kEven; ++e) {
                        il += kReverbFir[2 * e] * k.fin_l[(tj - 2 * e) & 63];
                        ir += kReverbFir[2 * e] * k.fin_r[(tj - 2 * e) & 63];
                    }
                    B3_MIXFAST_SPAN(reverb_ns);
                    reverb_core<false>(k, clamp16(il >> 15), clamp16(ir >> 15), ol, orr);
                }
                k.fout_l[hi] = static_cast<int16_t>(ol);
                k.fout_r[hi] = static_cast<int16_t>(orr);
                const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
                k.rev_cur = (k.rev_cur + 1 > eea || k.rev_cur < esa) ? esa : k.rev_cur + 1;
                if (active) {
                    int32_t yl = 0, yr = 0;
                    for (int e = 0; e < kEven; ++e) {
                        yl += kReverbFir[2 * e] * k.fout_l[(tj - 2 * e) & 63];
                        yr += kReverbFir[2 * e] * k.fout_r[(tj - 2 * e) & 63];
                    }
                    rev_l = clamp16(yl >> 14);
                    rev_r = clamp16(yr >> 14);
                }
            } else {
                k.fout_l[hi] = 0;
                k.fout_r[hi] = 0;
                if (active) {
                    rev_l = clamp16((kReverbFir[19] * k.fout_l[(tj - 19) & 63]) >> 14);
                    rev_r = clamp16((kReverbFir[19] * k.fout_r[(tj - 19) & 63]) >> 14);
                }
            }
            out_l = clamp16(dry_l + ((rev_l * k.evol[0]) >> 15));
            out_r = clamp16(dry_r + ((rev_r * k.evol[1]) >> 15));
            out_l = clamp16((out_l * mv[0][j]) >> 15);
            out_r = clamp16((out_r * mv[1][j]) >> 15);
            if (k.mute) out_l = out_r = 0;
            if (c == 0) {
                c0[0][j] = out_l;
                c0[1][j] = out_r;
            } else {
                size_t i = out_head_ + out_size_;
                if (i >= out_cap_) i -= out_cap_;
                if (out_size_ == out_cap_) {
                    if (++out_head_ == out_cap_) out_head_ = 0;
                    ++dropped_;
                } else {
                    ++out_size_;
                }
                out_[2 * i] = static_cast<int16_t>(out_l);
                out_[2 * i + 1] = static_cast<int16_t>(out_r);
            }
        }
        k.out_l = out_l;
        k.out_r = out_r;
    }
    t_ += n;
    if (spu_fast_) {   // the switch's line once; the check's every 480000 samples (600 VBlanks)
        if (!spu_said_) {
            spu_said_ = true;
            std::printf("[b3native] SPU_FAST 1 (B3NATIVE_SPU_FAST; check %d): the voices through voice_block_fast, the rings "
                        "4 words at a time%s\n", spu_check_ ? 1 : 0, voice_neon_ ? "" : " (B3NATIVE_AUDIO_NEON 0: the voices stay scalar)");
            std::fflush(stdout);
        }
        if (spu_check_) {
            ++fchk_.blocks;
            if (fchk_.block_bad) ++fchk_.differ;
            fchk_.block_bad = false;
            fchk_.samples += n;
            if (fchk_.samples >= 480000) {
                fchk_.samples -= 480000;
                check_report();
            }
            if (chk_limit_ && fchk_.blocks >= chk_limit_) {   // B3_SPU_FAST_CHECK_BLOCKS: the N blocks checked, fast only on
                check_report();
                std::printf("[b3native] SPU_FAST check done: %llu blocks (B3_SPU_FAST_CHECK_BLOCKS); voice_block_fast alone "
                            "from here\n", (unsigned long long)fchk_.blocks);
                std::fflush(stdout);
                spu_check_ = false;
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// vita1, state-only mode (spu2_mixer_split.h): render_one with the sample arithmetic left out.

bool Spu2MixerImpl::full_only_area(uint32_t a, uint32_t n) const {
    const uint32_t lo = a & kMask, hi = lo + n;
    if (lo < 0x4000u && hi > 0x800u) return true;   // the voice / MEMOUT / core 0 output rings (words 0x400..0x1FFF)
    for (int c = 0; c < 2; ++c) {
        const Core& k = core_[c];
        if (!k.fx_enable) continue;
        const uint32_t esa = k.esa & kMask, eea = (k.eea & kMask) + 1;
        if (eea > esa && lo < eea && hi > esa) return true;
    }
    return false;
}

void Spu2MixerImpl::note_sram_read(uint32_t spu, uint32_t n) {
    if (!state_only_ || !n || !full_only_area(spu, n)) return;
    const uint32_t lo = spu & kMask;
    if (fetch_ && lo + n <= kRamBytes && fetch_(fetch_ctx_, t_, lo, n, 0, false, ram_.data() + lo)) ++fetched_;   // the audio side's bytes
    else ++unsafe_, ++unsafe_k_[1];
}

// a block's flags byte in state-only mode. Outside the full-only areas the state mixer's own; inside, the audio side's
// (the fetch source) as render_one would read it at this point
uint8_t Spu2MixerImpl::state_flags(uint32_t blk, int core, bool in_sample) {
    blk &= kMask;
    if (!full_only_area(blk, 16)) return ram_[blk + 1];
    uint8_t w[2];
    if (fetch_ && !in_block_ && fetch_(fetch_ctx_, t_, blk, 2, core, in_sample, w)) {
        ++fetched_;
        return w[1];
    }
    ++unsafe_, ++unsafe_k_[0];
    return ram_[blk + 1];
}

// whether a voice can read a block's flags in a full-only area within kBlock samples: its current block or one after it
bool Spu2MixerImpl::voices_near_full_only() const {
    for (int c = 0; c < 2; ++c)
        for (const Voice& v : core_[c].v) {
            const uint32_t step = v.pitch > 0x3FFF ? 0x4000u : v.pitch;
            const int64_t room = int64_t(kDecodeAhead) + ((v.counter + uint64_t(kBlock) * step) >> 12) - int64_t(uint32_t(v.wr - v.rd));
            if (room < 0) continue;   // no decode in the block
            const int64_t d = std::min<int64_t>(kBlock, room / 4 + 1);
            const uint32_t blk = v.block & kMask & ~15u, end = (v.block & ~15u) + 16;
            const int64_t d1 = v.nax < end ? (int64_t(end) - v.nax + 1) / 2 : 1;
            if (d < d1) continue;   // no block end reached: no flags read
            const uint32_t reads = 1 + static_cast<uint32_t>((d - d1) / 7), reach = 16 * (reads + 1);
            if (full_only_area(blk, reach)) return true;
            const uint32_t ls = v.lsax & kMask & ~15u;
            if (!full_only_area(ls, reach)) continue;
            for (uint32_t b = 0; b < reach; b += 16)
                if (ram_[((blk + b) & kMask) + 1] & 1) return true;
        }
    return false;
}

// reverb work areas at even samples after each core's voices. So a voice of core 1 inside sample s sees core 0's ring
// words of s
bool Spu2MixerImpl::bytes_seen(uint64_t s, uint32_t lo, uint32_t n, int core, bool in_sample, uint8_t* dst) {
    static constexpr uint32_t kRing[14] = {0x400, 0x600, 0x1000, 0x1200, 0x1400, 0x1600,   // core 0's (written first)
                                           0xC00, 0xE00, 0x1800, 0x1A00, 0x1C00, 0x1E00, 0x800, 0xA00};
    if (audio_fast_ && !ring_writes_) return false;
    if (lo + n > kRamBytes) return false;
    if (t_ > s + 1 || (t_ == s + 1 && saved_s_ != s)) return false;
    if (t_ < s) advance(s);
    const uint32_t p = static_cast<uint32_t>(s & 511), w0 = lo >> 1, w1 = (lo + n + 1) >> 1;
    const auto in = [&](uint32_t w) { return w >= w0 && w < w1; };
    const bool c1 = in_sample && core == 1;
    bool want_new = false;
    for (int i = 0; i < 6 && c1; ++i) want_new |= in(kRing[i] + p);
    if (want_new && t_ == s) {
        for (int i = 0; i < 14; ++i) saved_[i] = rd16(kRing[i] + p);
        saved_s_ = s;
        advance(s + 1);
    }
    for (int c = 0; c < 2; ++c) {   // sample s's reverb writes: not kept (s + 1), or seen by core 1 (s): refused
        const Core& k = core_[c];
        if (!k.fx_enable || (s & 1)) continue;
        const uint32_t esa = k.esa & kMask, eea = (k.eea & kMask) + 1;
        if (eea > esa && lo < eea && lo + n > esa && (t_ == s + 1 || (c == 0 && c1))) return false;
    }
    std::memcpy(dst, ram_.data() + lo, n);
    if (t_ == s + 1)
        for (int i = 0; i < 14; ++i) {
            const uint32_t w = kRing[i] + p;
            if (!in(w)) continue;
            const uint16_t v = (c1 && i < 6) ? rd16(w) : saved_[i];
            const int64_t b = int64_t(w) * 2 - int64_t(lo);
            if (b >= 0 && b < int64_t(n)) dst[b] = static_cast<uint8_t>(v);
            if (b + 1 >= 0 && b + 1 < int64_t(n)) dst[b + 1] = static_cast<uint8_t>(v >> 8);
        }
    return true;
}

// the audio-only blocks' ring writes, render_one's values (OUTX of voices 1 / 3, the clamped voice buses, core 0's
// output into core 1's input rings)
void Spu2MixerImpl::write_rings(int c, uint32_t n, const int32_t (*bus)[kBlockA], const int32_t* o1, const int32_t* o3,
                                const int32_t (*c0)[kBlockA]) {
    const uint32_t vo = c ? 0xC00 : 0x400, mo = c ? 0x1800 : 0x1000;
    for (uint32_t j = 0; j < n; ++j) {
        const uint32_t pos = static_cast<uint32_t>((t_ + j) & 511);
        wr16(vo + pos, o1[j]);
        wr16(vo + 0x200 + pos, o3[j]);
        wr16(mo + pos, clamp16(bus[0][j]));
        wr16(mo + 0x200 + pos, clamp16(bus[1][j]));
        wr16(mo + 0x400 + pos, clamp16(bus[2][j]));
        wr16(mo + 0x600 + pos, clamp16(bus[3][j]));
        if (c == 1) {
            wr16(0x800 + pos, c0[0][j]);
            wr16(0xA00 + pos, c0[1][j]);
        }
    }
}

void Spu2MixerImpl::decode_next_state(Core& k, int vi) {
    Voice& v = k.v[vi];
    const uint32_t blk = v.block;
    touch(v.nax);
    v.wr += 4;
    v.nax += 2;
    if (v.nax < blk + 16) return;
    const uint8_t flags = state_flags(blk, &k == &core_[1] ? 1 : 0, in_sample_);
    uint32_t next = blk + 16;
    if (flags & 1) {   // LOOP/END
        k.endx |= 1u << vi;
        next = v.lsax;
        if (!(flags & 2)) v.env.mute();
    }
    enter_block(v, next & kMask);
}

void Spu2MixerImpl::voice_state(Core& k, int vi) {
    Voice& v = k.v[vi];
    if (v.vol[0].sweeping()) v.vol[0].tick();
    if (v.vol[1].sweeping()) v.vol[1].tick();
    if (v.wr - v.rd <= kDecodeAhead) decode_next_state(k, vi);
    if (v.env.phase != Adsr::Off) v.env.tick();
    // PMON: the step follows the previous voice's OUTX, which only the full mixer has; equal to the pitch while that
    // voice is silent (OUTX 0: f = 0x8000)
    if (vi > 0 && (k.pmon >> vi & 1) && k.v[vi - 1].env.phase != Adsr::Off) ++unsafe_, ++unsafe_k_[2];
    uint32_t step = v.pitch;
    if (step > 0x3FFF) step = 0x4000;
    v.counter += step;
    v.rd += v.counter >> 12;
    v.counter &= 0xFFF;
}

// reverb_step's work-area accesses with the effect enabled (disabled, none touch): the same addresses, values unused
void Spu2MixerImpl::reverb_touch(Core& k) {
    const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
    if (eea < esa || !k.fx_enable) return;
    if (!core_[0].irq_enable && !core_[1].irq_enable) return;   // touch() would change nothing
    // every address touched below is 2 (esa + x), x in [0, eea - esa] (< 2 MB: & kMask changes nothing), and touch()
    // compares for equality: no armed core's IRQ address even and in [2 esa, 2 eea], no touch can arm anything
    {
        bool reach = false;
        for (int c = 0; c < 2; ++c) {
            const bool armed = hit_mode_ ? hit_armed_[c] : core_[c].irq_enable;
            const uint32_t a = core_[c].irqa;
            if (armed && (a & 1u) == 0 && (a >> 1) >= esa && (a >> 1) <= eea) reach = true;
        }
        if (!reach) return;
    }
    const int32_t sz = static_cast<int32_t>(eea - esa + 1);
    const auto at = [&](int64_t off) {
        int32_t x = static_cast<int32_t>(k.rev_cur) - static_cast<int32_t>(esa) + static_cast<int32_t>(off);
        if (x >= sz) {
            x -= sz;
            if (x >= sz) x %= sz;
        } else if (x < 0) {
            x += sz;
            if (x < 0) {
                x %= sz;
                if (x < 0) x += sz;
            }
        }
        touch(((esa + static_cast<uint32_t>(x)) * 2) & kMask);
    };
    const auto ofs = [&](int i) -> int64_t { return static_cast<int64_t>(k.rv[i]) * 4; };
    static constexpr int kSameDiff[4][2] = {{mLSAME, dLSAME}, {mRSAME, dRSAME}, {mLDIFF, dRDIFF}, {mRDIFF, dLDIFF}};
    for (const auto& md : kSameDiff) {
        at(ofs(md[0]) - 1);
        at(ofs(md[1]));
        at(ofs(md[0]));
    }
    static constexpr int kComb[8] = {mLCOMB1, mLCOMB2, mLCOMB3, mLCOMB4, mRCOMB1, mRCOMB2, mRCOMB3, mRCOMB4};
    for (int m : kComb) at(ofs(m));
    static constexpr int kApf[4][2] = {{mLAPF1, dAPF1}, {mRAPF1, dAPF1}, {mLAPF2, dAPF2}, {mRAPF2, dAPF2}};
    for (const auto& md : kApf) {
        at(ofs(md[0]) - ofs(md[1]));
        at(ofs(md[0]));
    }
}

void Spu2MixerImpl::render_one_state() {
    const uint32_t pos = static_cast<uint32_t>(t_ & 511);
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        if (k.mvol[0].sweeping()) k.mvol[0].tick();
        if (k.mvol[1].sweeping()) k.mvol[1].tick();
        B3_AUDIO_PHASE(7);
        in_sample_ = true;
        for (int vi = 0; vi < 24; ++vi) voice_state(k, vi);
        in_sample_ = false;
        B3_AUDIO_PHASE(8);
        if ((t_ & 1) == 0) {
            reverb_touch(k);   // reverb_step runs when active (effect enabled or EVOL); it touches only when enabled
            const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
            k.rev_cur = (k.rev_cur + 1 > eea || k.rev_cur < esa) ? esa : k.rev_cur + 1;
        }
        B3_AUDIO_PHASE(5);
    }
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        if (k.irq_enable && sd::ring_irq_pos(k.irqa) == static_cast<int>(pos)) {
            k.irq_enable = false;
            pending_ |= 1u << c;
        }
    }
    ++t_;
}

// The sample-by-sample voice loop (the reference for voice_block_state).
void Spu2MixerImpl::voice_block_state_ref(Core& k, int vi, uint32_t n) {
    Voice& v = k.v[vi];
    for (uint32_t j = 0; j < n; ++j) {
        cur_j_ = j;
        if (v.vol[0].sweeping()) v.vol[0].tick();
        if (v.vol[1].sweeping()) v.vol[1].tick();
        if (v.wr - v.rd <= kDecodeAhead) decode_next_state(k, vi);
        if (v.env.phase != Adsr::Off) v.env.tick();
        uint32_t step = v.pitch;
        if (step > 0x3FFF) step = 0x4000;
        v.counter += step;
        v.rd += v.counter >> 12;
        v.counter &= 0xFFF;
    }
}

// Whether a halfword fetch of [nax, end) can reach an armed core's IRQ address (touch() would act on it).
bool Spu2MixerImpl::voice_touch_hot(uint32_t nax, uint32_t end) const {
    for (int c = 0; c < 2; ++c) {
        const bool armed = hit_mode_ ? hit_armed_[c] : core_[c].irq_enable;
        if (armed && core_[c].irqa >= nax && core_[c].irqa < end) return true;
    }
    return false;
}

// voice_block_state_ref's n samples, the same state after them and the same accesses at the same sample indices.
//   - VOLL / VOLR: each sweep reads only its own state: its n ticks alone (none unless sweeping);
//   - the decode schedule and the pitch counter (wr, rd, counter, nax, block) read nothing of the envelope
//     its earlier ticks did, so with a mute in the block the envelope is the mute's, else Adsr::ticks(n);
//   - a halfword fetch touches nax: a no-op unless an armed core's IRQA lies in [nax, block + 16)
//   - pitch 0: once wr - rd > kDecodeAhead nothing moves any more.
void Spu2MixerImpl::voice_block_state(Core& k, int vi, uint32_t n) {
    Voice& v = k.v[vi];
    for (int ch = 0; ch < 2; ++ch)
        if (v.vol[ch].sweeping())
            for (uint32_t j = 0; j < n; ++j) v.vol[ch].tick();
    const uint32_t step = v.pitch > 0x3FFF ? 0x4000u : v.pitch;
    uint32_t wr = v.wr, rd = v.rd, cnt = v.counter, nax = v.nax, end = v.block + 16;
    bool hot = voice_touch_hot(nax, end), muted = false;
    for (uint32_t j = 0; j < n; ++j) {
        if (wr - rd <= kDecodeAhead) {
            if (hot) { cur_j_ = j; touch(nax); }
            wr += 4;
            nax += 2;
            if (nax >= end) {   // decode_next_state's block end
                cur_j_ = j;
                const uint8_t flags = state_flags(end - 16, &k == &core_[1] ? 1 : 0, true);
                uint32_t next = end;
                if (flags & 1) {   // LOOP/END
                    k.endx |= 1u << vi;
                    next = v.lsax;
                    if (!(flags & 2)) { v.env.mute(); muted = true; }
                }
                enter_block(v, next & kMask);
                nax = v.nax;
                end = v.block + 16;
                hot = voice_touch_hot(nax, end);
            }
        } else if (step == 0) {
            break;
        }
        cnt += step;
        rd += cnt >> 12;
        cnt &= 0xFFF;
    }
    v.wr = wr;
    v.rd = rd;
    v.counter = cnt;
    v.nax = nax;
    if (!muted) v.env.ticks(n);
}

// render_one_state for n samples, voice by voice. Exact: with no PMON (block_ok) the voices of a sample are independent
// of each other, and their accesses only arm IRQs (touch), never change a voice
bool Spu2MixerImpl::render_block_state(uint32_t n, bool stop_at_irq) {
    hit_armed_[0] = core_[0].irq_enable;
    hit_armed_[1] = core_[1].irq_enable;
    const bool armed = hit_armed_[0] || hit_armed_[1];
    // the undo snapshot (~9 KB) only for a block that can be refused (run()'s blocks end at the first armed ring
    // position, so only a voice or reverb access near an armed IRQA can refuse one of them)
    const bool snap = stop_at_irq && armed && (vita4_off_ || block_ring_hit_before_end(n) || block_access_may_hit(n));
    std::optional<std::array<Core, 2>> saved;   // copy-constructed when needed (was built, ~9 KB, every block)
    if (snap) {
        saved.emplace(core_);
        ++block_snaps_;
    }
    const uint64_t unsafe0 = unsafe_;
    uint64_t unsafe_k0[4];
    std::memcpy(unsafe_k0, unsafe_k_, sizeof unsafe_k0);
    hit_[0] = hit_[1] = n;
    hit_mode_ = armed;
    for (int c = 0; c < 2; ++c) {
        Core& k = core_[c];
        for (int ch = 0; ch < 2; ++ch)
            if (k.mvol[ch].sweeping())
                for (uint32_t j = 0; j < n; ++j) k.mvol[ch].tick();
        B3_AUDIO_PHASE(7);
        in_block_ = in_sample_ = true;
        if (voice_ref_ || stale_log_)
            for (int vi = 0; vi < 24; ++vi) voice_block_state_ref(k, vi, n);
        else
            for (int vi = 0; vi < 24; ++vi) voice_block_state(k, vi, n);
        in_block_ = in_sample_ = false;
        B3_AUDIO_PHASE(8);
        for (uint32_t j = 0; j < n; ++j)
            if (((t_ + j) & 1) == 0) {
                cur_j_ = j;
                if (armed) reverb_touch(k);
                const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
                k.rev_cur = (k.rev_cur + 1 > eea || k.rev_cur < esa) ? esa : k.rev_cur + 1;
            }
        B3_AUDIO_PHASE(5);
    }
    hit_mode_ = false;
    for (int c = 0; c < 2; ++c) {   // the rings: accessed at position (t + j) & 511 in sample j
        if (!hit_armed_[c]) continue;
        const int rp = sd::ring_irq_pos(core_[c].irqa);
        if (rp < 0) continue;
        const uint32_t j = (static_cast<uint32_t>(rp) - static_cast<uint32_t>(t_ & 511)) & 511u;
        if (j < hit_[c]) hit_[c] = j;
    }
    const uint32_t first = std::min(hit_[0], hit_[1]);
    if (stop_at_irq && first + 1 < n) {
        if (!snap) {   // the precheck said nothing could hit before the end: a bug, and the block cannot be undone
            std::fprintf(stderr, "spu2: a state block hit an IRQ at sample %u of %u with no undo snapshot "
                         "(block_access_may_hit)\n", first, n);
            std::abort();
        }
        ++block_undos_;
        core_ = *saved;
        unsafe_ = unsafe0;
        std::memcpy(unsafe_k_, unsafe_k0, sizeof unsafe_k0);
        block_hit_ = first;
        return false;
    }
    for (int c = 0; c < 2; ++c)
        if (hit_[c] < n) {
            core_[c].irq_enable = false;
            pending_ |= 1u << c;
        }
    t_ += n;
    return true;
}

bool Spu2MixerImpl::block_ring_hit_before_end(uint32_t n) const {
    for (int c = 0; c < 2; ++c) {
        if (!core_[c].irq_enable) continue;
        const int rp = sd::ring_irq_pos(core_[c].irqa);
        if (rp >= 0 && ((static_cast<uint32_t>(rp) - static_cast<uint32_t>(t_ & 511)) & 511u) + 1 < n) return true;
    }
    return false;
}

// Over-approximates the addresses a block of n samples can touch() outside the rings; with no armed IRQA among them no
// access in the block can arm anything, so the block cannot be refused before its end:
//   - a voice fetches at most one halfword a sample (voice_block_state / _ref: one decode step a sample) at nax
//   - the reverb (reverb_touch, the effect enabled): 2 (esa + x), x in [0, eea - esa], an even address.
bool Spu2MixerImpl::block_access_may_hit(uint32_t n) const {
    const uint32_t reach = 16u * (3u + n / 7u);
    for (int c = 0; c < 2; ++c) {
        if (!core_[c].irq_enable) continue;
        const uint32_t a = core_[c].irqa;
        for (const Core& k : core_) {
            const uint32_t esa = (k.esa >> 1) & 0xFFFFF, eea = (k.eea >> 1) & 0xFFFFF;
            if (k.fx_enable && eea >= esa && (a & 1u) == 0 && (a >> 1) >= esa && (a >> 1) <= eea) return true;
            for (const Voice& v : k.v)
                if (((a - v.block) & kMask) < reach || ((a - (v.lsax & ~15u)) & kMask) < reach ||
                    ((a - v.nax) & kMask) < 2u * n + 16u)
                    return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// libsd-level writes and reads

void Spu2MixerImpl::set_param(uint64_t t, uint16_t entry, uint16_t value) {
    advance(t);
    regs_[entry] = value;
    const uint16_t p = entry & 0xFF00;
    if (p <= sd::VP_VOLXR && !(entry & 0x80)) {
        Voice& v = voice(entry);
        switch (p) {
        case sd::VP_VOLL: v.vol[0].write(value); break;
        case sd::VP_VOLR: v.vol[1].write(value); break;
        case sd::VP_PITCH: v.pitch = value; break;
        case sd::VP_ADSR1: v.env.adsr1 = value; break;
        case sd::VP_ADSR2: v.env.adsr2 = value; break;
        default: break;   // ENVX / VOLX: read-only here
        }
        return;
    }
    Core& k = core_[entry & 1];
    switch (entry & 0xFFFE) {
    case sd::P_MMIX: k.mmix = value; break;
    case sd::P_MVOLL: k.mvol[0].write(value); break;
    case sd::P_MVOLR: k.mvol[1].write(value); break;
    case sd::P_EVOLL: k.evol[0] = static_cast<int16_t>(value); break;
    case sd::P_EVOLR: k.evol[1] = static_cast<int16_t>(value); break;
    case sd::P_AVOLL: k.avol[0] = static_cast<int16_t>(value); break;
    case sd::P_AVOLR: k.avol[1] = static_cast<int16_t>(value); break;
    case sd::P_BVOLL: k.bvol[0] = static_cast<int16_t>(value); break;
    case sd::P_BVOLR: k.bvol[1] = static_cast<int16_t>(value); break;
    default: break;
    }
}

void Spu2MixerImpl::set_addr(uint64_t t, uint16_t entry, uint32_t addr) {
    advance(t);
    const uint16_t pv = entry & 0xFFC0;
    if (pv == sd::VA_SSA || pv == sd::VA_LSAX || pv == sd::VA_NAX) {
        Voice& v = voice(entry);
        if (pv == sd::VA_SSA) {
            v.ssa = floor16(addr);
        } else if (pv == sd::VA_LSAX) {
            if (v.keyed && t_ < v.kon_t + 4) return;   // within 4 Ts of the key-on: disregarded [SPU2 2.1.1]
            v.lsax = floor16(addr);
            v.lsax_written = true;
        } else {
            enter_block(v, addr);   // [L] the decoder continues at the written block
        }
        return;
    }
    regs_[entry] = addr;
    Core& k = core_[entry & 1];
    switch (entry & 0xFF00) {
    case sd::A_ESA:
        k.esa = floor16(addr);
        k.rev_cur = (k.esa >> 1) & 0xFFFFF;   // writing ESA sets the buffer address [spx]
        break;
    case sd::A_EEA: k.eea = (addr & 0x1E0000) | 0x1FFFF; break;   // libsd writes the upper bits only [libsd 0x37D4]
    case sd::A_TSA: k.tsa = floor16(addr); break;
    case sd::A_IRQA: k.irqa = floor16(addr); break;
    default: break;
    }
}

void Spu2MixerImpl::set_switch(uint64_t t, uint16_t entry, uint32_t value) {
    advance(t);
    value &= 0xFFFFFF;
    regs_[entry] = value;
    const int c = entry & 1;
    Core& k = core_[c];
    switch (entry & 0xFF00) {
    case sd::S_PMON: k.pmon = value; break;
    case sd::S_NON: k.non = value; break;
    case sd::S_KON: k.kon = value; key_on(c, value); break;
    case sd::S_KOFF: k.koff = value; key_off(c, value); break;
    case sd::S_VMIXL: k.vmix[0] = value; break;
    case sd::S_VMIXR: k.vmix[1] = value; break;
    case sd::S_VMIXEL: k.vmix[2] = value; break;
    case sd::S_VMIXER: k.vmix[3] = value; break;
    default: break;   // ENDX is the hardware's
    }
}

void Spu2MixerImpl::set_core_attr(uint64_t t, uint16_t entry, uint16_t value) {
    advance(t);
    regs_[static_cast<uint16_t>(0x8000 | entry)] = value;
    Core& k = core_[entry & 1];
    switch (entry & 0x3E) {
    case sd::C_EFFECT_ENABLE: k.fx_enable = value != 0; break;
    case sd::C_IRQ_ENABLE: k.irq_enable = value != 0; break;
    case sd::C_MUTE_ENABLE: k.mute = value != 0; break;
    case sd::C_NOISE_CLK: k.noise_clk = value & 0x3F; break;
    case sd::C_SPDIF_MODE: k.spdif = value; break;
    default: break;
    }
}

// sceSdSetEffectAttr [libsd 0xC2C]: the mode's preset; ECHO (7) / DELAY (8) take delay and feedback; EVOL = depth; ESA
// = the EEA end - size + 1. Modes outside 0..9 (RWA's -1 for ReverbType 0) are refused (libsd returns -100).
namespace {
std::array<ReverbPreset, 10> g_presets{};
bool g_presets_loaded = false;
bool g_presets_warned = false;
}  // namespace

// LIBSD.IRX: an ELF; .data's section header gives its file offset. The span used is .data 0x4A68..0x4A90 + 10 * 0x44
// (sizes, then rows), FNV-1a 64 0x896325285530ecfb in the retail module.
bool load_libsd_reverb_presets(const char* path) {
    std::FILE* f = path ? b3io::fopen(b3io::u8path(path), "rb") : nullptr;   // a UTF-8 path
    if (!f) return false;
    std::vector<uint8_t> d;
    uint8_t buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    return load_libsd_reverb_presets_bytes(d);
}
// the module's bytes as read (the disc image's too: platform_rwa.cpp reads it through b3asset/discfs.h)
bool load_libsd_reverb_presets_bytes(const std::vector<uint8_t>& d) {
    auto u16 = [&](size_t o) { return static_cast<uint32_t>(d[o] | d[o + 1] << 8); };
    auto u32 = [&](size_t o) { return u16(o) | u16(o + 2) << 16; };
    if (d.size() < 0x34 || u32(0) != 0x464C457Fu) return false;
    // the offsets in 64 bits (a corrupt header's 32-bit sums wrapped past the checks); a section header is read up to
    // +0x14
    const uint64_t shoff = u32(0x20), shent = u16(0x2E), shnum = u16(0x30), shstr = u16(0x32);
    if (shent < 0x14 || shoff + shnum * shent > d.size() || shstr >= shnum) return false;
    const uint64_t strtab = u32(size_t(shoff + shstr * shent + 0x10));
    uint64_t data_addr = 0, data_off = 0;
    bool found = false;
    for (uint64_t k = 0; k < shnum; ++k) {
        const size_t h = size_t(shoff + k * shent);
        const uint64_t name = strtab + u32(h);
        if (name + 6 <= d.size() && std::memcmp(&d[size_t(name)], ".data", 6) == 0) {
            data_addr = u32(h + 0x0C);
            data_off = u32(h + 0x10);
            found = true;
        }
    }
    if (!found) return false;
    if (0x4A68u < data_addr) return false;
    const uint64_t lo64 = data_off + (0x4A68u - data_addr), hi64 = data_off + (0x4A90u - data_addr) + 10 * 0x44;
    if (hi64 > d.size()) return false;
    const size_t lo = size_t(lo64), hi = size_t(hi64);
    uint64_t fnv = 0xcbf29ce484222325ull;
    for (size_t o = lo; o < hi; ++o) fnv = (fnv ^ d[o]) * 0x100000001b3ull;
    if (fnv != 0x896325285530ecfbull) return false;
    for (uint32_t m = 0; m < 10; ++m) {
        g_presets[m].size8 = u32(lo + 4 * m);
        const size_t row = size_t(data_off + (0x4A90u - data_addr) + m * 0x44 + 4);
        for (int r = 0; r < 32; ++r) g_presets[m].r[r] = static_cast<uint16_t>(u16(row + 2 * r));
    }
    g_presets_loaded = true;
    return true;
}

bool libsd_reverb_presets_loaded() { return g_presets_loaded; }

void Spu2MixerImpl::set_effect_attr(uint64_t t, int core, const Spu2EffectAttr& a) {
    advance(t);
    Core& k = core_[core & 1];
    k.fx = a;
    const uint32_t mode = static_cast<uint32_t>(a.mode) & 0xFF;
    if (mode >= 10) return;
    static const ReverbPreset kSilent{2, {}};   // without libsd's presets: a silent wet path (work area as OFF's)
    if (!g_presets_loaded && !g_presets_warned) {
        g_presets_warned = true;
        std::fprintf(stderr, "spu2: libsd reverb presets not loaded (load_libsd_reverb_presets); reverb silent\n");
    }
    const ReverbPreset& pr = g_presets_loaded ? g_presets[mode] : kSilent;
    std::copy(std::begin(pr.r), std::end(pr.r), k.rv.begin());
    if (mode == 7 || mode == 8) {
        const uint32_t d1 = static_cast<uint32_t>(a.delay) + 1, d5 = d1 << 5;
        k.rv[mLSAME] = static_cast<uint16_t>((d1 << 6) - k.rv[dAPF1]);
        k.rv[mRSAME] = static_cast<uint16_t>(d5 - k.rv[dAPF2]);
        k.rv[dLSAME] = static_cast<uint16_t>(k.rv[dRSAME] + d5);
        k.rv[mLCOMB1] = static_cast<uint16_t>(k.rv[mRCOMB1] + d5);
        k.rv[mLAPF1] = static_cast<uint16_t>(k.rv[mLAPF2] + d5);
        k.rv[mRAPF1] = static_cast<uint16_t>(k.rv[mRAPF2] + d5);
        k.rv[vWALL] = static_cast<uint16_t>(static_cast<uint32_t>(a.feedback) * 258);
    }
    k.evol[0] = a.depth_l;
    k.evol[1] = a.depth_r;
    k.esa = k.eea - (pr.size8 * 8 - 1);
    k.rev_cur = (k.esa >> 1) & 0xFFFFF;
}

void Spu2MixerImpl::voice_trans(uint64_t t, int, uint32_t spu_addr, const uint8_t* src, uint32_t n) {
    advance(t);
    for (uint32_t k = 0; k < n; ++k) ram_[(spu_addr + k) & kMask] = src ? src[k] : 0;
    if (stale_log_ && n) {
        const char* e = std::getenv("B3_SPU_TRACE_RING");
        unsigned lo = 0, hi = 0; double from = 0, to = 0;
        if (e) std::sscanf(e, "%x,%x,%lf,%lf", &lo, &hi, &from, &to);
        const double ts = double(t_) / 48000.0;
        if (hi && (spu_addr & kMask) < hi && ((spu_addr + n) & kMask) > lo && ts >= from && ts < to)
            std::fprintf(stderr, "spu2 trace: t %.3f upload 0x%05X..0x%05X\n", ts, spu_addr & kMask, (spu_addr + n) & kMask);
    }
    if (stale_log_ && n)
        for (uint32_t b = (spu_addr & kMask) >> 4, e = ((spu_addr + n - 1) & kMask) >> 4;; b = (b + 1) & (kMask >> 4)) {
            ++wgen_[b];
            if (b == e) break;
        }
    for (int c = 0; c < 2; ++c) {   // the transfer's accesses and its end pointer TSA + size + 1 words [SPU2 2.7]
        Core& k = core_[c];
        if (!k.irq_enable) continue;
        const uint32_t rel = (k.irqa - spu_addr) & kMask;
        if (rel < n || rel == n + 2) {
            k.irq_enable = false;
            pending_ |= 1u << c;
        }
    }
}

uint16_t Spu2MixerImpl::get_param(uint64_t t, uint16_t entry) {
    advance(t);
    const uint16_t p = entry & 0xFF00;
    if (p <= sd::VP_VOLXR && !(entry & 0x80)) {
        const Voice& v = voice(entry);
        switch (p) {
        case sd::VP_VOLL: return v.vol[0].reg;
        case sd::VP_VOLR: return v.vol[1].reg;
        case sd::VP_PITCH: return v.pitch;
        case sd::VP_ADSR1: return v.env.adsr1;
        case sd::VP_ADSR2: return v.env.adsr2;
        case sd::VP_ENVX: return static_cast<uint16_t>(v.env.level);
        case sd::VP_VOLXL: return static_cast<uint16_t>(v.vol[0].level);
        case sd::VP_VOLXR: return static_cast<uint16_t>(v.vol[1].level);
        default: break;
        }
    }
    const Core& k = core_[entry & 1];
    switch (entry & 0xFFFE) {   // EVOL also follows sceSdSetEffectAttr's depth
    case sd::P_EVOLL: return static_cast<uint16_t>(k.evol[0]);
    case sd::P_EVOLR: return static_cast<uint16_t>(k.evol[1]);
    default: break;
    }
    const auto it = regs_.find(entry);
    return it == regs_.end() ? 0 : static_cast<uint16_t>(it->second);
}

uint32_t Spu2MixerImpl::get_addr(uint64_t t, uint16_t entry) {
    advance(t);
    const uint16_t pv = entry & 0xFFC0;
    if (pv == sd::VA_SSA || pv == sd::VA_LSAX || pv == sd::VA_NAX) {
        const Voice& v = voice(entry);
        return pv == sd::VA_SSA ? v.ssa : (pv == sd::VA_LSAX ? v.lsax : v.nax);
    }
    const Core& k = core_[entry & 1];
    switch (entry & 0xFF00) {
    case sd::A_ESA: return k.esa;
    case sd::A_EEA: return k.eea;
    case sd::A_TSA: return k.tsa;
    case sd::A_IRQA: return k.irqa;
    default: break;
    }
    const auto it = regs_.find(entry);
    return it == regs_.end() ? 0 : it->second;
}

uint32_t Spu2MixerImpl::get_switch(uint64_t t, uint16_t entry) {
    advance(t);
    const Core& k = core_[entry & 1];
    switch (entry & 0xFF00) {
    case sd::S_ENDX: return k.endx;
    case sd::S_PMON: return k.pmon;
    case sd::S_NON: return k.non;
    case sd::S_VMIXL: return k.vmix[0];
    case sd::S_VMIXR: return k.vmix[1];
    case sd::S_VMIXEL: return k.vmix[2];
    case sd::S_VMIXER: return k.vmix[3];
    default: break;
    }
    const auto it = regs_.find(entry);
    return it == regs_.end() ? 0 : it->second;
}

}  // namespace b3audio
