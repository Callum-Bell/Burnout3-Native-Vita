// src/native/audio_device.cpp: see audio_device.h.
#include "audio_device.h"

#ifndef B3_AUDIO_DEVICE_ONLY   // b3render builds the device alone (src/b3replay/nativeaudio.cpp)
#include "rwa_iop.h"
#include "../audio/spu2_mixer.h"
#endif

#include <SDL3/SDL.h>

#include "b3live/fe_cores.h"   // the render thread's word: a race view shown or not
#include "b3live/audio_scene.h"   // the race's pause menu up, the player's crash on (the game thread's word)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace b3native {

bool AudioDevice::open() {
    if (stream_) return true;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        if (!told_) std::fprintf(stderr, "audio: SDL audio init failed (%s); running silent\n", SDL_GetError());
        told_ = true;
        return false;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16LE, 2, 48000};
    queue_.reset();
    ratio_set_ = 1.0;
    pull_buf_.assign(2 * 16384, 0);   // the largest piece the callback fills at once (it loops for more)
    // the device's stream pulls from the output queue (audio_queue.h) when it needs more
    SDL_AudioStream* s = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
                                                   [](void* u, SDL_AudioStream* st, int add, int total) { AudioDevice::pull(u, st, add, total); }, this);
    if (!s) {
        if (!told_) std::fprintf(stderr, "audio: no playback device (%s); running silent\n", SDL_GetError());
        told_ = true;
        return false;
    }
    SDL_ResumeAudioStreamDevice(s);
    stream_ = s;
    told_ = false;
    physical_ = find_physical();
    {   // the device's block, in this stream's 48 kHz frames (regulate's cushion holds at least one)
        SDL_AudioSpec dspec{};
        int frames = 0;
        block_ = SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(s), &dspec, &frames) && frames > 0 && dspec.freq > 0
                     ? (size_t(frames) * 48000 + size_t(dspec.freq) - 1) / size_t(dspec.freq) : 0;
    }
    {   // B3NATIVE_AUDIO_CUSHION_MS (the queue's target, default 60 ms = 2880 frames) and B3NATIVE_AUDIO_STRETCH (the
        // slow side's reach in percent); the Vita sets 125 / 6 (vita_main.cpp's AUD defaults)
        size_t cushion = 2880;
        if (const char* e = std::getenv("B3NATIVE_AUDIO_CUSHION_MS"); e && *e) {
            const double ms = std::atof(e);
            if (ms >= 20.0 && ms <= 1000.0) cushion = size_t(ms * 48.0);
        }
        queue_.set_target(OutputQueue::target_for(effective_target(cushion, block_), block_));
        // B3NATIVE_AUDIO_FE_CUSHION_MS=<ms> (default 400; 0: off): while the render thread shows no race view
        base_target_ = queue_.target();
        fe_target_ = 0;
        {
            const char* e = std::getenv("B3NATIVE_AUDIO_FE_CUSHION_MS");
            const double ms = (e && *e) ? std::atof(e) : 400.0;
            if (ms >= 20.0 && ms <= 1000.0) fe_target_ = OutputQueue::target_for(size_t(ms * 48.0), block_);
        }
        fe_on_ = false;
        if (const char* e = std::getenv("B3NATIVE_AUDIO_STRETCH"); e && *e) queue_.set_reach_low(std::atof(e) / 100.0);
        // three switches, each default off (the game's mix unchanged: the output's latency and its reading speed only).
        //    Vita 125 ms). The race runs 55-57 VBlanks a second
        //    at its start; a deeper queue rides them out (the stretch fills it while the game is on time).
        //    the target (FE_CUSHION_MS's 400 ms: page builds up to 282 ms there)
        //    against the device's, ~100 ms windows) down to 1 - pct (the sound lower and longer, as the crash camera's
        //    slow motion; the P gain the 6 % reach's), kept after the crash until the ratio is back within
        //    B3NATIVE_AUDIO_STRETCH's reach (no step in the pitch). Off: the crash fades out and in every ~0.5 s (15 of
        //    the race's 27; a simulation: the P + I control alone reaches 0.86 at most in a 7 s crash).
        race_target_ = 0;
        {   // 200 ms is the default; =0 off
            const char* e = std::getenv("B3NATIVE_AUDIO_RACE_CUSHION_MS");
            const double ms = (e && *e) ? std::atof(e) : 200.0;
            if (ms >= 20.0 && ms <= 1000.0) race_target_ = OutputQueue::target_for(size_t(ms * 48.0), block_);
        }
        if (race_target_) {
            base_target_ = race_target_;
            queue_.set_target(base_target_);
        }
        pause_fe_ = [] { const char* e = std::getenv("B3NATIVE_AUDIO_PAUSE_FE"); return !(e && *e == '0'); }();   // default 1
        {   // (the race's reach set again: a reopen in a crash would otherwise read the crash's back)
            const char* e = std::getenv("B3NATIVE_AUDIO_STRETCH");
            queue_.set_reach_low(e && *e ? std::atof(e) / 100.0 : OutputQueue::kMaxAdjust);
            base_reach_ = queue_.reach_low();
        }
        crash_reach_ = 0.0;
        {   // 35 % is the default (the crash's lates 35 -> 22 alone, 9 with the set); =0 off
            const char* e = std::getenv("B3NATIVE_AUDIO_CRASH_STRETCH");
            const double r = ((e && *e) ? std::atof(e) : 35.0) / 100.0;
            if (r > base_reach_) crash_reach_ = std::min(r, 0.4);
        }
        crash_on_ = false;
        // B3NATIVE_AUDIO_FOLLOW_FIX: the crash's rate follow (CRASH_STRETCH above).
        {
            const char* e = std::getenv("B3NATIVE_AUDIO_FOLLOW_FIX");
            const int fix = e && *e ? std::clamp(std::atoi(e), 0, 3) : 0;
            double prior = 0.0;
            if (fix & 1) {
                const char* p = std::getenv("B3NATIVE_AUDIO_FOLLOW_PRIOR");
                const double pct = p && *p ? std::atof(p) : 85.0;
                prior = (pct >= 50.0 && pct <= 99.0 ? pct : 85.0) / 100.0;
            }
            queue_.set_follow_prior(prior, 0.02);
            queue_.set_follow_refill_fix((fix & 2) != 0);
            follow_fix_ = fix;
            if (fix && !told_d2_) {
                std::printf("audio: AUDIO D2 (B3NATIVE_AUDIO_FOLLOW_FIX %d): the crash's follow %s; the follow's window %s\n", fix,
                            (fix & 1) ? "seeded with a prior rate, down to it at up to 0.02 a push" : "as before (no prior)",
                            (fix & 2) ? "reset when a late's sound comes back" : "as before");
                if (fix & 1) std::printf("audio: AUDIO D2-a prior %.3f (B3NATIVE_AUDIO_FOLLOW_PRIOR; crash reach %.1f %%)\n", prior, crash_reach_ * 100.0);
                std::fflush(stdout);
                told_d2_ = true;
            }
        }
        // two switches, default off (the mix unchanged). - B3NATIVE_AUDIO_RESUME_MS=<20..1000>: a late's sound comes
        // back once the queue holds that much
        //    device block + a fade + two VBlanks), not the whole target; the stretch refills the rest while it plays.
        //    Not after a silent span's starve (a load: the race's start keeps the whole target) nor at the start.
        //    from then on (its frames before the span stay the late's; its refill after the span is the span's, and
        //    comes back at the whole target). Counting only: the sound is the same.
        //    back at its target and the ratio within B3NATIVE_AUDIO_STRETCH's reach (the P gain the 6 % reach's, as the
        //    crash's: no pitch step). With RESUME_MS the refill plays (the sound a little lower for a second or two)
        //    instead of being silence: the race's 0.95-0.97 game rate leaves the 6 % reach ~1-3 % to refill with.
        //    play3r8/sim: a race at 0.97 with 120 ms stalls a second 262 k frames of silence a minute -> 239 k
        //    -> 54 k (+ REFILL 15); a pause menu at 0.93 with 450 ms stalls 352 k -> 318 k -> 90 k.
        {
            size_t resume = 0;
            if (const char* e = std::getenv("B3NATIVE_AUDIO_RESUME_MS"); e && *e) {
                const double ms = std::atof(e);
                if (ms >= 20.0 && ms <= 1000.0) resume = OutputQueue::target_for(size_t(ms * 48.0), block_);
            }
            queue_.set_resume(resume);
            const char* q = std::getenv("B3NATIVE_AUDIO_QUIET_SPAN");
            const bool qs = q && *q && *q != '0';
            queue_.set_quiet_span(qs);
            const char* rf = std::getenv("B3NATIVE_AUDIO_REFILL_STRETCH");
            const double refill = rf && *rf ? std::atof(rf) / 100.0 : 0.0;
            queue_.set_refill_reach(refill > base_reach_ ? refill : 0.0);
            if (!told_r8_ && (resume || qs || refill > base_reach_)) {
                std::fprintf(stderr, "audio: PLAY-3 round 8: a late's sound back at %zu frames (%.0f ms; B3NATIVE_AUDIO_RESUME_MS %s), the refill's "
                             "slow-side reach %.1f %% (B3NATIVE_AUDIO_REFILL_STRETCH %s), a late a silent span overtakes counted as the span's "
                             "(B3NATIVE_AUDIO_QUIET_SPAN %d)\n",
                             resume ? resume : base_target_, double(resume ? resume : base_target_) / 48.0, resume ? "set" : "off: the target",
                             (refill > base_reach_ ? std::min(refill, 0.4) : base_reach_) * 100.0, refill > base_reach_ ? "set" : "off", qs ? 1 : 0);
                told_r8_ = true;
            }
        }
        if (!told_r7_ && (race_target_ || pause_fe_ || crash_reach_ > 0.0)) {
            std::fprintf(stderr, "audio: PLAY-3 round 7: race view target %zu frames (%.0f ms; B3NATIVE_AUDIO_RACE_CUSHION_MS %s), the race's pause "
                         "menu %s (B3NATIVE_AUDIO_PAUSE_FE), the player's crash: slow-side reach %.1f %% (B3NATIVE_AUDIO_CRASH_STRETCH; else %.1f %%)\n",
                         base_target_, double(base_target_) / 48.0, race_target_ ? "set" : "off",
                         pause_fe_ && fe_target_ ? "as the front end" : "as the race", (crash_reach_ > 0.0 ? crash_reach_ : base_reach_) * 100.0,
                         base_reach_ * 100.0);
            told_r7_ = true;
        }
        if (!told_cfg_) {
            std::fprintf(stderr, "audio: output queue target %zu frames (%.0f ms), slow-side reach %s%% (AUD-5: B3NATIVE_AUDIO_CUSHION_MS / "
                         "B3NATIVE_AUDIO_STRETCH)\n", queue_.target(), double(queue_.target()) / 48.0,
                         std::getenv("B3NATIVE_AUDIO_STRETCH") ? std::getenv("B3NATIVE_AUDIO_STRETCH") : "0.5");
            told_cfg_ = true;
        }
    }
    return true;
}

