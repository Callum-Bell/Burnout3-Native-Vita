// the SPU2 mixer split over two threads (B3_SPU_SPLIT=1; platform_rwa.cpp).
#include <condition_variable>
#ifndef B3_AUDIO_SPU2_MIXER_SPLIT_H
#define B3_AUDIO_SPU2_MIXER_SPLIT_H

#include "spu2_mixer_impl.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace b3audio {

class Spu2MixerSplit final : public Spu2Mixer {
public:
    explicit Spu2MixerSplit(size_t output_frames = 1u << 16, bool state_only = true);   // false: tests
    // native mode, B3NATIVE_AUDIOFAST; platform_rwa.cpp: the audio side in the audio-only mode
    // (Spu2MixerImpl::set_audio_fast: the same output, a fraction of the cost)
    Spu2MixerSplit(size_t output_frames, bool state_only, bool audio_fast, bool threaded);
    ~Spu2MixerSplit() override;

    void set_param(uint64_t t, uint16_t entry, uint16_t value) override;
    void set_addr(uint64_t t, uint16_t entry, uint32_t addr) override;
    void set_switch(uint64_t t, uint16_t entry, uint32_t value) override;
    void set_core_attr(uint64_t t, uint16_t entry, uint16_t value) override;
    void set_effect_attr(uint64_t t, int core, const Spu2EffectAttr& a) override;
    void voice_trans(uint64_t t, int channel, uint32_t spu_addr, const uint8_t* src, uint32_t n) override;
    uint16_t get_param(uint64_t t, uint16_t entry) override { return state_.get_param(t, entry); }
    uint32_t get_addr(uint64_t t, uint16_t entry) override { return state_.get_addr(t, entry); }
    uint32_t get_switch(uint64_t t, uint16_t entry) override { return state_.get_switch(t, entry); }
    const uint8_t* sound_ram() const override { return state_.sound_ram(); }
    void note_sram_read(uint32_t spu, uint32_t n) override { state_.note_sram_read(spu, n); }
    uint64_t run(uint64_t t, uint32_t* irq_cores) override {
        if (!probe_clock_) return state_.run(t, irq_cores);
        const uint64_t t0 = probe_clock_();
        const uint64_t r = state_.run(t, irq_cores);
        probe_.state_ns += probe_clock_() - t0;
        ++probe_.state_calls;
        return r;
    }
    // platform_rwa.cpp B3NATIVE_AUDIO_TIMES=2: the caller's time in the state side (run) and in the audio side when it
    // is not threaded (each write's and read_output's catch-up), by `clock` (ns); nullptr: off (no clock calls)
    struct Probe {
        uint64_t state_ns = 0, state_calls = 0, audio_ns = 0, audio_calls = 0;
    };
    void set_probe(uint64_t (*clock)()) { probe_clock_ = clock; }
    // platform_rwa.cpp B3NATIVE_AUDIO_TIMES=3: the audio side's parts (Spu2MixerImpl::set_part_probe), when it renders
    // in the caller's thread (not threaded); threaded: nothing (all zero)
    void set_part_probe(uint64_t (*clock)()) {
        if (!threaded_) full_->set_part_probe(clock);
    }
    Spu2MixerImpl::PartProbe take_part_probe() { return threaded_ ? Spu2MixerImpl::PartProbe{} : full_->take_part_probe(); }
    bool threaded() const { return threaded_; }
    Probe take_probe() {
        const Probe p = probe_;
        probe_ = Probe{};
        return p;
    }
    // Hands the worker the state mixer's time (it renders up to there), then returns what it has rendered so far.
    size_t read_output(int16_t* lr, size_t max_frames) override;

    uint64_t unsafe_events() const { return state_.unsafe_events(); }
    uint64_t fetched() const { return state_.fetched(); }   // reads made exact through the audio side
    const Spu2MixerImpl& state_side() const { return state_; }   // tests / mix_bench
    const Spu2MixerImpl& audio_side() const { return *full_; }   // tests / mix_bench (not while threaded)
    // platform_rwa.cpp, the lagged IOP: the state mixer's b3host_phase marks off when its caller is not the game thread
    void set_phase_marks(bool on) { state_.set_phase_marks(on); }
    uint64_t worker_samples() const { return worker_t_.load(std::memory_order_relaxed); }
    // platform_rwa.cpp B3NATIVE_AUDIO_DEFER=1; not threaded only: the audio side's commands queued instead of applied
    // at once.
    void set_deferred(bool on);
    bool deferred() const { return deferred_; }
    void defer_advance();
    bool drain_one();   // false: nothing queued
    size_t read_audio(int16_t* lr, size_t max_frames) { return full_->read_output(lr, max_frames); }

private:
    enum class Op : uint8_t { Param, Addr, Switch, CoreAttr, Effect, Trans, Advance, Fetch };
    struct Cmd {
        Op op;
        uint64_t t;
        uint16_t entry = 0;
        int channel = 0;
        uint32_t value = 0;   // the value, the address, or the transfer's sound-RAM address
        Spu2EffectAttr fx{};
        std::vector<uint8_t> data;   // a transfer's bytes (none with a null source: n zeros)
        uint32_t n = 0;
        bool null_src = false;   // Fetch: in_sample
        uint8_t* dst = nullptr;  // Fetch: the bytes [value, value + n) as seen by a voice of core `channel`
    };
    static bool fetch_cb(void* ctx, uint64_t s, uint32_t lo, uint32_t n, int core, bool in_sample, uint8_t* dst);
    void init_fetch();
    std::condition_variable cv_;           // the worker's idle wait (a fetch wakes it)
    std::atomic<int> fetch_done_{0};       // 0 pending, 1 answered, 2 refused
    void push(Cmd&& c);
    void apply(Cmd& c);   // a command on the audio side (the worker, or the caller when not threaded)
    bool threaded_ = true;
    uint64_t (*probe_clock_)() = nullptr;
    Probe probe_;
    void worker();
    static bool worker_wake();   // B3_SPU_WORKER_WAKE
    void out_append(const int16_t* src, size_t n);   // under mu_
    void apply_timed(Cmd& c);   // apply with the PL-1 probe (not threaded)
    void drain_all();           // the whole queue
    bool deferred_ = false;
    std::deque<Cmd> dq_;        // the audio side's commands not applied yet (one thread at a time)

    Spu2MixerImpl state_;
    std::unique_ptr<Spu2MixerImpl> full_;
    std::mutex mu_;
    std::deque<Cmd> queue_;   // under mu_
    // rendered frames not read yet (L, R), under mu_: a ring of 2 * out_cap_ values from out_head_ (was a std::deque
    // copied a value at a time; the same values, the oldest dropped when full)
    std::vector<int16_t> out_;
    size_t out_head_ = 0, out_size_ = 0;
    size_t out_cap_;
    uint64_t dropped_ = 0;       // under mu_
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> worker_t_{0};
    std::thread thread_;
};

}  // namespace b3audio

#endif
