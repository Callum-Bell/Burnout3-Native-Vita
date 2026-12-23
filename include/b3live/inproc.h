// The in-process live feed (docs/native-renderer.md §23): the scene hook's per-poll records handed to the native renderer
// inside the game process, with no ring and no second process.
// Producer: the game's thread (scene_capture.cpp's inproc_publish, src/b3replay/inproc.cpp). push() is one malloc, one
// memcpy and a compare-exchange onto a list head the consumer only swaps out whole: the producer never blocks.
// Consumer: the renderer's thread (LiveFeed, src/b3replay/live.cpp). take() swaps the whole list out, in push order.
// Nothing is overwritten (unlike ring.h), so a slow reader loses nothing. A byte cap is a safety net only: over it a
// record is dropped and the producer's next record must be a keyframe (want_key()).
// push()'s malloc is the newlib heap's: a record the heap refuses goes to the fallback allocator set by set_overflow (the
// Vita: a user memblock, b3vita_rec_ovf_alloc; B3NATIVE_FEED_REC_OVF, default 1), else the feed could wait forever for a
// keyframe that never fits. Drops are counted by reason; gap() tells the consumer's lag bound the picture cannot move past
// the gap (inproc.cpp b3r_lag_wait). set_fail (tests: B3NATIVE_FEED_FAIL_AT / _KB) reproduces it. Host memory only.
#ifndef B3LIVE_INPROC_H
#define B3LIVE_INPROC_H

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "b3live/ring.h"   // kDelta / kKeyframe, now_ns
#include "b3live/wake.h"   // the consumer woken at push

namespace b3live {

struct InprocRecord {
    InprocRecord* next;
    std::uint64_t ns;      // producer's steady clock at push
    std::uint64_t sched;   // the host time the input of the tick it shows was latched (b3r_submit_at; 0: none)
    std::uint32_t kind;    // kDelta / kKeyframe
    std::uint32_t size;    // body bytes
    std::uint32_t copy;    // a copy of a record the capture worker decoded itself (the check's)
    std::uint32_t block;   // (push_block): the body's capacity of a block handed over whole (0: a push()'s copy)
    std::uint64_t check;   // (B3_FEED_HANDOVER_CHECK): record_fnv(body, size) | 1 at the hand-over (0: none)
    std::uint32_t ovf;     // 1 = from the fallback allocator (Inproc::set_overflow), freed by its free
    std::uint32_t pad_;
    std::uint8_t* body() { return reinterpret_cast<std::uint8_t*>(this + 1); }
};

// FNV-1a 64 of a record's body (B3_FEED_HANDOVER_CHECK: the producer's bytes against the consumer's), | 1
inline std::uint64_t record_fnv(const std::uint8_t* b, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ULL;
    for (std::size_t k = 0; k < n; ++k) { h ^= b[k]; h *= 0x100000001B3ULL; }
    return h | 1u;
}

class Inproc {
public:
    explicit Inproc(std::uint64_t cap_bytes = 512ull << 20) : cap_(cap_bytes) {}
    Inproc(const Inproc&) = delete;
    Inproc& operator=(const Inproc&) = delete;
    ~Inproc() {
        release(take());
        for (InprocRecord* l : {own_spare_, spare_.exchange(nullptr)})
            while (l) { InprocRecord* n = l->next; std::free(l); l = n; }
    }

