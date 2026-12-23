// Upload jobs: the device's in-place writes (update_vertex_buffer / update_index_buffer / update_texture) as jobs, queued now
// and run by the render thread at the top of its next device call that draws or touches resources (draw_frame,
// draw_frame_spans, draw_views, draw_offscreen, create_* / update_* / clear_resources), in the order queued. A job writes the
// same bytes into the same buffer as the direct call would at that point (exact).
// Any thread may queue (the queue is locked). The GXM device (Vita) runs them; a device without a queue (the PC's) runs each
// call at once on the calling thread. B3VITA_GXM_UPQ=0: the GXM device runs them at once too.
// Rules for the caller:
//  - `id` must already name a buffer / texture when queued from a thread other than the render thread. A job keeps the id
//    (a buffer too small is made again under the same id). Queued with kNone from the render thread (or before the first
//    frame), the call runs at once (the queue first) and sets `id`; from another thread: refused (false, nothing written).
//  - kCopy (default): the bytes are copied into the queue now. kBorrow: only the pointer is kept; the source must stay
//    unchanged until the job has run (the render thread's next draw call or flush()).
//  - flush(dev): run what is queued now (render thread only).
#pragma once

#include "b3gfx/b3gfx.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace b3gfx::upload {

enum class Mode : std::uint8_t { kCopy, kBorrow };
enum class Kind : std::uint8_t { kVertex, kIndex, kTexture };

struct Job {
    Kind kind = Kind::kVertex;
    bool borrowed = false;
    std::uint32_t id = kNone;
    std::size_t count = 0;            // vertices / indices (Kind::kTexture: unused)
    int w = 0, h = 0;                 // Kind::kTexture
    std::size_t at = 0, bytes = 0;    // kCopy: the payload's place in the queue's bytes
    const void* src = nullptr;        // kBorrow: the caller's bytes
};

// The queue a device owns (the GXM device). Producers: push(); the render thread: take() then the jobs run, release().
class Queue {
public:
    // true: queued
    bool push(Kind k, std::uint32_t id, const void* data, std::size_t bytes, std::size_t count, int w, int h, Mode m) {
        std::lock_guard<std::mutex> lk(mu_);
        Job j;
        j.kind = k;
        j.id = id;
        j.count = count;
        j.w = w;
        j.h = h;
        j.bytes = bytes;
        if (m == Mode::kBorrow) {
            j.borrowed = true;
            j.src = data;
        } else {
            j.at = (fill_.size() + 15) & ~std::size_t(15);
            fill_.resize(j.at + bytes);
            if (bytes) std::memcpy(fill_.data() + j.at, data, bytes);
        }
        jobs_.push_back(j);
        n_.store(unsigned(jobs_.size()), std::memory_order_release);
        ++queued_;
        queued_bytes_ += bytes;
        return true;
    }
    // the render thread: the queued jobs moved out (empty: nothing to run); their payload through payload()
    bool take() {
        if (n_.load(std::memory_order_acquire) == 0) return false;   // (no lock when nothing is queued)
        std::lock_guard<std::mutex> lk(mu_);
        if (jobs_.empty()) return false;
        n_.store(0, std::memory_order_release);
        run_jobs_.swap(jobs_);
        run_bytes_.swap(fill_);
        jobs_.clear();
        fill_.clear();
        return true;
    }
    const std::vector<Job>& running() const { return run_jobs_; }
    const void* payload(const Job& j) const { return j.borrowed ? j.src : static_cast<const void*>(run_bytes_.data() + j.at); }
    void release() {
        run_jobs_.clear();   // (capacity kept)
        run_bytes_.clear();
    }
    bool empty() const { return n_.load(std::memory_order_acquire) == 0; }
    std::uint64_t queued() const { return queued_; }
    std::uint64_t queued_bytes() const { return queued_bytes_; }

private:
    std::mutex mu_;
    std::atomic<unsigned> n_{0};   // jobs queued (read without the lock)
    std::vector<Job> jobs_, run_jobs_;
    std::vector<std::uint8_t> fill_, run_bytes_;
    std::uint64_t queued_ = 0, queued_bytes_ = 0;
};

// The device that has a queue (set by the GXM device while it lives) and its hooks.
struct Hooks {
    const Device* dev = nullptr;
    Queue* q = nullptr;
    void* self = nullptr;
    // true: the caller may run a call at once here (the render thread, or no frame drawn yet)
    bool (*here)(void* self) = nullptr;
    void (*run)(void* self) = nullptr;   // the queue run now (render thread)
};
inline Hooks g_hooks;

inline Queue* queue_of(const Device& dev) { return g_hooks.dev == &dev ? g_hooks.q : nullptr; }

// Queue the device call (or make it now: see the rules above). false: refused (kNone from another thread).
inline bool vertex(Device& dev, BufferId& id, const Vertex* v, std::size_t count, Mode m = Mode::kCopy) {
    Queue* q = queue_of(dev);
    if (!q || id == kNone) {
        if (q && !g_hooks.here(g_hooks.self)) return false;
        if (q) g_hooks.run(g_hooks.self);
        dev.update_vertex_buffer(id, v, count);
        return true;
    }
    return q->push(Kind::kVertex, id, v, count * sizeof(Vertex), count, 0, 0, m);
}
inline bool index(Device& dev, BufferId& id, const std::uint32_t* idx, std::size_t count, Mode m = Mode::kCopy) {
    Queue* q = queue_of(dev);
    if (!q || id == kNone) {
        if (q && !g_hooks.here(g_hooks.self)) return false;
        if (q) g_hooks.run(g_hooks.self);
        dev.update_index_buffer(id, idx, count);
        return true;
    }
    return q->push(Kind::kIndex, id, idx, count * 4, count, 0, 0, m);
}
inline bool texture(Device& dev, TextureId& id, int w, int h, const std::uint8_t* rgba, Mode m = Mode::kCopy) {
    if (w <= 0 || h <= 0 || !rgba) return true;   // (update_texture ignores these)
    Queue* q = queue_of(dev);
    if (!q || id == kNone) {
        if (q && !g_hooks.here(g_hooks.self)) return false;
        if (q) g_hooks.run(g_hooks.self);
        dev.update_texture(id, w, h, rgba);
        return true;
    }
    return q->push(Kind::kTexture, id, rgba, std::size_t(w) * std::size_t(h) * 4, 0, w, h, m);
}
// run what is queued now (render thread only; nothing on a device without a queue)
inline void flush(Device& dev) {
    if (queue_of(dev)) g_hooks.run(g_hooks.self);
}

}  // namespace b3gfx::upload
