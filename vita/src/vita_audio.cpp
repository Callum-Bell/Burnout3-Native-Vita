// The Vita's sound out: the SDL audio-stream calls the device code makes (open, put, get, queued, destroy; the SDL compat
// header's audio was stubs) served by one sceAudioOut port (48 kHz s16 stereo, the mixer's own format): a ring the game's
// pushes fill and a thread that hands the hardware kGrain frames at a time (sceAudioOutOutput blocks at the hardware's pace).
// B3VITA_AUDIO_OUT=1 turns it on; unset / 0: no device, silent. An underrun is padded with silence and counted ("[vita]
// audio out: ..." every ~10 s and at the end).
// Push mode: output starts (and restarts after running dry) only once the ring holds B3VITA_AUDIO_PRIME frames (default
// 3072 = 64 ms), so jitter is absorbed and a slow game gives whole gaps, never part-filled blocks.
// B3VITA_AUDIO_STRETCH (default 1): each block reads its frames from the ring at a rate r (linear interpolation) following
// the measured supply plus a pull towards the reserve, within [B3VITA_AUDIO_RATE_MIN (0.70), 1.05]: a game at 85% speed
// plays its sound 15% slower, with no gaps.
// Pull mode (audio_device.cpp opens the stream with a get callback: src/native/audio_queue.h keeps its own cushion and fades):
// the thread asks the callback for each block's frames; SDL_SetAudioStreamFrequencyRatio is the resampler's step. The
// port's id and block size (kGrain frames at 48 kHz) give the queue's cushion; there is no device list on the Vita.
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

extern "C" void b3vita_thread_label(const char* label);   // vita_main.cpp

namespace {
constexpr int kGrain = 512;          // frames a hardware block (a multiple of 64): ~10.7 ms at 48 kHz
constexpr std::size_t kCap = 16384;  // ring frames (~341 ms: above the drift guard's ~160 ms ceiling)
constexpr SDL_AudioDeviceID kPortId = 2;   // SDL_GetAudioStreamDevice's id of the one port (not 0, not the defaults)
std::size_t prime_frames() {         // the reserve the output (re)starts at (B3VITA_AUDIO_PRIME, 512-8192)
    const char* e = std::getenv("B3VITA_AUDIO_PRIME");
    const long v = e && *e ? std::atol(e) : 3072;
    return std::size_t(std::clamp<long>(v, kGrain, 8192));
}
bool stretch_on() {                  // the output follows the game's supply (B3VITA_AUDIO_STRETCH, default 1)
    const char* e = std::getenv("B3VITA_AUDIO_STRETCH");
    return !(e && *e == '0');
}
double rate_min() {                  // the slowest the output plays the supply (B3VITA_AUDIO_RATE_MIN, 0.5-1.0)
    const char* e = std::getenv("B3VITA_AUDIO_RATE_MIN");
    const double v = e && *e ? std::atof(e) : 0.70;
    return std::clamp(v, 0.5, 1.0);
}
constexpr double kRateMax = 1.05;    // above the supply only to bring the ring back to the reserve
constexpr int kEstBlocks = 48;       // the supply's measuring window (blocks: ~0.5 s)
}  // namespace

struct SDL_AudioStream {
    int port = -1;
    std::mutex mu;
    std::vector<std::int16_t> ring = std::vector<std::int16_t>(kCap * 2);
    std::size_t head = 0, count = 0;   // frames
    std::atomic<bool> run{true};
    std::thread th;
    SDL_AudioStreamCallback cb = nullptr;   // (1.4.0 merge) the get callback (audio_device.cpp's pull), else push mode
    void* cb_user = nullptr;
    std::atomic<float> ratio{1.0f};         // SDL_SetAudioStreamFrequencyRatio: source frames per output frame
    double phase = 0.0;                     // the resampler's position between the ring's first two frames (thread's)
    // counters (the thread's; pushed / drained under mu; read at the log lines)
    std::uint64_t blocks = 0, short_blocks = 0, silent_frames = 0, empty_blocks = 0, overflow_frames = 0, pushed = 0;
    std::uint64_t rebuffers = 0, drained = 0;   // restarts after running dry; frames the drift guard took out
    bool primed = false;    // a block with data has gone out (the silence before the first push is not an underrun)
    bool playing = false;   // the ring reached the reserve; false again when it runs dry
    const std::size_t prime = prime_frames();
    std::uint64_t w_blocks = 0, w_short = 0, w_pushed = 0, w_rebuf = 0;   // the previous line's figures (the window's base)
    // the rate follower (the thread's own state, under mu; the window's figures reset at each line)
    const bool stretch = stretch_on();
    const double rmin = rate_min();
    double rate = 1.0, est = 1.0, frac = 0.0;   // frac: the read position past the ring's head (0 <= frac < 1)
    std::uint64_t est_base = 0;                 // pushed - drained at the last estimate
    int est_n = 0;
    double w_rate_sum = 0.0, w_rate_min = 1e9;
    std::uint64_t w_rate_n = 0, w_stretched = 0, stretched = 0;