    // ---- producer (one thread) ----
    // True when the next record must be a keyframe: none sent yet, a record was dropped, or the consumer asked.
    bool want_key() {
        if (!sent_key_ || drop_pending_) return true;
        return key_request_.exchange(0, std::memory_order_acq_rel) != 0;
    }
    // Queues a copy of the record. False: dropped (over the cap, or no memory); the next record must then be a keyframe.
    bool push(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched = 0) {
        const std::uint64_t nth = polls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (kind != kKeyframe && (!sent_key_ || drop_pending_)) { drop(kDropGap, kind, n); return false; }   // a delta after a gap
        if (queued_.load(std::memory_order_relaxed) + n > cap_ || n > 0xFFFFFFFFull) { drop(kDropCap, kind, n); return false; }
        if (fail_at_ != 0 && nth == fail_at_) { drop(kDropTest, kind, n); return false; }   // test: the gap opened here
        InprocRecord* r = alloc_record(sizeof(InprocRecord) + n, nth);
        if (r == nullptr) { drop(kDropMemory, kind, n); return false; }
        r->ns = now_ns();
        r->sched = sched;
        r->kind = kind;
        r->size = std::uint32_t(n);
        r->copy = 0;
        r->block = 0;
        r->check = 0;
        if (n) std::memcpy(r->body(), body, n);
        queued_.fetch_add(n, std::memory_order_relaxed);
        real_pending_.fetch_add(1, std::memory_order_acq_rel);
        r->next = head_.load(std::memory_order_relaxed);
        while (!head_.compare_exchange_weak(r->next, r, std::memory_order_release, std::memory_order_relaxed)) {}
        records.fetch_add(1, std::memory_order_relaxed);
        if (kind == kKeyframe) {
            keyframes.fetch_add(1, std::memory_order_relaxed);
            sent_key_ = true;
            drop_pending_ = false;
            gap_.store(false, std::memory_order_release);   // the picture can move again
        }
        if (event_wake_on()) wakes().records.notify();
        return true;
    }
    // a copy of a record decoded by the capture worker, queued in order for the decoder's check (not a record of the
    // feed: no keyframe rule, not counted, not in real_pending). False: dropped.
    bool push_copy(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched = 0) {
        if (queued_.load(std::memory_order_relaxed) + n > cap_ || n > 0xFFFFFFFFull) return false;
        InprocRecord* r = alloc_record(sizeof(InprocRecord) + n, 0);
        if (r == nullptr) return false;
        r->ns = now_ns();
        r->sched = sched;
        r->kind = kind;
        r->size = std::uint32_t(n);
        r->copy = 1;
        r->block = 0;
        r->check = 0;
        if (n) std::memcpy(r->body(), body, n);
        queued_.fetch_add(n, std::memory_order_relaxed);
        r->next = head_.load(std::memory_order_relaxed);
        while (!head_.compare_exchange_weak(r->next, r, std::memory_order_release, std::memory_order_relaxed)) {}
        if (event_wake_on()) wakes().records.notify();
        return true;
    }
    // B3NATIVE_FEED_HANDOVER: the producer's own record buffer handed over whole instead of copied: `r` is a block from
    // std::malloc / std::realloc whose body (`n` bytes), r->block (the capacity) and r->check the producer has set. The same
    // rules, counters, order and wake-up as push(). On a drop the block goes back to the producer's spares.
    bool push_block(InprocRecord* r, std::uint32_t kind, std::size_t n, std::uint64_t sched = 0) {
        polls.fetch_add(1, std::memory_order_relaxed);
        r->ovf = 0;   // (the producer's realloc'd buffer)
        if ((kind != kKeyframe && (!sent_key_ || drop_pending_)) || queued_.load(std::memory_order_relaxed) + n > cap_ || n > 0xFFFFFFFFull) {
            drop(kind != kKeyframe && (!sent_key_ || drop_pending_) ? kDropGap : kDropCap, kind, n);
            spare_n_.fetch_add(1, std::memory_order_relaxed);
            r->next = own_spare_;
            own_spare_ = r;
            return false;
        }
        r->ns = now_ns();
        r->sched = sched;
        r->kind = kind;
        r->size = std::uint32_t(n);
        r->copy = 0;
        queued_.fetch_add(n, std::memory_order_relaxed);
        real_pending_.fetch_add(1, std::memory_order_acq_rel);
        r->next = head_.load(std::memory_order_relaxed);
        while (!head_.compare_exchange_weak(r->next, r, std::memory_order_release, std::memory_order_relaxed)) {}
        records.fetch_add(1, std::memory_order_relaxed);
        if (kind == kKeyframe) {
            keyframes.fetch_add(1, std::memory_order_relaxed);
            sent_key_ = true;
            drop_pending_ = false;
            gap_.store(false, std::memory_order_release);   // the picture can move again
        }
        if (event_wake_on()) wakes().records.notify();
        return true;
    }
    // (producer) A block the consumer has released (release_one keeps up to kSpares), for the next record; null: none.
    // Its r->block is its body's capacity.
    InprocRecord* reuse_block() {
        if (own_spare_ == nullptr) own_spare_ = spare_.exchange(nullptr, std::memory_order_acquire);
        InprocRecord* r = own_spare_;
        if (r != nullptr) {
            own_spare_ = r->next;
            spare_n_.fetch_sub(1, std::memory_order_relaxed);
        }
        return r;
    }
    // the records pushed (not copies) whose ticks the consumer has not queued yet (it calls real_done() after each):
    // 0 = every record handed over so far is decoded, so the producer may decode the next one itself
    std::uint64_t real_pending() const { return real_pending_.load(std::memory_order_acquire); }
    void real_done() { real_pending_.fetch_sub(1, std::memory_order_acq_rel); }
    // a record decoded by the producer itself instead of pushed (b3r_submit_direct): counted as a poll and a record
    void count_direct(std::uint32_t kind) {
        polls.fetch_add(1, std::memory_order_relaxed);
        records.fetch_add(1, std::memory_order_relaxed);
        if (kind == kKeyframe) keyframes.fetch_add(1, std::memory_order_relaxed);
    }
    // After the last record (session end).
    void close() {
        closed_.store(1, std::memory_order_release);
        if (event_wake_on()) wakes().records.notify();
    }

