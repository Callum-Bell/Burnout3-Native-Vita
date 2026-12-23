// the SPU2 mixer split over two threads; spu2_mixer_split.h.
#include "spu2_mixer_split.h"

#include <chrono>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#endif
#include "b3live/core_mask.h"

namespace b3audio {

Spu2MixerSplit::Spu2MixerSplit(size_t output_frames, bool state_only)
    : full_(std::make_unique<Spu2MixerImpl>(output_frames)), out_(2 * std::max<size_t>(1, output_frames)), out_cap_(output_frames) {
    state_.set_state_only(state_only);
    full_->set_phase_marks(false);   // b3host_phase is the game thread's (the Vita's sampler)
    init_fetch();
    thread_ = std::thread([this] { worker(); });
}

void Spu2MixerSplit::init_fetch() {
    const char* e = std::getenv("B3_SPU_FETCH");
    if (e && *e == '0') return;
    full_->set_ring_writes(true);
    state_.set_fetch(&Spu2MixerSplit::fetch_cb, this);
}

// the state side's read of a full-only area (Spu2MixerImpl::FlagFetch): the audio side renders up to the sample and
// answers. Threaded: queued after every command so far (the worker reaches s in order), the caller waits.
bool Spu2MixerSplit::fetch_cb(void* ctx, uint64_t s, uint32_t lo, uint32_t n, int core, bool in_sample, uint8_t* dst) {
    auto* self = static_cast<Spu2MixerSplit*>(ctx);
    if (!self->threaded_) {
        if (self->deferred_) self->drain_all();   // the audio side's queue first (its writes are all at or before s)
        return self->full_->bytes_seen(s, lo, n, core, in_sample, dst);
    }
    Cmd c{Op::Fetch, s};
    c.value = lo;
    c.n = n;
    c.channel = core;
    c.null_src = in_sample;
    c.dst = dst;
    self->fetch_done_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(self->mu_);
        self->queue_.push_back(std::move(c));
    }
    self->cv_.notify_one();
    int r;
    while ((r = self->fetch_done_.load(std::memory_order_acquire)) == 0) std::this_thread::yield();
    return r == 1;
}

Spu2MixerSplit::Spu2MixerSplit(size_t output_frames, bool state_only, bool audio_fast, bool threaded)
    : full_(std::make_unique<Spu2MixerImpl>(output_frames)), out_(2 * std::max<size_t>(1, output_frames)), out_cap_(output_frames) {
    threaded_ = threaded;
    state_.set_state_only(state_only);
    full_->set_phase_marks(false);
    full_->set_audio_fast(audio_fast);
    init_fetch();
    if (threaded_) thread_ = std::thread([this] { worker(); });
}

Spu2MixerSplit::~Spu2MixerSplit() {
    stop_.store(true);
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
    std::fprintf(stderr, "spu2 split: %llu samples rendered by the worker; %llu unsafe events, %llu exact reads from the audio side; "
                 "%llu output frames dropped\n", static_cast<unsigned long long>(worker_t_.load()),
                 static_cast<unsigned long long>(state_.unsafe_events()), static_cast<unsigned long long>(state_.fetched()),
                 static_cast<unsigned long long>(dropped_));
}