    void log(const char* when) {
        std::uint64_t p, d;
        {
            std::lock_guard<std::mutex> l(mu);
            p = pushed;
            d = drained;
        }
        const std::uint64_t played = (blocks - w_blocks) * kGrain;
        std::printf("[vita] audio out (%s): %llu blocks of %d frames, %llu short (%llu frames of silence; %llu blocks wholly "
                    "empty), %llu frames pushed, %llu dropped at a full ring; %llu re-buffers (reserve %u frames), %llu taken by "
                    "the drift guard; this window: %llu pushed of %llu played (%.0f%%), %llu short, %llu re-buffers; rate %s mean %.3f "
                    "min %.3f, %llu blocks stretched (%llu in all)\n",
                    when, (unsigned long long)blocks, kGrain, (unsigned long long)short_blocks, (unsigned long long)silent_frames,
                    (unsigned long long)empty_blocks, (unsigned long long)p, (unsigned long long)overflow_frames,
                    (unsigned long long)rebuffers, unsigned(prime), (unsigned long long)d, (unsigned long long)(p - w_pushed),
                    (unsigned long long)played, played ? 100.0 * double(p - w_pushed) / double(played) : 0.0,
                    (unsigned long long)(short_blocks - w_short), (unsigned long long)(rebuffers - w_rebuf), stretch ? "follows" : "fixed",
                    w_rate_n ? w_rate_sum / double(w_rate_n) : 1.0, w_rate_n ? w_rate_min : 1.0, (unsigned long long)w_stretched,
                    (unsigned long long)stretched);
        std::fflush(stdout);
        w_rate_sum = 0.0;
        w_rate_min = 1e9;
        w_rate_n = 0;
        w_stretched = 0;
        w_blocks = blocks;
        w_short = short_blocks;
        w_pushed = p;
        w_rebuf = rebuffers;
    }
    // one block at the followed rate; returns kGrain (played) or 0 (silence: not started, or a re-buffer)
    std::size_t stretch_block(std::int16_t* out) {
        std::lock_guard<std::mutex> l(mu);
        if (++est_n >= kEstBlocks) {   // the supply: frames that reached the ring per frame played
            const std::uint64_t in = pushed - drained;
            if (playing) est += 0.35 * (double(in - est_base) / double(kEstBlocks * kGrain) - est);
            est_base = in;
            est_n = 0;
        }
        if (!playing && count >= prime) {
            playing = true;
            frac = 0.0;
            rate = std::clamp(est, rmin, 1.0);
        }
        if (!playing) return 0;
        const double level = double(count) - frac;
        const double err = std::clamp((level - double(prime)) / double(prime), -1.0, 1.0);
        const double target = std::clamp(est + 0.10 * err, rmin, kRateMax);
        rate += 0.05 * (target - rate);
        double r = rate;
        // the block reads ring frames floor(frac + j r) and the one after, j < kGrain
        auto fits = [&](double rr) { return std::size_t(frac + double(kGrain - 1) * rr) + 2 <= count; };
        if (!fits(r)) {
            const double fit = (double(count) - 2.0 - frac) / double(kGrain - 1) - 1e-9;
            if (fit < rmin || !fits(fit)) {   // ran dry even at the slowest: silence until the reserve is back
                playing = false;
                ++rebuffers;
                return 0;
            }
            r = fit;
            rate = std::min(rate, fit);
        }
        const auto at = [&](std::size_t i) { return &ring[((head + i) % kCap) * 2]; };
        for (int j = 0; j < kGrain; ++j) {
            const double pos = frac + double(j) * r;
            const std::size_t i = std::size_t(pos);
            const double t = pos - double(i);
            const std::int16_t* a = at(i);
            const std::int16_t* b = at(i + 1);
            out[2 * j] = std::int16_t(std::lround(a[0] + (b[0] - a[0]) * t));
            out[2 * j + 1] = std::int16_t(std::lround(a[1] + (b[1] - a[1]) * t));
        }
        const double end = frac + double(kGrain) * r;
        const std::size_t adv = std::min(std::size_t(end), count);
        head = (head + adv) % kCap;
        count -= adv;
        frac = end - double(adv);
        if (frac >= 1.0) frac = 0.0;   // (only when count ran out exactly: the next block starts at the head)
        w_rate_sum += r;
        w_rate_min = std::min(w_rate_min, r);
        ++w_rate_n;
        if (std::fabs(r - 1.0) > 0.005) {
            ++w_stretched;
            ++stretched;
        }
        return std::size_t(kGrain);
    }
    void loop() {
        b3vita_thread_label("audio_out");   // the meter's thread map (vita_main.cpp)
        sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 64);   // the highest user priority: it only copies and blocks
        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF,
                                             SCE_KERNEL_CPU_MASK_USER_0 | SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
        std::vector<std::int16_t> buf(kGrain * 2);
        std::uint64_t next_log = 48000ull * 10 / kGrain;
        while (run.load(std::memory_order_relaxed)) {
            const double r = cb ? double(ratio.load(std::memory_order_relaxed)) : 1.0;
            const bool plain = r == 1.0 && phase == 0.0;
            // the ring's frames this block reads: a plain copy kGrain; resampled, up to the last output's next frame
            const std::size_t need = plain ? std::size_t(kGrain) : std::size_t(phase + (kGrain - 1) * r) + 2;
            if (cb) {   // pull mode: the callback fills the ring to what this block needs (it calls SDL_PutAudioStreamData)
                std::size_t have;
                {
                    std::lock_guard<std::mutex> l(mu);
                    have = count;
                }
                if (have < need) cb(cb_user, this, int((need - have) * 4), int(need * 4));
            }
            std::size_t got = 0;
            if (stretch && !cb) {   // the supply follower in push mode only: in pull mode the ring holds about one
                                    // block (the callback fills to `need`), never the push-mode reserve; the output queue follows
                got = stretch_block(buf.data());
            } else {
                std::lock_guard<std::mutex> l(mu);
                if (cb) {   // pull mode: the output queue keeps the reserve (it pads); every block plays
                    if (plain || count < need) {   // a plain copy (or too little for the resampler: what there is, the phase reset)
                        phase = 0.0;
                        got = std::min<std::size_t>(count, kGrain);
                        for (std::size_t done = 0; done < got;) {
                            const std::size_t n = std::min(got - done, kCap - head);
                            std::memcpy(&buf[done * 2], &ring[head * 2], n * 4);
                            head = (head + n) % kCap;
                            done += n;
                        }
                        count -= got;
                    } else {   // linear interpolation at phase + i * r
                        for (int i = 0; i < kGrain; ++i) {
                            const double pos = phase + i * r;
                            const std::size_t k = std::size_t(pos);
                            const float f = float(pos - double(k));
                            const std::int16_t* a = &ring[((head + k) % kCap) * 2];
                            const std::int16_t* b = &ring[((head + k + 1) % kCap) * 2];
                            for (int c = 0; c < 2; ++c)
                                buf[i * 2 + c] = std::int16_t(std::lrintf(float(a[c]) + (float(b[c]) - float(a[c])) * f));
                        }
                        const double end = phase + kGrain * r;
                        const std::size_t used = std::min(std::size_t(end), count);
                        phase = end - double(std::size_t(end));
                        head = (head + used) % kCap;
                        count -= used;
                        got = kGrain;
                    }
                } else {   // push mode: the reserve
                    if (!playing && count >= prime) playing = true;
                    if (playing && count < std::size_t(kGrain)) {   // ran dry: silence until the reserve is back
                        playing = false;
                        ++rebuffers;
                    }
                    got = playing ? std::size_t(kGrain) : 0;
                    for (std::size_t done = 0; done < got;) {
                        const std::size_t n = std::min(got - done, kCap - head);
                        std::memcpy(&buf[done * 2], &ring[head * 2], n * 4);
                        head = (head + n) % kCap;
                        done += n;
                    }
                    count -= got;
                }
            }
            if (got < std::size_t(kGrain)) {
                std::memset(&buf[got * 2], 0, (kGrain - got) * 4);
                if (primed) {
                    ++short_blocks;
                    silent_frames += kGrain - got;
                    if (got == 0) ++empty_blocks;
                }
            }
            if (got > 0) primed = true;
            sceAudioOutOutput(port, buf.data());
            if (++blocks == next_log) {
                next_log += 48000ull * 10 / kGrain;
                log("10 s");
            }
        }
    }
};