    // ---- consumer (one thread) ----
    // Every record pushed so far, oldest first (a singly linked list through next; nullptr: none). Hand each one (or
    // the list) back with release() when done with it.
    InprocRecord* take() {
        InprocRecord* r = head_.exchange(nullptr, std::memory_order_acquire);
        InprocRecord* out = nullptr;
        while (r) { InprocRecord* n = r->next; r->next = out; out = r; r = n; }
        return out;
    }
    void release_one(InprocRecord* r) {
        queued_.fetch_sub(r->size, std::memory_order_relaxed);
        if (r->ovf != 0 && ovf_free_ != nullptr) {   // a record the heap refused, back to its allocator
            ovf_live_.fetch_sub(1, std::memory_order_relaxed);
            ovf_free_(r);
            return;
        }
        // A handed-over block back to the producer (at most kSpares kept, none over kSpareBytes); else freed. A push onto a list
        // only the producer takes whole (exchange): no pop races here.
        if (r->block != 0 && r->block <= kSpareBytes && spare_n_.load(std::memory_order_relaxed) < kSpares) {
            spare_n_.fetch_add(1, std::memory_order_relaxed);
            r->next = spare_.load(std::memory_order_relaxed);
            while (!spare_.compare_exchange_weak(r->next, r, std::memory_order_release, std::memory_order_relaxed)) {}
            return;
        }
        std::free(r);
    }
    void release(InprocRecord* r) { while (r) { InprocRecord* n = r->next; release_one(r); r = n; } }
    // Read closed() before take(): closed and nothing taken means every record has been seen.
    bool closed() const { return closed_.load(std::memory_order_acquire) != 0; }
    void request_key() { key_request_.store(1, std::memory_order_release); }
    std::uint64_t queued_bytes() const { return queued_.load(std::memory_order_relaxed); }

    std::atomic<std::uint64_t> polls{0}, records{0}, keyframes{0}, dropped{0};