void Spu2MixerSplit::push(Cmd&& c) {
    if (!threaded_) {   // at once, in the caller's thread (the bytes of a transfer are copied once more: rare)
        if (deferred_) {   // later, in order (drain_one / drain_all)
            dq_.push_back(std::move(c));
            return;
        }
        if (probe_clock_) {
            const uint64_t t0 = probe_clock_();
            apply(c);
            probe_.audio_ns += probe_clock_() - t0;
            ++probe_.audio_calls;
            return;
        }
        apply(c);
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    queue_.push_back(std::move(c));
}

void Spu2MixerSplit::apply(Cmd& c) {
    Spu2MixerImpl& m = *full_;
    uint32_t irq = 0;
    switch (c.op) {
    case Op::Param: m.set_param(c.t, c.entry, static_cast<uint16_t>(c.value)); break;
    case Op::Addr: m.set_addr(c.t, c.entry, c.value); break;
    case Op::Switch: m.set_switch(c.t, c.entry, c.value); break;
    case Op::CoreAttr: m.set_core_attr(c.t, c.entry, static_cast<uint16_t>(c.value)); break;
    case Op::Effect: m.set_effect_attr(c.t, c.channel, c.fx); break;
    case Op::Trans: m.voice_trans(c.t, c.channel, c.value, c.null_src ? nullptr : c.data.data(), c.n); break;
    case Op::Advance: m.run(c.t, &irq); while (m.time() < c.t) m.run(c.t, &irq); break;
    case Op::Fetch: fetch_done_.store(m.bytes_seen(c.t, c.value, c.n, c.channel, c.null_src, c.dst) ? 1 : 2, std::memory_order_release); break;
    }
}

void Spu2MixerSplit::set_param(uint64_t t, uint16_t entry, uint16_t value) {
    state_.set_param(t, entry, value);
    Cmd c{Op::Param, t};
    c.entry = entry;
    c.value = value;
    push(std::move(c));
}
void Spu2MixerSplit::set_addr(uint64_t t, uint16_t entry, uint32_t addr) {
    state_.set_addr(t, entry, addr);
    Cmd c{Op::Addr, t};
    c.entry = entry;
    c.value = addr;
    push(std::move(c));
}
void Spu2MixerSplit::set_switch(uint64_t t, uint16_t entry, uint32_t value) {
    state_.set_switch(t, entry, value);
    Cmd c{Op::Switch, t};
    c.entry = entry;
    c.value = value;
    push(std::move(c));
}
void Spu2MixerSplit::set_core_attr(uint64_t t, uint16_t entry, uint16_t value) {
    state_.set_core_attr(t, entry, value);
    Cmd c{Op::CoreAttr, t};
    c.entry = entry;
    c.value = value;
    push(std::move(c));
}
void Spu2MixerSplit::set_effect_attr(uint64_t t, int core, const Spu2EffectAttr& a) {
    state_.set_effect_attr(t, core, a);
    Cmd c{Op::Effect, t};
    c.channel = core;
    c.fx = a;
    push(std::move(c));
}
void Spu2MixerSplit::voice_trans(uint64_t t, int channel, uint32_t spu_addr, const uint8_t* src, uint32_t n) {
    state_.voice_trans(t, channel, spu_addr, src, n);
    Cmd c{Op::Trans, t};
    c.channel = channel;
    c.value = spu_addr;
    c.n = n;
    c.null_src = src == nullptr;
    if (src && n) c.data.assign(src, src + n);
    push(std::move(c));
}

void Spu2MixerSplit::apply_timed(Cmd& c) {
    if (!probe_clock_) {
        apply(c);
        return;
    }
    const uint64_t t0 = probe_clock_();
    apply(c);
    probe_.audio_ns += probe_clock_() - t0;
    ++probe_.audio_calls;
}

void Spu2MixerSplit::drain_all() {
    while (!dq_.empty()) {
        Cmd c = std::move(dq_.front());
        dq_.pop_front();
        apply_timed(c);
    }
    worker_t_.store(full_->time(), std::memory_order_relaxed);
}

void Spu2MixerSplit::set_deferred(bool on) {
    if (threaded_) return;
    if (!on) drain_all();
    deferred_ = on;
}

void Spu2MixerSplit::defer_advance() {   // the interval's end (as read_output's advance, not applied yet)
    Cmd c{Op::Advance, state_.time()};
    if (!deferred_) {
        apply_timed(c);
        return;
    }
    dq_.push_back(std::move(c));
}

bool Spu2MixerSplit::drain_one() {   // up to and including the next advance
    if (dq_.empty()) return false;
    while (!dq_.empty()) {
        Cmd c = std::move(dq_.front());
        dq_.pop_front();
        apply_timed(c);
        if (c.op == Op::Advance) break;
    }
    worker_t_.store(full_->time(), std::memory_order_relaxed);
    return true;
}

size_t Spu2MixerSplit::read_output(int16_t* lr, size_t max_frames) {
    if (!threaded_) {   // the audio side up to the state side's time, its frames straight out
        if (deferred_) drain_all();   // what was queued first (the same order)
        Cmd c{Op::Advance, state_.time()};
        const uint64_t t0 = probe_clock_ ? probe_clock_() : 0;
        apply(c);
        if (probe_clock_) {
            probe_.audio_ns += probe_clock_() - t0;
            ++probe_.audio_calls;
        }
        worker_t_.store(full_->time(), std::memory_order_relaxed);
        return full_->read_output(lr, max_frames);
    }
    Cmd c{Op::Advance, state_.time()};
    size_t n;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(std::move(c));
        n = std::min(max_frames, out_size_ / 2);
        const size_t cap = out_.size(), m = 2 * n, first = std::min(m, cap - out_head_);
        std::memcpy(lr, out_.data() + out_head_, first * sizeof(int16_t));
        std::memcpy(lr + first, out_.data(), (m - first) * sizeof(int16_t));
        out_head_ = (out_head_ + m) % cap;
        out_size_ -= m;
    }
    if (worker_wake()) cv_.notify_one();   // the worker goes on at the advance (the commands before it are queued)
    return n;
}