SDL_AudioStream* SDL_OpenAudioDeviceStream(SDL_AudioDeviceID, const SDL_AudioSpec* spec, SDL_AudioStreamCallback cb, void* user) {
    const char* e = std::getenv("B3VITA_AUDIO_OUT");
    if (!e || std::atoi(e) == 0) return nullptr;   // no device, the game runs silent
    if (!spec || spec->format != SDL_AUDIO_S16LE || spec->channels != 2 || spec->freq != 48000) {
        std::printf("[vita] audio out: only 48 kHz s16 stereo is served\n");
        return nullptr;
    }
    const int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, kGrain, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        std::printf("[vita] audio out: sceAudioOutOpenPort failed 0x%08X\n", unsigned(port));
        std::fflush(stdout);
        return nullptr;
    }
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port, SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);
    auto* s = new SDL_AudioStream;
    s->port = port;
    s->cb = cb;
    s->cb_user = user;
    s->th = std::thread([s] { s->loop(); });
    std::printf("[vita] audio out (B3VITA_AUDIO_OUT): port %d, BGM 48 kHz stereo, %d-frame blocks, ring %u frames, %s\n", port, kGrain,
                unsigned(kCap), cb ? "pulled (the output queue's callback; its rate ratio resampled)" : "pushed");
    std::fflush(stdout);
    return s;
}