void AudioDevice::pull(void* self, void* stream, int additional, int) {
    auto* d = static_cast<AudioDevice*>(self);
    if (additional <= 0) return;
    // in pieces of the buffer sized at the open (no allocation on the device's thread)
    const size_t cap = d->pull_buf_.size() / 2;
    for (size_t left = size_t(additional + 3) / 4; left > 0 && cap > 0;) {
        const size_t n = std::min(left, cap);
        d->queue_.pull(d->pull_buf_.data(), n);
        SDL_PutAudioStreamData(static_cast<SDL_AudioStream*>(stream), d->pull_buf_.data(), int(n * 4));
        left -= n;
    }
}

uint32_t AudioDevice::device_id() const {
    return stream_ ? uint32_t(SDL_GetAudioStreamDevice(static_cast<SDL_AudioStream*>(stream_))) : 0u;
}

uint32_t AudioDevice::find_physical() const {
    const uint32_t logical = device_id();
    if (!logical) return 0;
    const char* name = SDL_GetAudioDeviceName(SDL_AudioDeviceID(logical));   // the physical device's name under it
    if (!name) return 0;
    const std::string want = name;
    uint32_t found = 0;
    int n = 0;
    if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
        for (int k = 0; k < n && !found; ++k)
            if (const char* nm = SDL_GetAudioDeviceName(ids[k]); nm && want == nm) found = uint32_t(ids[k]);
        SDL_free(ids);
    }
    return found;
}