    // ---- the heap fallback (see the top) ----
    enum DropWhy : std::uint32_t { kDropGap = 0, kDropCap = 1, kDropMemory = 2, kDropTest = 3, kDropKinds = 4 };
    using OvfAlloc = void* (*)(std::size_t);
    using OvfFree = void (*)(void*);
    // the fallback for a record the heap refuses (malloc null); set before the first push. Null: none.
    void set_overflow(OvfAlloc a, OvfFree f) {
        ovf_alloc_ = a && f ? a : nullptr;
        ovf_free_ = a && f ? f : nullptr;
    }
    bool overflow_set() const { return ovf_alloc_ != nullptr; }
    // tests (B3NATIVE_FEED_FAIL_AT / _KB): the push numbered `at` (1-based, every push counted) dropped (the gap opens
    // there), and from then on the heap refuses every record of `kb` KB or more (the fallback still tried)
    void set_fail(std::uint64_t at, std::uint64_t kb) {
        fail_at_ = at;
        fail_bytes_ = kb << 10;
    }
    // true from a dropped record until a keyframe is queued: the consumer's picture cannot move past the gap's start
    bool gap() const { return gap_.load(std::memory_order_acquire); }
    std::uint64_t dropped_by(DropWhy w) const { return drops_[w].load(std::memory_order_relaxed); }
    std::uint64_t last_drop_bytes() const { return last_drop_bytes_.load(std::memory_order_relaxed); }
    std::uint32_t last_drop_kind() const { return last_drop_kind_.load(std::memory_order_relaxed); }
    std::uint32_t last_drop_why() const { return last_drop_why_.load(std::memory_order_relaxed); }
    std::atomic<std::uint64_t> ovf_records{0}, ovf_bytes{0}, ovf_refused{0}, heap_refused{0};
    std::uint64_t ovf_live() const { return ovf_live_.load(std::memory_order_relaxed); }

private:
    void drop(DropWhy why, std::uint32_t kind, std::size_t n) {
        dropped.fetch_add(1, std::memory_order_relaxed);
        drops_[why].fetch_add(1, std::memory_order_relaxed);
        last_drop_bytes_.store(n, std::memory_order_relaxed);
        last_drop_kind_.store(kind, std::memory_order_relaxed);
        last_drop_why_.store(why, std::memory_order_relaxed);
        drop_pending_ = true;
        gap_.store(true, std::memory_order_release);
    }
    // the record's block: the heap, else the fallback allocator; null: neither (dropped)
    InprocRecord* alloc_record(std::size_t bytes, std::uint64_t nth) {
        const bool refuse = fail_bytes_ != 0 && fail_at_ != 0 && nth > fail_at_ && bytes >= fail_bytes_;   // (tests)
        if (!refuse)
            if (auto* r = static_cast<InprocRecord*>(std::malloc(bytes))) {
                r->ovf = 0;
                return r;
            }
        heap_refused.fetch_add(1, std::memory_order_relaxed);
        if (ovf_alloc_ != nullptr)
            if (auto* r = static_cast<InprocRecord*>(ovf_alloc_(bytes))) {
                r->ovf = 1;
                ovf_records.fetch_add(1, std::memory_order_relaxed);
                ovf_bytes.fetch_add(bytes, std::memory_order_relaxed);
                ovf_live_.fetch_add(1, std::memory_order_relaxed);
                return r;
            }
        if (ovf_alloc_ != nullptr) ovf_refused.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    OvfAlloc ovf_alloc_ = nullptr;
    OvfFree ovf_free_ = nullptr;
    std::uint64_t fail_at_ = 0, fail_bytes_ = 0;
    std::atomic<bool> gap_{false};
    std::atomic<std::uint64_t> drops_[kDropKinds] = {};
    std::atomic<std::uint64_t> last_drop_bytes_{0}, ovf_live_{0};
    std::atomic<std::uint32_t> last_drop_kind_{0}, last_drop_why_{0};

    const std::uint64_t cap_;
    std::atomic<InprocRecord*> head_{nullptr};
    std::atomic<std::uint64_t> queued_{0};
    std::atomic<std::uint64_t> real_pending_{0};
    // Released blocks for the producer (spare_: pushed by the consumer, taken whole into own_spare_; spare_n_ approximate)
    static constexpr int kSpares = 8;
    static constexpr std::uint32_t kSpareBytes = 512u << 10;
    std::atomic<InprocRecord*> spare_{nullptr};
    std::atomic<int> spare_n_{0};
    InprocRecord* own_spare_ = nullptr;   // producer only
    std::atomic<std::uint32_t> closed_{0}, key_request_{0};
    bool sent_key_ = false, drop_pending_ = false;   // producer only
};

// The process's in-process feed (set by b3render.dll's b3r_open before the renderer starts; b3replay --inproc reads it).
inline Inproc*& inproc_instance() {
    static Inproc* p = nullptr;
    return p;
}

}  // namespace b3live

#endif