bool SDL_ResumeAudioStreamDevice(SDL_AudioStream* s) { return s != nullptr; }

void SDL_DestroyAudioStream(SDL_AudioStream* s) {
    if (!s) return;
    s->run = false;
    if (s->th.joinable()) s->th.join();   // (the last sceAudioOutOutput returns within a block)
    s->log("end");
    sceAudioOutReleasePort(s->port);
    delete s;
}

bool SDL_PutAudioStreamData(SDL_AudioStream* s, const void* data, int bytes) {
    if (!s || bytes <= 0) return false;
    const std::size_t frames = std::size_t(bytes) / 4;
    const auto* src = static_cast<const std::int16_t*>(data);
    std::lock_guard<std::mutex> l(s->mu);
    s->pushed += frames;
    std::size_t take = frames;
    if (take > kCap - s->count) {   // full: the oldest frames make room (the drift guard keeps it from happening)
        const std::size_t drop = std::min(s->count, take - (kCap - s->count));
        s->head = (s->head + drop) % kCap;
        s->count -= drop;
        s->overflow_frames += drop;
        if (take > kCap) {
            src += (take - kCap) * 2;
            s->overflow_frames += take - kCap;
            take = kCap;
        }
    }
    std::size_t tail = (s->head + s->count) % kCap;
    for (std::size_t done = 0; done < take;) {
        const std::size_t n = std::min(take - done, kCap - tail);
        std::memcpy(&s->ring[tail * 2], src + done * 2, n * 4);
        tail = (tail + n) % kCap;
        done += n;
    }
    s->count += take;
    return true;
}

int SDL_GetAudioStreamData(SDL_AudioStream* s, void* data, int bytes) {   // (the drift guard's drop: reads from the front)
    if (!s || bytes <= 0) return -1;
    auto* dst = static_cast<std::int16_t*>(data);
    std::lock_guard<std::mutex> l(s->mu);
    const std::size_t want = std::min(std::size_t(bytes) / 4, s->count);
    for (std::size_t done = 0; done < want;) {
        const std::size_t n = std::min(want - done, kCap - s->head);
        std::memcpy(dst + done * 2, &s->ring[s->head * 2], n * 4);
        s->head = (s->head + n) % kCap;
        done += n;
    }
    s->count -= want;
    s->drained += want;
    return int(want * 4);
}

int SDL_GetAudioStreamQueued(SDL_AudioStream* s) {
    if (!s) return 0;
    std::lock_guard<std::mutex> l(s->mu);
    return int(s->count * 4);
}

// (1.4.0 merge) audio_device.cpp's block size and rate control
SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream* s) { return s ? kPortId : 0; }

bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID id, SDL_AudioSpec* spec, int* frames) {
    if (id != kPortId) {
        if (frames) *frames = 0;
        return false;
    }
    if (spec) *spec = SDL_AudioSpec{SDL_AUDIO_S16LE, 2, 48000};
    if (frames) *frames = kGrain;
    return true;
}

bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream* s, float r) {
    if (!s || !(r >= 0.01f && r <= 100.0f)) return false;
    s->ratio.store(r, std::memory_order_relaxed);
    return true;
}