// B3_SPU_WORKER_WAKE, default 1: the worker (B3NATIVE_AUDIOFAST=2) sleeps until an advance (read_output) or a fetch
// wakes it, 50 ms at most, instead of looking every 1 ms (~1,000 wake-ups a second).
bool Spu2MixerSplit::worker_wake() {
    static const bool on = [] { const char* e = std::getenv("B3_SPU_WORKER_WAKE"); return !(e && *e == '0'); }();
    return on;
}

// as the deque's insert at the end followed by "keep the newest 2 * out_cap_ values": the values that would be erased
// from the front are dropped first (then the start of the new ones), the rest copied in
void Spu2MixerSplit::out_append(const int16_t* src, size_t n) {
    const size_t cap = out_.size();
    const size_t drop = out_size_ + n > cap ? out_size_ + n - cap : 0;
    if (drop >= out_size_) {
        src += drop - out_size_;
        n -= drop - out_size_;
        out_head_ = 0;
        out_size_ = 0;
    } else {
        out_head_ = (out_head_ + drop) % cap;
        out_size_ -= drop;
    }
    dropped_ += drop / 2;
    const size_t at = (out_head_ + out_size_) % cap, first = std::min(n, cap - at);
    std::memcpy(out_.data() + at, src, first * sizeof(int16_t));
    std::memcpy(out_.data(), src + first, (n - first) * sizeof(int16_t));
    out_size_ += n;
}

void Spu2MixerSplit::worker() {
#if defined(__vita__)
    // B3_SPU_WORKER_CORE=<0..2>: the worker on that user core alone (with B3VITA_PIN, off the game thread's core).
    if (const char* e = std::getenv("B3_SPU_WORKER_CORE"); e && *e >= '0' && *e <= '3') {
        unsigned mask = b3live::core_spec(e, "").mask;
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
            if (alt) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt));
        }
    }
    if (const char* e = std::getenv("B3_SPU_WORKER_PRIO_AT"); e && *e) {
        const int p = std::atoi(e);
        if (p >= 64 && p <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, p);
    }
    std::printf("[b3native] spu2 split worker (WP-A2): priority %d, wake %d\n", sceKernelGetThreadCurrentPriority(), int(worker_wake()));
    std::fflush(stdout);
    b3live::thread_label("spu2");   // the meter's thread map
#endif
    std::deque<Cmd> batch;
    std::vector<int16_t> buf(2 * 2048);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            batch.swap(queue_);
        }
        if (batch.empty()) {
            if (stop_.load()) break;
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(worker_wake() ? 50 : 1), [this] { return !queue_.empty() || stop_.load(); });
            continue;
        }
        for (Cmd& c : batch) {
            Spu2MixerImpl& m = *full_;
            apply(c);
            worker_t_.store(m.time(), std::memory_order_relaxed);
            // the frames rendered so far go out after each command (a transfer of sound RAM can be followed by seconds)
            for (size_t n; (n = m.read_output(buf.data(), 2048)) > 0;) {
                std::lock_guard<std::mutex> lk(mu_);
                out_append(buf.data(), 2 * n);   // nobody reads (headless): keeps the newest
            }
        }
        batch.clear();
    }
}

}  // namespace b3audio