bool AudioDevice::still_playing_after_removal(uint32_t which) {
    const uint32_t logical = device_id();
    if (!logical) return false;
    if (which == logical) return false;   // the stream's own (logical) device
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_AudioDeviceID(logical), &spec, &frames)) return false;   // no longer known
    const uint32_t now = find_physical();   // SDL moves the default device to the new default when it can
    if (!now && physical_) return false;    // it was listed at the open, and nothing is under the stream any more
    physical_ = now;                        // (never found by name on this system: the logical device decides)
    return true;
}

void AudioDevice::close() {
    if (!stream_) return;
    SDL_DestroyAudioStream(static_cast<SDL_AudioStream*>(stream_));   // (the callback is not called after this returns)
    stream_ = nullptr;
}

void AudioDevice::push(const int16_t* lr, size_t frames) {
    pushed_ += frames;
    if (!stream_ || frames == 0) return;
    const uint64_t under = queue_.underruns();
    const bool front = b3live::fe_cores::state().load(std::memory_order_relaxed) == 1;
    const bool paused = b3live::audio_scene::paused().load(std::memory_order_relaxed);
    const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
    if (fe_target_) {   // B3NATIVE_AUDIO_FE_CUSHION_MS: the front end's deeper cushion, the race's own
        const bool fe = front || (pause_fe_ && paused);
        if (fe != fe_on_) {
            fe_on_ = fe;
            queue_.set_target(fe ? fe_target_ : base_target_);
            if (++fe_switches_ <= 20)
                std::fprintf(stderr, "audio: PLAY-3 output queue target %zu frames (%.0f ms: %s; B3NATIVE_AUDIO_FE_CUSHION_MS)\n", queue_.target(),
                             double(queue_.target()) / 48.0,
                             front ? "no race view" : fe ? "the race's pause menu (B3NATIVE_AUDIO_PAUSE_FE)" : "a race view");
        }
    }
    if (crash_reach_ > 0.0) {
        const bool want = crash || (crash_on_ && queue_.ratio() < 1.0 - base_reach_);
        if (crash_on_) crash_rate_ = queue_.rate();
        if (want != crash_on_) {
            crash_on_ = want;
            queue_.set_reach_low(want ? crash_reach_ : base_reach_, want ? 0.06 : 0.2);
            queue_.set_follow(want);
            if (++crash_switches_ <= 20)
                std::fprintf(stderr, "audio: PLAY-3 round 7 slow-side reach %.1f %% (%s; B3NATIVE_AUDIO_CRASH_STRETCH; ratio now %.4f, "
                             "the game's rate %.4f)\n", queue_.reach_low() * 100.0,
                             want ? "the player's crash: the ratio follows the game's rate" : "the crash over, the ratio back within the race's reach",
                             queue_.ratio(), crash_rate_);
            if (follow_fix_ && crash_switches_ <= 20) {   // the switch's counts so far, and the late split
                std::printf("audio: AUDIO D2 (B3NATIVE_AUDIO_FOLLOW_FIX %d) %s: seeds %llu, window resets %llu, the rate now %.4f; "
                            "lates so far: crash %llu, race %llu, front end %llu, pause menu %llu\n",
                            follow_fix_, want ? "crash on" : "crash over", (unsigned long long)queue_.follow_seeds(),
                            (unsigned long long)queue_.follow_window_resets(), queue_.rate(), (unsigned long long)late_crash_,
                            (unsigned long long)late_race_, (unsigned long long)late_fe_, (unsigned long long)late_pause_);
                std::fflush(stdout);
            }
        }
    }
    queue_.push(lr, frames);
    // the rate control's ratio to the stream: it reads the queue that much faster (> 1) or slower; set when it moved by
    // more than a part in a million (SDL's resampler follows it smoothly)
    const double r = queue_.ratio();
    if (r != ratio_set_ && (r - ratio_set_ > 1e-6 || ratio_set_ - r > 1e-6)) {
        SDL_SetAudioStreamFrequencyRatio(static_cast<SDL_AudioStream*>(stream_), float(r));
        ratio_set_ = r;
    }
    if (const uint64_t u = queue_.underruns(); u > late_seen_) {   // each time the game's sound was late (50 lines)
        late_seen_ = u;
        ++(front ? late_fe_ : paused ? late_pause_ : crash ? late_crash_ : late_race_);
        if (u <= 50)
            std::fprintf(stderr, "audio: PLAY-3 the game's sound late %llu (pushed %llu frames so far; target %zu frames, a %s) [round 7: %s; "
                         "silence so far %llu frames; lates: front end %llu, pause menu %llu, crash %llu, race %llu; reach %.1f %%, ratio %.4f]\n",
                         (unsigned long long)u, (unsigned long long)pushed_, queue_.target(), front ? "front end" : "race view",
                         front ? "front end" : paused ? "the race's pause menu" : crash ? "the player's crash" : "the race",
                         (unsigned long long)queue_.padded(), (unsigned long long)late_fe_, (unsigned long long)late_pause_,
                         (unsigned long long)late_crash_, (unsigned long long)late_race_, queue_.reach_low() * 100.0, queue_.ratio());
    }
    {   // each starve's own length when the sound is back (60 lines): the game's gap (no push) and the refill (the game
        // back, the queue filling to the level it resumes at)
        OutputQueue::Starve st;
        if (const uint64_t k = queue_.last_starve(st); k > starve_seen_) {
            starve_seen_ = k;
            if (k <= 60)
                std::fprintf(stderr, "audio: PLAY-3 round 8: starve %llu over (%s): %llu frames of silence = the game's gap %llu + the refill %llu "
                             "(%llu of them while silent on purpose%s); back at %zu frames (wanted %zu, target %zu)\n",
                             (unsigned long long)k, st.quiet ? "a silent span's" : "a late", (unsigned long long)st.pad,
                             (unsigned long long)st.gap, (unsigned long long)st.refill, (unsigned long long)st.quiet_frames,
                             st.into_quiet ? "; overtaken by the span: counted as its from then (B3NATIVE_AUDIO_QUIET_SPAN)" : "",
                             st.level, st.want, queue_.target());
        }
    }
    if (!told_pad_ && under > 0) {
        std::fprintf(stderr, "audio: the game's sound was late (the device ran the queue dry): faded out, then back in after a %zu-frame cushion "
                     "(device block %zu; logged once)\n", queue_.target(), block_);
        told_pad_ = true;
    }
}

size_t AudioDevice::queued_frames() const {
    return stream_ ? queue_.level() : 0;
}

void AudioDevice::regulate(size_t target, size_t) {
    queue_.set_target(effective_target(target, block_));   // (the drift guard is the output queue's: audio_queue.h)
}

}  // namespace b3native

#ifndef B3_AUDIO_DEVICE_ONLY
namespace b3audio {

size_t pump(b3native::RwaIop& iop, Spu2Mixer& mixer, b3native::AudioDevice* device, uint32_t samples) {
    iop.advance(samples);
    int16_t buf[2 * 2048];
    size_t total = 0;
    for (size_t n; (n = mixer.read_output(buf, 2048)) > 0;) {
        if (device) device->push(buf, n);
        total += n;
    }
    return total;
}

}  // namespace b3audio
#endif
