// the two-stage render pipeline. B3NATIVE_RENDER_PIPE=1 (default 0; the GXM device only: draw_frame from a thread of
// its own).
//    vectors are the loop's: reused at once), then handed to the submitter once it is done with the frame before (the
//    one wait: at most one frame in flight). Returns the last finished frame's result (w, h, shown).
//    and release_buffer / release_texture: jobs, their bytes copied now
//    the frame they were made for (the top of its draw_frame: after the frame before was recorded).
//    offscreen draws, pictures, settings, stats reads ...): "synced": waits until the submitter is idle, runs the jobs
//    queued so far, then calls the device on this thread. So the device sees every call in the loop's own order, one
//    thread at a time: the same bytes in the same buffers before each frame's recording.
#ifndef B3REPLAY_RENDERPIPE_H
#define B3REPLAY_RENDERPIPE_H

#include "b3gfx/b3gfx.h"
#include "b3gfx/rmark.h"        // the marker sampler's follow hook (B3VITA_RPROF_SUB)
#include "b3live/core_mask.h"
#include "b3live/longframe.h"   // the synced calls' waits in the LONG-1 split (B3VITA_LONGFRAME_SPLIT)
#include "b3live/sync_tag.h"    // the synced calls by caller (B3NATIVE_RENDER_PIPE_SYNC_TAG)
#include "b3live/substamp.h"    // the slot's run_jobs start for the flip log (B3VITA_GXM_SUBSTAMP)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
extern "C" __attribute__((weak)) void b3vita_thread_label(const char* label);   // vita_main.cpp (the meter's thread map)
#endif

namespace b3replay {

struct PipeConfig {
    bool on = false;            // B3NATIVE_RENDER_PIPE=1
    bool any_device = false;    // pipelined on any device (the harness's fake device)
    unsigned sub_mask = 0;      // B3NATIVE_RENDER_PIPE_CORE (SCE_KERNEL_CPU_MASK_USER_n bits; 0: no pin)
    unsigned list_mask = 0;     // B3NATIVE_RENDER_PIPE_LIST_CORE (0: the loop thread's mask unchanged)
    int prio_add = -1;          // B3NATIVE_RENDER_PIPE_PRIO (+1 delivered 34.7 fps, +0 41.8, -1 44.7: default -1)
    int check = 0;              // B3NATIVE_RENDER_PIPE_CHECK
    int log_every = 300;        // B3NATIVE_RENDER_PIPE_LOG (pipelined frames a line; 0: none)
    // B3NATIVE_RENDER_PIPE_PACE=1, default 0: PACE-1's per-frame calls without a sync.
    bool pace = false;
    // B3_PIPE_HEAD_CHECK=1, default 0; only with B3NATIVE_PIPE_HEAD_LEND 1, view.h head_lend: each head lent by pointer
    // compared byte for byte with a copy taken when its generation was first handed
    int head_check = 0;
    // B3NATIVE_RENDER_PIPE_DEPTH=2, default 1: frames handed and not finished at most
    int depth = 1;
    static PipeConfig from_env() {
        PipeConfig c;
        const char* e = std::getenv("B3NATIVE_RENDER_PIPE");
        // frame compares identical, RAM hashes equal: on by default, cores 2+3
        c.on = !(e && *e == '0');
        c.sub_mask = b3live::core_spec(std::getenv("B3NATIVE_RENDER_PIPE_CORE"), "23").mask;
        if (const char* l = std::getenv("B3NATIVE_RENDER_PIPE_LIST_CORE"); l && *l) c.list_mask = b3live::core_spec(l, "").mask;
        if (const char* p = std::getenv("B3NATIVE_RENDER_PIPE_PRIO"); p && *p) c.prio_add = std::atoi(p);
        if (const char* k = std::getenv("B3NATIVE_RENDER_PIPE_CHECK"); k && *k) c.check = std::max(0, std::atoi(k));
        if (const char* g = std::getenv("B3NATIVE_RENDER_PIPE_LOG"); g && *g) c.log_every = std::max(0, std::atoi(g));
        if (const char* q = std::getenv("B3NATIVE_RENDER_PIPE_PACE"); q && *q) c.pace = *q != '0';
        if (const char* hc = std::getenv("B3_PIPE_HEAD_CHECK"); hc && *hc) c.head_check = std::max(0, std::atoi(hc));
        if (const char* dp = std::getenv("B3NATIVE_RENDER_PIPE_DEPTH"); dp && *dp) c.depth = std::clamp(std::atoi(dp), 1, 2);
        return c;
    }
};

// A span of draw items copied byte for byte (one memcpy, the padding too: a later span of the same bytes compares equal
// with memcmp), each item's CarParams reference taken once more (the copy's destructor gives it back).
#if defined(__vita__)
static_assert(sizeof(b3gfx::DrawItem) == 212, "DrawItem changed: check RawItems (renderpipe.h) copies it right (only car_ may be non-trivial)");
#endif
class RawItems {
public:
    RawItems() = default;
    RawItems(const RawItems&) = delete;
    RawItems& operator=(const RawItems&) = delete;
    ~RawItems() {
        clear();
        ::operator delete(p_);
    }
    const b3gfx::DrawItem* data() const { return reinterpret_cast<const b3gfx::DrawItem*>(p_); }
    std::size_t size() const { return n_; }
    void clear() {
        b3gfx::DrawItem* d = reinterpret_cast<b3gfx::DrawItem*>(p_);
        for (std::size_t i = 0; i < n_; ++i) d[i].~DrawItem();
        n_ = 0;
    }
    void assign(const b3gfx::DrawItem* src, std::size_t n) {
        clear();
        if (n > cap_) {
            ::operator delete(p_);
            p_ = static_cast<unsigned char*>(::operator new(n * sizeof(b3gfx::DrawItem)));
            cap_ = n;
        }
        if (n) std::memcpy(p_, static_cast<const void*>(src), n * sizeof(b3gfx::DrawItem));
        for (std::size_t i = 0; i < n; ++i)
            if (src[i].car_) {   // (the bytes now name the same CarParams: its count raised once, given back by ~DrawItem)
                alignas(std::shared_ptr<b3gfx::CarParams>) unsigned char hold[sizeof(std::shared_ptr<b3gfx::CarParams>)];
                new (hold) std::shared_ptr<b3gfx::CarParams>(src[i].car_);   // (never destroyed: the copy owns this count)
            }
        n_ = n;
    }
    bool same(const b3gfx::DrawItem* src, std::size_t n) const {
        return n == n_ && n && std::memcmp(p_, static_cast<const void*>(src), n * sizeof(b3gfx::DrawItem)) == 0;
    }
private:
    unsigned char* p_ = nullptr;
    std::size_t n_ = 0, cap_ = 0;
};

class PipeDevice final : public b3gfx::Device {
public:
    using BufferId = b3gfx::BufferId;
    using TextureId = b3gfx::TextureId;
    using DrawItem = b3gfx::DrawItem;
    using FrameParams = b3gfx::FrameParams;

    // true: the loop's device goes behind a PipeDevice (B3NATIVE_RENDER_PIPE=1 and a device whose draw_frame may run on
    // another thread than its creator's: the GXM device; SDL's swapchain must stay on the window's thread)
    static bool wanted(const b3gfx::Device& d, const PipeConfig& c) {
        return c.on && (c.any_device || std::strcmp(d.driver_name(), "gxm") == 0);
    }

    PipeDevice(std::unique_ptr<b3gfx::Device> real, const PipeConfig& c) : real_(std::move(real)), cfg_(c) {
        builder_id_ = std::this_thread::get_id();
        // the ring (3 only at depth 2), made before the submitter starts
        depth_ = std::clamp(cfg_.depth, 1, 2);
        nslots_ = depth_ + 1;
        slots_.reset(new Slot[std::size_t(nslots_)]);
#if defined(__vita__)
        base_prio_ = sceKernelGetThreadCurrentPriority();
        builder_thid_ = sceKernelGetThreadId();
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, std::size_t{1} << 20);   // (as the main thread's: draw_frame's self-tests, offscreen draws)
        joinable_ = pthread_create(&th_, &a, [](void* p) -> void* { static_cast<PipeDevice*>(p)->run(); return nullptr; }, this) == 0;
        pthread_attr_destroy(&a);
#else
        th_ = std::thread([this] { run(); });
        joinable_ = true;
#endif
        std::printf("[b3live] RES-P pipe (B3NATIVE_RENDER_PIPE 1): the submitter thread %s; pipelined while the race is drawn "
                    "(60 mode, full frames); check every %d frames\n", joinable_ ? "started" : "NOT started (direct calls)", cfg_.check);
        std::printf("[b3live] DT-RG E1 pipe depth %d (B3NATIVE_RENDER_PIPE_DEPTH, default 1): %d slots, at most %d frame%s handed and not "
                    "finished; the device's frames in flight %d%s\n", depth_, nslots_, depth_, depth_ > 1 ? "s" : "", real_->frames_in_flight(),
                    depth_ > 1 && cfg_.check > 0 ? "; check frames drain the pipe first (A on the idle device)" : "");
        std::fflush(stdout);
    }
    ~PipeDevice() override {
        set_active(false);
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (joinable_) {
#if defined(__vita__)
            pthread_join(th_, nullptr);
#else
            th_.join();
#endif
        }
    }
    PipeDevice(const PipeDevice&) = delete;
    PipeDevice& operator=(const PipeDevice&) = delete;

    b3gfx::Device& real() { return *real_; }
    // (copies cost 2.4 ms a frame): the loop lends its own item list for the next pipelined draw whose own span is this
    // vector's
    void lend_items(std::vector<DrawItem>* v) { lent_ = v; }
    // B3NATIVE_PIPE_HEAD_LEND=1, default 0; view.h head_lend: the loop lends the kept static part (the head) of the
    // next pipelined draw by pointer
    void lend_head(const std::shared_ptr<std::vector<DrawItem>>* h, std::uint64_t gen) {
        lent_head_ = h;
        lent_gen_ = gen;
    }
    bool active() const { return active_; }
    // live.cpp B3NATIVE_STATIC_ARM_IDLE: the loop thread, before its hand-off: whether the hand-off would wait (frames
    // in the pipe >= its depth) and, if so, about how long
    bool handoff_waits() {
        std::lock_guard<std::mutex> l(mu_);
        return active_ && q_ >= depth_;
    }
    std::uint64_t rec_left_ns(std::uint64_t now) const {
        const std::uint64_t e = rec_ema_ns_.load(std::memory_order_relaxed), t0 = rec_t0_.load(std::memory_order_relaxed);
        if (t0 == 0 || now < t0) return e;
        return now - t0 >= e ? 0 : e - (now - t0);
    }
    // live.cpp's LAP lines: the display's frames shown as the submitter last published them (no sync)
    std::uint64_t shown_count() const { return pub_shown_.load(std::memory_order_relaxed); }

    // The loop thread, at the top of a pass: pipelined from here (on) or direct (off: the submitter drained first).
    void set_active(bool on) {
        on = on && joinable_;
        if (on == active_) return;
        if (!on) {
            sync("set_active");
            active_ = false;
            restore_list_mask();
            for (int i = 0; i < nslots_; ++i) slots_[i].lhead.reset();   // lent heads back to the View's pool (none when off)
            lent_head_ = nullptr;
            return;
        }
        sync("set_active");
        active_ = true;
        rp_pred_ = real_->reproj_ready();   // (the device idle: what it holds now)
        if (rp_pred_) pub_rp_kept_.store(1, std::memory_order_release);
#if defined(__vita__)
        {   // the submitter's priority from the loop thread's own now
            const int lp = sceKernelGetThreadCurrentPriority(), want = lp + cfg_.prio_add, th = sub_thid_.load();
            if (th > 0 && want >= 64 && want <= 191 && sceKernelChangeThreadPriority(th, want) >= 0) sub_prio_ = want;
            base_prio_ = lp;
        }
#endif
        st_.last_handoff = 0;   // (no period across the inactive frames)
        st_.wall0 = 0;   // (the delivered rate from the first window's end on: the display's count is stale until then)
        apply_list_mask();
        if (!first_line_) {
            first_line_ = true;
            char sc[16], lc[16];
            std::printf("[b3live] RES-P pipe active: submitter core %s priority %d (the loop thread's %d), list (loop) thread core %s\n",
                        b3live::core_text(sub_mask_set_, sc), sub_prio_, base_prio_, cfg_.list_mask ? b3live::core_text(cfg_.list_mask, lc) : "unchanged");
            std::fflush(stdout);
        }
    }

    // ---------------------------------------------------------------- pipelined: the frame
    bool draw_frame(const FrameParams& fp, const std::vector<DrawItem>& items, int* w = nullptr, int* h = nullptr) override {
        if (!pipelined(fp)) {
            sync("draw_frame");
            const bool ok = real_->draw_frame(fp, items, w, h);
            note_direct(ok, w, h);
            after_direct(&fp);
            return ok;
        }
        return hand_off(fp, nullptr, 0, items.data(), items.size(), false, w, h);
    }
    bool draw_frame_spans(const FrameParams& fp, const DrawItem* a, std::size_t na, const DrawItem* b, std::size_t nb,
                          int* w = nullptr, int* h = nullptr) override {
        if (!pipelined(fp)) {
            sync("draw_frame");
            const bool ok = real_->draw_frame_spans(fp, a, na, b, nb, w, h);
            note_direct(ok, w, h);
            after_direct(&fp);
            return ok;
        }
        return hand_off(fp, a, na, b, nb, true, w, h);
    }

    // ---------------------------------------------------------------- deferred: in-place uploads, releases
    void update_vertex_buffer(BufferId& id, const b3gfx::Vertex* v, std::size_t count) override {
        if (defer_buf(id)) return push(Job::kVertex, id, v, count * sizeof(b3gfx::Vertex), count, 0, 0);
        sync("update_vertex_buffer");
        real_->update_vertex_buffer(id, v, count);
        saw_buf(id);
    }
    void update_index_buffer(BufferId& id, const std::uint32_t* idx, std::size_t count) override {
        if (defer_buf(id)) return push(Job::kIndex, id, idx, count * 4, count, 0, 0);
        sync("update_index_buffer");
        real_->update_index_buffer(id, idx, count);
        saw_buf(id);
    }
    // b3gfx.h update_vertex_gather, B3NATIVE_POPCORN_DIRECT: only where update_*_buffer would be a job (piped, the loop
    // thread, an id the device has made)
    bool update_vertex_gather(BufferId& id, const b3gfx::Device::GatherSpan* spans, int n, const void** wrote) override {
        if (!defer_buf(id)) return false;
        push_gather(Job::kVertex, id, spans, n, sizeof(b3gfx::Vertex), wrote);
        return true;
    }
    bool update_index_gather(BufferId& id, const b3gfx::Device::GatherSpan* spans, int n, const void** wrote) override {
        if (!defer_buf(id)) return false;
        push_gather(Job::kIndex, id, spans, n, sizeof(std::uint32_t), wrote);
        return true;
    }
    void update_texture(TextureId& id, int w, int h, const std::uint8_t* rgba) override {
        if (w <= 0 || h <= 0 || !rgba) return;   // (the device ignores these)
        if (defer_tex(id)) return push(Job::kTexture, id, rgba, std::size_t(w) * std::size_t(h) * 4, 0, w, h);
        sync("update_texture");
        real_->update_texture(id, w, h, rgba);
        saw_tex(id);
    }
    void release_buffer(BufferId id) override {
        if (active_ && on_builder()) return push(Job::kReleaseBuffer, id, nullptr, 0, 0, 0, 0);
        sync("release_buffer");
        real_->release_buffer(id);
    }
    void release_texture(TextureId id) override {
        if (active_ && on_builder()) return push(Job::kReleaseTexture, id, nullptr, 0, 0, 0, 0);
        sync("release_texture");
        real_->release_texture(id);
    }

    // ---------------------------------------------------------------- direct: configuration reads
    const char* driver_name() const override { return real_->driver_name(); }
    void* sdl_gpu_device() const override { return real_->sdl_gpu_device(); }
    int msaa() const override { return real_->msaa(); }
    const char* present_mode_name() const override { return real_->present_mode_name(); }
    int frames_in_flight() const override { return real_->frames_in_flight(); }
    bool supports_bc() const override { return real_->supports_bc(); }
    double device_local_mb() const override { return real_->device_local_mb(); }
    int gpu_kind() const override { return real_->gpu_kind(); }
    bool popcorn_gpu_ok() const override { return real_->popcorn_gpu_ok(); }   // CRASH60 WP-A (when not forwarded, the pipe said no)
    PreparedTex prepare_texture(const std::vector<b3gfx::TextureLevel>& levels) const override { return real_->prepare_texture(levels); }   // (CPU only: made ahead on workers)
    unsigned resource_epoch() const override { return real_->resource_epoch(); }   // (changes only in clear_resources: synced, this thread)
    bool hd_shown() const override { return real_->hd_shown(); }                    // (changes only in set_hd_shown: synced)
    HdOriginals hd_originals() const override { return real_->hd_originals(); }
    std::vector<int> overlay_keys() const override { return real_->overlay_keys(); }
    void wait_swapchain() override {   // (the GXM device's is empty; pipelined the submitter's draw_frame waits for the display)
        if (active_) return;
        real_->wait_swapchain();
    }

    // ---------------------------------------------------------------- synced: everything else
    bool set_present(b3gfx::PresentMode m) override { sync("set_present"); return real_->set_present(m); }
    BufferId create_vertex_buffer(const b3gfx::Vertex* v, std::size_t count) override { sync("create_vertex_buffer"); const BufferId id = real_->create_vertex_buffer(v, count); saw_buf(id); return id; }
    BufferId create_index_buffer(const std::uint32_t* idx, std::size_t count) override { sync("create_index_buffer"); const BufferId id = real_->create_index_buffer(idx, count); saw_buf(id); return id; }
    TextureId create_texture(const std::vector<b3gfx::TextureLevel>& levels) override { sync("create_texture"); const TextureId id = real_->create_texture(levels); saw_tex(id); return id; }
    TextureId create_prepared(const PreparedTex& p) override { sync("create_prepared"); const TextureId id = real_->create_prepared(p); saw_tex(id); return id; }
    // b3gfx.h create_prepared_queued; View B3NATIVE_HUD_TEX_RACE: piped on the loop thread, the device half is a job of
    // the frame being built
    TextureId create_prepared_queued(const PreparedTex& p) override {
        if (!p || !active_ || !on_builder() || tq_off_.load(std::memory_order_acquire)) return create_prepared(p);
        if (tex_next_ == b3gfx::kNone) {
            sync("create_prepared (queued: next id)");
            const std::uint32_t n = real_->texture_count();
            if (n == b3gfx::kNone) {   // (a device without dense ids: made now, as create_prepared)
                const TextureId id = real_->create_prepared(p);
                saw_tex(id);
                return id;
            }
            tex_next_ = n;
            ++tq_learned_;
        }
        const TextureId id = tex_next_++;
        Job j;
        j.kind = Job::kCreatePrepared;
        j.id = id;
        j.at = pending_.preps.size();
        pending_.preps.push_back(p);
        pending_.jobs.push_back(j);
        ++st_.jobs;
        ++tq_queued_;
        saw_tex(id);
        return id;
    }
    bool resource_digest(std::uint64_t& digest, std::size_t& textures, std::size_t& buffers) override { sync("resource_digest"); return real_->resource_digest(digest, textures, buffers); }
    void update_texture_ref(TextureId& id, int w, int h, const std::uint8_t* rgba, std::shared_ptr<const void> keep, std::uint8_t amin) override {
        sync("update_texture_ref");
        real_->update_texture_ref(id, w, h, rgba, std::move(keep), amin);
        saw_tex(id);
    }
    void update_texture_yuv(TextureId& id, int w, int h, const std::uint8_t* planes, std::shared_ptr<const void> keep) override {
        sync("update_texture_yuv");
        real_->update_texture_yuv(id, w, h, planes, std::move(keep));
        saw_tex(id);
    }
    void clear_resources() override {
        sync("clear_resources");
        real_->clear_resources();
        buf_hw_ = tex_hw_ = 0;   // (every id gone: known again from the creates)
    }
    bool replay_ready(std::uint64_t tick) const override {
        if (piped_here())
            return rr_have_ && rr_tick_ == tick && rr_since_ <= 2 && pub_rr_streak_.load(std::memory_order_acquire) >= kRrStreak;
        sync("replay_ready");
        return real_->replay_ready(tick);
    }
    bool draw_offscreen(int w, int h, const FrameParams& fp, const std::vector<DrawItem>& items, std::vector<std::uint8_t>& rgba) override {
        sync("draw_offscreen");
        return real_->draw_offscreen(w, h, fp, items, rgba);
    }
    bool draw_picture(int w, int h, const FrameParams& fp, const std::vector<DrawItem>& items, std::vector<std::uint8_t>& rgba) override {
        sync("draw_picture");
        return real_->draw_picture(w, h, fp, items, rgba);
    }
    int picture_begin(int w, int h, const FrameParams& fp, const std::vector<DrawItem>& items) override { sync("picture_begin"); return real_->picture_begin(w, h, fp, items); }
    int picture_take(int id, std::vector<std::uint8_t>& rgba, bool wait) override { sync("picture_take"); return real_->picture_take(id, rgba, wait); }
    void picture_drop(int id) override { sync("picture_drop"); real_->picture_drop(id); }
    bool draw_views(const std::vector<ViewPass>& views, const FrameParams& overlay_fp, const std::vector<DrawItem>& overlay, int* w = nullptr,
                    int* h = nullptr) override {
        sync("picture_drop");
        const bool ok = real_->draw_views(views, overlay_fp, overlay, w, h);
        note_direct(ok, w, h);
        after_direct(nullptr);
        return ok;
    }
    bool draw_views_offscreen(int w, int h, const std::vector<ViewPass>& views, const FrameParams& overlay_fp, const std::vector<DrawItem>& overlay,
                              std::vector<std::uint8_t>& rgba) override {
        sync("picture_drop");
        return real_->draw_views_offscreen(w, h, views, overlay_fp, overlay, rgba);
    }
    void screenshot_begin() override { sync("screenshot_begin"); real_->screenshot_begin(); }
    void screenshot_end() override { sync("screenshot_end"); real_->screenshot_end(); }
    bool draw_offscreen_wait(int w, int h, const FrameParams& fp, const std::vector<DrawItem>& items) override {
        sync("draw_offscreen_wait");
        return real_->draw_offscreen_wait(w, h, fp, items);
    }
    // the counters: the submitter takes the device's after each frame it draws (added here); a read gives those and the
    // device's own since then (synced)
    Stats take_stats() override {
        Stats s{};
        if (!piped_here()) {
            sync("take_stats");
            s = real_->take_stats();
        }
        s.draws += std::uint32_t(pub_draws_.exchange(0, std::memory_order_relaxed));
        s.uploads += std::uint32_t(pub_uploads_.exchange(0, std::memory_order_relaxed));
        s.upload_bytes += pub_upload_bytes_.exchange(0, std::memory_order_relaxed);
        s.buffer_grows += std::uint32_t(pub_grows_.exchange(0, std::memory_order_relaxed));
        return s;
    }
    std::uint64_t take_wait_ns() override {
        std::uint64_t v = 0;
        if (!piped_here()) { sync("take_wait_ns"); v = real_->take_wait_ns(); }
        return v + pub_wait_ns_.exchange(0, std::memory_order_relaxed);
    }
    std::uint64_t take_acquire_ns() override {
        std::uint64_t v = 0;
        if (!piped_here()) { sync("take_acquire_ns"); v = real_->take_acquire_ns(); }
        return v + pub_acq_ns_.exchange(0, std::memory_order_relaxed);
    }
    double take_gpu_ms() override {
        double v = -1.0;
        if (!piped_here()) { sync("take_gpu_ms"); v = real_->take_gpu_ms(); }
        const std::int64_t us = pub_gpu_us_.exchange(-1, std::memory_order_relaxed);
        return v >= 0 ? v : us >= 0 ? double(us) / 1000.0 : -1.0;
    }
    // Piped: whether the device WILL hold a kept tick frame when the next frame handed is drawn
    bool reproj_ready() const override {
        if (piped_here()) return rp_pred_ && pub_rp_kept_.load(std::memory_order_acquire) == 1;
        sync("reproj_ready");
        return real_->reproj_ready();
    }
    double gpu_p90_ms() const { return double(pub_gpu_p90_us_.load(std::memory_order_relaxed)) * 1e-3; }
    void flips(std::uint64_t& total, std::uint64_t& one, std::uint64_t& vbl) const {
        total = pub_flips_.load(std::memory_order_relaxed);
        one = pub_flips_one_.load(std::memory_order_relaxed);
        vbl = pub_flip_vbl_.load(std::memory_order_relaxed);
    }
    bool display_info(DisplayInfo& d) override {
        if (cfg_.pace && piped_here()) {   // reads only DT-RG E1 (depth 2): the frames handed and not yet taken by the
            // submitter added to the device's count, so PACE-1's
            // record of the frame just handed (pace1.h queued: keyed by d.queued) is keyed as at depth 1 (behind it by
            // the frame being recorded at most)
            if (depth_ > 1) {
                std::lock_guard<std::mutex> l(mu_);
                const bool ok = real_->display_info(d);
                d.queued += std::uint64_t(std::max(0, q_ - (rec_ ? 1 : 0)));
                return ok;
            }
            return real_->display_info(d);
        }
        sync("display_info");
        return real_->display_info(d);
    }
    void display_target(std::uint64_t vcount, int min_interval) override {
        if (cfg_.pace && piped_here()) {   // carried with the next frame handed off
            pt_.has = true;   // (in that frame's own slot: each queued frame keeps its own VBlank, set right before its draw)
            pt_.vc = vcount;
            pt_.min = min_interval;
            return;
        }
        if (depth_ > 1 && piped_here() && !pt_sync_told_) {   // told once (the pipe drained a frame)
            pt_sync_told_ = true;
            std::printf("[b3live] DT-RG E1 pipe depth %d: display_target is a synced call (B3NATIVE_RENDER_PIPE_PACE 0): every PACE-1 frame "
                        "waits for every slot (no gain from the depth; set B3NATIVE_RENDER_PIPE_PACE 1)\n", depth_);
            std::fflush(stdout);
        }
        sync("display_target");
        real_->display_target(vcount, min_interval);
    }
    // the backend keeps it in an atomic the display callback reads: no sync (it applies from the next frame shown)
    void set_front_hold(int vblanks) override { real_->set_front_hold(vblanks); }
    void set_cadence45(bool on) override { real_->set_cadence45(on); }
    std::size_t take_flips(FlipInfo* out, std::size_t max) override {
        if (cfg_.pace && piped_here() && !flips_on_) return real_->take_flips(out, max);
        sync("take_flips");
        return real_->take_flips(out, max);
    }
    // B3NATIVE_MOTION_DISPLAY=1, default 0; log only: the next frame's motion tag (0: not a race frame), carried with
    // the frame
    bool motion_on() const { return motion_on_; }
    void motion_tag(std::uint64_t tag) { mt_ = tag; }
    void take_motion(std::vector<std::pair<std::uint64_t, std::uint64_t>>& map, std::vector<FlipInfo>& flips) {
        map.clear();
        flips.clear();
        if (!motion_on_) return;
        {
            std::lock_guard<std::mutex> l(mm_);
            map.swap(mmap_);
            flips.swap(mflips_);
        }
        if (!active_ && flips_on_) {
            FlipInfo fl[32];
            for (std::size_t n; (n = real_->take_flips(fl, 32)) > 0;) {
                flips.insert(flips.end(), fl, fl + n);
                if (n < 32) break;
            }
        }
    }
    std::uint32_t render_env(int slot, const b3gfx::EnvPass& e) override { sync("render_env"); return real_->render_env(slot, e); }
    void set_dither(float steps) override { sync("set_dither"); real_->set_dither(steps); }
    void set_render_scale(float scale) override { sync("set_render_scale"); real_->set_render_scale(scale); }
    void set_sharp_upscale(bool on) override { sync("set_sharp_upscale"); real_->set_sharp_upscale(on); }
    bool set_frames_in_flight(int n) override { sync("set_frames_in_flight"); return real_->set_frames_in_flight(n); }
    void set_gpu_timing(int every) override { sync("set_gpu_timing"); real_->set_gpu_timing(every); }
    void set_bloom_lean(int on) override { sync("set_bloom_lean"); real_->set_bloom_lean(on); }
    void warm_overlay_keys(const std::vector<int>& keys) override { sync("warm_overlay_keys"); real_->warm_overlay_keys(keys); }
    void prepare_scene_depth() override { sync("prepare_scene_depth"); real_->prepare_scene_depth(); }
    void reserve_pool() override { sync("reserve_pool"); real_->reserve_pool(); }
    void upload_batch(bool on) override { sync("upload_batch"); real_->upload_batch(on); }
    void set_texture_original(TextureId hd, TextureId original, std::size_t bytes, std::size_t hd_bytes) override {
        sync("set_texture_original");
        real_->set_texture_original(hd, original, bytes, hd_bytes);
    }
    void set_hd_shown(bool on) override { sync("set_hd_shown"); real_->set_hd_shown(on); }

private:
    struct Job {
        enum Kind : std::uint8_t { kVertex, kIndex, kTexture, kReleaseBuffer, kReleaseTexture, kCreatePrepared } kind = kVertex;
        std::uint32_t id = b3gfx::kNone;
        std::size_t count = 0;
        int w = 0, h = 0;
        std::size_t at = 0, bytes = 0;   // the payload in the job list's bytes
    };
    struct JobList {
        std::vector<Job> jobs;
        std::vector<std::uint8_t> bytes;
        std::vector<b3gfx::Device::PreparedTex> preps;   // kCreatePrepared's textures (Job::at: the index)
        void clear() { jobs.clear(); bytes.clear(); preps.clear(); }
    };
    struct Slot {
        FrameParams fp;
        std::shared_ptr<RawItems> head;   // (shared with the next frame's slot when the same bytes)
        std::shared_ptr<std::vector<DrawItem>> lhead;   // the lent head (head empty then; only with HEAD_LEND)
        std::vector<DrawItem> items;
        bool spans = false;
        JobList jobs;
        std::uint64_t seq = 0;
        bool check = false;
        int cw = 0, ch = 0;
        std::vector<std::uint8_t> ref;   // the check's A
        std::vector<FrameParams::Replay::Car> rcars;   // FrameParams::replay.cars copied
        bool pt = false;                 // PACE-1's display target for this frame (B3NATIVE_RENDER_PIPE_PACE)
        std::uint64_t pt_vc = 0;
        int pt_min = 1;
        std::uint64_t mt = 0;            // the frame's motion tag (0: not a race frame)
    };
    struct { bool has = false; std::uint64_t vc = 0; int min = 1; } pt_;   // the target set since the last hand-off

    // ---- the loop thread's side
    bool on_builder() const { return std::this_thread::get_id() == builder_id_; }
    bool piped_here() const { return active_ && on_builder(); }
    bool pipelined(const FrameParams& fp) const { (void)fp; return active_ && on_builder(); }
    bool defer_buf(BufferId id) const { return active_ && on_builder() && id != b3gfx::kNone && id < buf_hw_; }
    bool defer_tex(TextureId id) const { return active_ && on_builder() && id != b3gfx::kNone && id < tex_hw_; }
    void saw_buf(BufferId id) { if (id != b3gfx::kNone && id >= buf_hw_) buf_hw_ = id + 1; }
    void saw_tex(TextureId id) { if (id != b3gfx::kNone && id >= tex_hw_) tex_hw_ = id + 1; }
    void push(Job::Kind k, std::uint32_t id, const void* data, std::size_t bytes, std::size_t count, int w, int h) {
        Job j;
        j.kind = k;
        j.id = id;
        j.count = count;
        j.w = w;
        j.h = h;
        j.bytes = bytes;
        j.at = (pending_.bytes.size() + 15) & ~std::size_t(15);
        if (bytes) {
            pending_.bytes.resize(j.at + bytes);
            std::memcpy(pending_.bytes.data() + j.at, data, bytes);
        }
        pending_.jobs.push_back(j);
        ++st_.jobs;
        st_.job_bytes += bytes;
    }
    // push()'s job with its payload gathered from the spans (`elem` 4: index spans, `add` added to each)
    void push_gather(Job::Kind k, std::uint32_t id, const b3gfx::Device::GatherSpan* spans, int n, std::size_t elem, const void** wrote) {
        std::size_t count = 0;
        for (int s = 0; s < n; ++s) count += spans[s].count;
        Job j;
        j.kind = k;
        j.id = id;
        j.count = count;
        j.w = 0;
        j.h = 0;
        j.bytes = count * elem;
        j.at = (pending_.bytes.size() + 15) & ~std::size_t(15);
        if (j.bytes) {
            pending_.bytes.resize(j.at + j.bytes);
            std::uint8_t* d = pending_.bytes.data() + j.at;
            for (int s = 0; s < n; ++s) {
                const b3gfx::Device::GatherSpan& g = spans[s];
                if (!g.count) continue;
                const std::size_t b = g.count * elem;
                if (k == Job::kIndex && g.add != 0u) {
                    const std::uint32_t* src = static_cast<const std::uint32_t*>(g.data);
                    for (std::size_t e = 0; e < g.count; ++e) {
                        const std::uint32_t v = src[e] + g.add;
                        std::memcpy(d + e * 4u, &v, 4u);
                    }
                } else {
                    std::memcpy(d, g.data, b);
                }
                d += b;
            }
        }
        pending_.jobs.push_back(j);
        ++st_.jobs;
        st_.job_bytes += j.bytes;
        if (wrote) *wrote = j.bytes ? static_cast<const void*>(pending_.bytes.data() + j.at) : nullptr;
    }
    // the device called on the caller's thread: the submitter idle, the jobs queued so far run first (the loop's order)
    void sync(const char* what) const {
        PipeDevice* self = const_cast<PipeDevice*>(this);
        if (active_ && !on_builder() && !self->foreign_told_) {   // (no worker reaches the device today: told once if one does)
            self->foreign_told_ = true;
            std::printf("[b3live] RES-P pipe: WARNING: %s called from another thread than the loop's while piped\n", what);
            std::fflush(stdout);
        }
        if (active_) {
            ++self->st_.synced;
            self->count_sync(what);
            const std::uint64_t t0 = now_ns();
            const std::uint64_t waited = self->wait_idle() ? now_ns() - t0 : 0;
            self->st_.sync_wait_ns += waited;
            if (sync_tag_on_) self->count_sync_tag(what, waited);
            if (lf_split_) {   // the loop's synced calls and their waits in the LONG-1 window
                b3live::loop_phase_add(b3live::kLpSync, waited);
                b3live::loop_phase_add(b3live::kLpSyncN, 1);
            }
        }
        if (!pending_.jobs.empty()) self->run_jobs(self->pending_);
        self->tex_next_ = b3gfx::kNone;   // the call after this may make a texture: the next id learned again
    }
    void count_sync(const char* what) {   // the synced calls by name (the line's first ones)
        for (auto& c : sync_names_) {
            if (c.first == what) { ++c.second; return; }
            if (!c.first) { c.first = what; c.second = 1; return; }
        }
    }
    // b3live/sync_tag.h, B3NATIVE_RENDER_PIPE_SYNC_TAG=1: a synced call under (call, the calling thread's tag) with its
    // wait for the submitter; a fixed table (no allocation), the rows past it counted as "others".
    void count_sync_tag(const char* what, std::uint64_t wait_ns) {
        const char* tag = b3live::sync_tag();
        if (!tag) tag = "loop";
        for (auto& r : sync_tags_) {
            if (!r.what) {
                r.what = what;
                r.tag = tag;
                r.n = 1;
                r.wait_ns = wait_ns;
                return;
            }
            if ((r.what == what || std::strcmp(r.what, what) == 0) && (r.tag == tag || std::strcmp(r.tag, tag) == 0)) {
                ++r.n;
                r.wait_ns += wait_ns;
                return;
            }
        }
        ++sync_tag_others_;
        sync_tag_others_ns_ += wait_ns;
    }
    // "; synced by caller (...): create_texture@dl cars 12 (3.41 ms) ...": the window's rows by count, the most first
    // (a sorted copy; the line's own string, as sync_text's)
    std::string sync_tag_text() const {
        SyncTagRow rows[kSyncTagRows];
        int n = 0;
        for (const auto& r : sync_tags_)
            if (r.what) rows[n++] = r;
        std::sort(rows, rows + n, [](const SyncTagRow& a, const SyncTagRow& b) { return a.n > b.n; });
        std::string t = "; synced by caller (B3NATIVE_RENDER_PIPE_SYNC_TAG 1; call@tag count (waits ms)):";
        char b[160];
        for (int i = 0; i < n; ++i) {
            std::snprintf(b, sizeof b, " %s@%s %llu (%.2f ms)", rows[i].what, rows[i].tag, (unsigned long long)rows[i].n, double(rows[i].wait_ns) / 1e6);
            t += b;
        }
        if (sync_tag_others_) {
            std::snprintf(b, sizeof b, " others %llu (%.2f ms)", (unsigned long long)sync_tag_others_, double(sync_tag_others_ns_) / 1e6);
            t += b;
        }
        if (n == 0 && !sync_tag_others_) t += " none";
        return t;
    }
    bool wait_idle() {   // true: waited (for every slot handed: q_ 0; at depth 1 q_ is 0 or 1, busy_ before)
        std::unique_lock<std::mutex> l(mu_);
        if (q_ == 0) return false;
        cv_done_.wait(l, [this] { return q_ == 0; });
        return true;
    }
    void run_jobs(JobList& jl) {   // the caller has the device (the submitter idle, or the submitter itself)
        for (const Job& j : jl.jobs) {
            const void* d = j.kind == Job::kCreatePrepared ? nullptr : jl.bytes.data() + j.at;   // (F2's at: an index into preps)
            switch (j.kind) {
            case Job::kVertex: { BufferId id = j.id; real_->update_vertex_buffer(id, static_cast<const b3gfx::Vertex*>(d), j.count); break; }
            case Job::kIndex: { BufferId id = j.id; real_->update_index_buffer(id, static_cast<const std::uint32_t*>(d), j.count); break; }
            case Job::kTexture: { TextureId id = j.id; real_->update_texture(id, j.w, j.h, static_cast<const std::uint8_t*>(d)); break; }
            case Job::kReleaseBuffer: real_->release_buffer(j.id); break;
            case Job::kReleaseTexture: real_->release_texture(j.id); break;
            case Job::kCreatePrepared: {   // the id given at the queue must be the one the device gives now
                TextureId got = real_->create_prepared(jl.preps[j.at]);
                if (got == b3gfx::kNone) {   // the device half failed (pool memory short)
                    got = real_->reserve_texture();
                    tq_fail_.fetch_add(1, std::memory_order_relaxed);
                }
                if (got != j.id) {
                    tq_bad_.fetch_add(1, std::memory_order_relaxed);
                    tq_off_.store(true, std::memory_order_release);
                }
                break;
            }
            }
        }
        jl.clear();
    }
    void after_direct(const FrameParams* fp) {   // a frame drawn here: the predictions from the device itself
        if (motion_on_) {   // the frame's number (drawn here, the device idle)
            DisplayInfo di;
            if (real_->display_info(di)) motion_map(di.queued, mt_);
        }
        mt_ = 0;
        rp_pred_ = real_->reproj_ready();
        if (fp && fp->reproj.kind == 1) pub_rp_kept_.store(rp_pred_ ? 1 : 2, std::memory_order_release);
        if (fp && fp->replay.kind == 1) {
            rr_note(real_->replay_ready(fp->replay.tick));
            rr_have_ = true;
            rr_tick_ = fp->replay.tick;
            rr_since_ = 0;
        } else
            ++rr_since_;
    }
    void rr_note(bool kept) {   // a kind-1 frame's record: kept or refused (the streak the prediction needs)
        (kept ? pub_rr_ok_ : pub_rr_bad_).fetch_add(1, std::memory_order_relaxed);
        pub_rr_streak_.store(kept ? std::min(pub_rr_streak_.load(std::memory_order_relaxed) + 1, 1 << 20) : 0, std::memory_order_release);
    }
    void note_direct(bool ok, int* w, int* h) {
        ++st_.direct;
        lent_ = nullptr;
        lent_head_ = nullptr;
        last_ok_ = ok;
        if (w) last_w_ = *w;
        if (h) last_h_ = *h;
    }
    bool hand_off(const FrameParams& fp, const DrawItem* a, std::size_t na, const DrawItem* b, std::size_t nb, bool spans, int* w, int* h) {
        const std::uint64_t t0 = now_ns();
        Slot& s = slots_[next_];   // free: its frame finished before the last hand-off
        s.fp = fp;
        if (fp.replay.cars && fp.replay.ncars > 0) {
            s.rcars.assign(fp.replay.cars, fp.replay.cars + fp.replay.ncars);
            s.fp.replay.cars = s.rcars.data();
        } else
            s.fp.replay.cars = nullptr;
        if (fp.replay.kind == 1) {   // (replay_ready's prediction)
            rr_have_ = true;
            rr_tick_ = fp.replay.tick;
            rr_since_ = 0;
        } else
            ++rr_since_;
        if (fp.replay.kind == 2) ++st_.replayed;
        if (fp.reproj.kind == 1) rp_pred_ = true;   // (reproj_ready's prediction: as the device's reproj_kind)
        else if (fp.reproj.kind == 0) rp_pred_ = false;
        if (fp.reproj.kind == 1) ++st_.kept;
        else if (fp.reproj.kind == 2) ++st_.reprojected;
        std::shared_ptr<RawItems> old = std::move(s.head);   // (dropped on this thread; its storage reused when no one else holds it)
        std::shared_ptr<std::vector<DrawItem>> old_lent = std::move(s.lhead);
        if (spans && na) {
            // the head (the kept static part: rewritten or swapped by later frames, so never lent) shared with the last
            // frame's copy when every byte is the same (an in-between frame reads its tick's kept part as it was)
            if (lent_head_ && *lent_head_ && (*lent_head_)->data() == a && (*lent_head_)->size() == na) {   // by pointer
                s.lhead = *lent_head_;
                if (lent_gen_ == last_lent_gen_) ++st_.lent_same;
                else ++st_.lent_new;
                if (cfg_.head_check > 0) head_check(a, na);
                last_lent_gen_ = lent_gen_;
                // (review fix: copies made before lending began, e.g. frames whose head was the worker's static_out_,
                // no longer kept for the whole race: the pool takes their place; a slot still holding one frees it at
                // its next hand-off, on this thread)
                if (last_head_ || spare_head_) {
                    last_head_.reset();
                    spare_head_.reset();
                }
            } else if (last_head_ && last_head_->same(a, na)) {
                s.head = last_head_;
                ++st_.head_shared;
            } else {
                if (old && old.use_count() == 1) s.head = std::move(old);
                else if (spare_head_ && spare_head_.use_count() == 1) s.head = std::move(spare_head_);
                else s.head = std::make_shared<RawItems>();
                s.head->assign(a, na);
                spare_head_.reset();
                if (last_head_ && last_head_.use_count() == 1) spare_head_ = std::move(last_head_);   // (its vector's capacity kept)
                last_head_ = s.head;
                ++st_.head_copies;
            }
        }
        lent_head_ = nullptr;
        if (lent_ && lent_->data() == b && lent_->size() == nb && nb) {
            s.items.swap(*lent_);   // (the loop's list: the old frame's items, cleared by the loop at its next pass)
            ++st_.lent;
        } else
            s.items.assign(b, b + nb);
        lent_ = nullptr;
        s.spans = spans;
        s.pt = pt_.has;
        s.pt_vc = pt_.vc;
        s.pt_min = pt_.min;
        pt_.has = false;
        s.mt = mt_;
        mt_ = 0;
        s.seq = ++seq_;
        st_.head_items += na;
        st_.own_items += nb;
        const std::uint64_t t1 = now_ns();
        st_.copy_ns += t1 - t0;
        s.check = cfg_.check > 0 && fp.reproj.kind == 0 && fp.replay.kind == 0 && s.seq % std::uint64_t(cfg_.check) == std::uint64_t(cfg_.check) / 2;   // (full frames only)
        std::unique_lock<std::mutex> l(mu_);
        // wait while `depth` frames are in the pipe (depth 1: while the one before is); a check frame waits for every
        // slot (A needs the device idle and every earlier frame's jobs run)
        const int lim = s.check ? 1 : depth_;
        const int q_in = q_;
        if (q_ >= lim) cv_done_.wait(l, [this, lim] { return q_ < lim; });
        const std::uint64_t t2 = now_ns();
        st_.handoff_wait_ns += t2 - t1;
        if (depth_ > 1) {   // the queue at the hand-off, the waits
            ++st_.dq[std::min(q_in, 2)];
            if (q_in >= lim) {
                ++st_.dwaits;
                st_.dwait_max_ns = std::max(st_.dwait_max_ns, t2 - t1);
                if (s.check && q_in < depth_) ++st_.dcheck_drains;
            }
        }
        if (s.check) {   // A: the one-thread order's picture (the device idle; this frame's jobs run first)
            l.unlock();
            run_jobs(pending_);
            s.cw = last_w_ > 0 ? last_w_ : 960;
            s.ch = last_h_ > 0 ? last_h_ : 544;
            std::vector<DrawItem> joined;
            joined.reserve(head_size(s) + s.items.size());
            if (head_size(s)) joined.insert(joined.end(), head_data(s), head_data(s) + head_size(s));
            joined.insert(joined.end(), s.items.begin(), s.items.end());
            if (!real_->draw_offscreen(s.cw, s.ch, s.fp, joined, s.ref)) s.ref.clear();
            l.lock();
        }
        s.jobs.jobs.swap(pending_.jobs);   // (the slot's old lists come back empty, their capacity kept)
        s.jobs.bytes.swap(pending_.bytes);
        s.jobs.preps.swap(pending_.preps);
        pending_.clear();
        ++q_;   // handed (the submitter takes the slots in order: its own index follows next_)
        next_ = next_ + 1 == nslots_ ? 0 : next_ + 1;   // (depth 1: 0, 1, 0 ... as next_ ^= 1)
        harvest_locked();
        const bool ok = last_ok_;
        l.unlock();
        cv_.notify_one();
        // the next slot to fill is free (handed two hand-offs before this one; q_ < depth_ before this one's ++q_ and
        // the FIFO order leave only the newer one of those in the pipe: finished, seen under mu_)
        if (depth_ > 1 && slots_[next_].lhead) {
            slots_[next_].lhead.reset();
            ++st_.dhead_freed;
        }
        if (w && last_w_ > 0) *w = last_w_;
        if (h && last_h_ > 0) *h = last_h_;
        ++st_.frames;
        const std::uint64_t t3 = now_ns();
        if (st_.last_handoff) { st_.period_ns += t3 - st_.last_handoff; ++st_.periods; }
        st_.last_handoff = t3;
        maybe_line();
        return ok;
    }
    // the slot's head: the lent one or the copy
    static const DrawItem* head_data(const Slot& s) { return s.lhead ? s.lhead->data() : s.head ? s.head->data() : nullptr; }
    static std::size_t head_size(const Slot& s) { return s.lhead ? s.lhead->size() : s.head ? s.head->size() : 0; }
    // B3_PIPE_HEAD_CHECK: a lent head against the copy of its generation's first hand-off (the loop thread; a new
    // generation is copied)
    void head_check(const DrawItem* a, std::size_t na) {
        if (!chk_have_ || lent_gen_ != chk_gen_) {
            chk_copy_.assign(a, na);
            chk_gen_ = lent_gen_;
            chk_have_ = true;
            ++chk_gens_;
            return;
        }
        ++chk_n_;
        if (chk_copy_.same(a, na)) return;
        ++chk_bad_;
        if (chk_bad_ <= 20) {
            std::printf("[b3live] RES-P head lend check (B3_PIPE_HEAD_CHECK %d): generation %llu DIFFERS from its first hand-off (%zu items); "
                        "%llu of %llu compared differ\n", cfg_.head_check, (unsigned long long)lent_gen_, na, (unsigned long long)chk_bad_,
                        (unsigned long long)chk_n_);
            std::fflush(stdout);
        }
    }
    void harvest_locked() {   // (under mu_) the submitter's finished frames' results and timings
        if (sub_.result_ready) {
            last_ok_ = sub_.ok;
            if (sub_.w > 0) last_w_ = sub_.w;
            if (sub_.h > 0) last_h_ = sub_.h;
            sub_.result_ready = false;
        }
        st_.sub_jobs_ns += sub_.jobs_ns;
        st_.sub_draw_ns += sub_.draw_ns;
        st_.sub_check_ns += sub_.check_ns;
        st_.sub_idle_ns += sub_.idle_ns;
        st_.sub_frames += sub_.frames;
        sub_.jobs_ns = sub_.draw_ns = sub_.check_ns = sub_.idle_ns = 0;
        sub_.frames = 0;
    }
    std::string sync_text() const {
        std::string t;
        char b[96];
        for (const auto& c : sync_names_)
            if (c.first) {
                std::snprintf(b, sizeof b, " %s %llu", c.first, (unsigned long long)c.second);
                t += b;
            }
        return t.empty() ? std::string(" none") : t;
    }
    void apply_list_mask() {
#if defined(__vita__)
        if (!cfg_.list_mask) return;
        list_old_mask_ = sceKernelGetThreadCpuAffinityMask(builder_thid_);
        if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(cfg_.list_mask)) < 0) {
            const unsigned alt = (cfg_.list_mask & 0x80000u) ? ((cfg_.list_mask & ~0x80000u) | 0x40000u) : 0u;
            if (!alt || sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) < 0) list_old_mask_ = -1;
        }
#endif
    }
    void restore_list_mask() {
#if defined(__vita__)
        if (cfg_.list_mask && list_old_mask_ > 0) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, list_old_mask_);
        list_old_mask_ = -1;
#endif
    }
    static std::uint64_t now_ns() {
        return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static std::uint64_t run_us(int thid) {   // the thread's CPU time (Vita: the kernel's run clocks, us; 0 elsewhere)
#if defined(__vita__)
        SceKernelThreadInfo info;
        std::memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (thid > 0 && sceKernelGetThreadInfo(thid, &info) >= 0) return std::uint64_t(info.runClocks);
#else
        (void)thid;
#endif
        return 0;
    }
    void maybe_line() {
        if (cfg_.log_every <= 0 || st_.frames < std::uint64_t(cfg_.log_every)) return;
        std::uint64_t sub_run = 0, list_run = 0;
        {
            std::lock_guard<std::mutex> l(mu_);
            harvest_locked();
        }
        sub_run = run_us(sub_thid_.load());
        list_run = run_us(builder_thid_);
        const double n = double(st_.frames), sn = double(std::max<std::uint64_t>(1, st_.sub_frames));
        const double period = st_.periods ? double(st_.period_ns) / double(st_.periods) / 1e6 : 0.0;
        auto ms = [](std::uint64_t ns, double k) { return double(ns) / k / 1e6; };
        const double list_cpu = st_.list_run0 && list_run >= st_.list_run0 ? double(list_run - st_.list_run0) / n / 1e3 : -1.0;
        const double sub_cpu = st_.sub_run0 && sub_run >= st_.sub_run0 ? double(sub_run - st_.sub_run0) / sn / 1e3 : -1.0;
        // The delivered rate: the display's frames shown and VBlanks over the window (the loop's own rate is not it)
        const std::uint64_t shown = pub_shown_.load(std::memory_order_relaxed), vc = pub_vcount_.load(std::memory_order_relaxed), wall = now_ns();
        const bool dv = st_.wall0 && shown > st_.shown0 && wall > st_.wall0 && vc >= st_.vcount0;
        const double dsec = dv ? double(wall - st_.wall0) / 1e9 : 0.0;
        const double shown_fps = dv ? double(shown - st_.shown0) / dsec : 0.0, vbl_s = dv ? double(vc - st_.vcount0) / dsec : 0.0;
        const double vbl_frame = dv ? double(vc - st_.vcount0) / double(shown - st_.shown0) : 0.0;
        const std::uint64_t fl = pub_flips_.load(std::memory_order_relaxed), fo = pub_flips_one_.load(std::memory_order_relaxed);
        const double one_share = dv && fl > st_.flips0 ? 100.0 * double(fo - st_.one0) / double(fl - st_.flips0) : 0.0;
        char sc[16], lc[16];
        std::printf("[b3live] RES-P pipe (B3NATIVE_RENDER_PIPE 1; submitter core %s prio %d, list thread core %s): delivered %.1f fps (%llu "
                    "frames shown in %.2f s, %.2f VBlanks a frame, %.1f VBlanks/s, flips at 1 VBlank %.1f%%); %llu frames pipelined (kept "
                    "tick frames %llu, reprojected %llu, replayed %llu; records kept %llu / refused %llu, replayed frames dropped %llu), %.2f ms a frame (%.1f fps); builder (the loop thread): %.2f ms a frame wall less its waits, CPU %.2f ms, waits for the "
                    "submitter %.2f ms, copies %.2f ms (%.0f head + %.0f own items; heads shared %llu, own lists lent %llu), synced device calls %.1f a frame (waits %.2f ms); "
                    "submitter: draw_frame %.2f ms, jobs %.2f ms (%.1f jobs, %.1f KB a frame), check %.2f ms, idle %.2f ms, CPU %.2f ms; "
                    "frames drawn direct %llu; synced:%s%s\n",
                    b3live::core_text(sub_mask_set_, sc), sub_prio_, cfg_.list_mask ? b3live::core_text(cfg_.list_mask, lc) : "unchanged", shown_fps,
                    (unsigned long long)(dv ? shown - st_.shown0 : 0), dsec, vbl_frame, vbl_s, one_share, (unsigned long long)st_.frames,
                    (unsigned long long)st_.kept, (unsigned long long)st_.reprojected, (unsigned long long)st_.replayed,
                    (unsigned long long)pub_rr_ok_.load(), (unsigned long long)pub_rr_bad_.load(), (unsigned long long)pub_rr_dropped_.load(), period, period > 0 ? 1000.0 / period : 0.0,
                    period - ms(st_.handoff_wait_ns + st_.sync_wait_ns, n), list_cpu, ms(st_.handoff_wait_ns, n), ms(st_.copy_ns, n),
                    double(st_.head_items) / n, double(st_.own_items) / n, (unsigned long long)st_.head_shared, (unsigned long long)st_.lent,
                    double(st_.synced) / n, ms(st_.sync_wait_ns, n),
                    ms(st_.sub_draw_ns, sn), ms(st_.sub_jobs_ns, sn), double(st_.jobs) / n, double(st_.job_bytes) / n / 1024.0,
                    ms(st_.sub_check_ns, sn), ms(st_.sub_idle_ns, sn), sub_cpu, (unsigned long long)st_.direct, sync_text().c_str(),
                    sync_tag_on_ ? sync_tag_text().c_str() : "");
        std::fflush(stdout);
        if (depth_ > 1) {   // B3NATIVE_RENDER_PIPE_DEPTH 2: the queue at the hand-offs of the window
            std::printf("[b3live] DT-RG E1 pipe depth %d: %llu hand-offs, frames in the pipe at the hand-off 0 %llu / 1 %llu / 2 %llu; "
                        "hand-offs that waited %llu (%.2f ms a frame, the longest %.2f ms; check drains %llu); free slots' lent heads let "
                        "go %llu\n",
                        depth_, (unsigned long long)st_.frames, (unsigned long long)st_.dq[0], (unsigned long long)st_.dq[1],
                        (unsigned long long)st_.dq[2], (unsigned long long)st_.dwaits, ms(st_.handoff_wait_ns, n),
                        double(st_.dwait_max_ns) / 1e6, (unsigned long long)st_.dcheck_drains, (unsigned long long)st_.dhead_freed);
            std::fflush(stdout);
        }
        if (st_.lent_new || st_.lent_same) {
            std::printf("[b3live] RES-P head lend (B3NATIVE_PIPE_HEAD_LEND 1): %llu heads handed by pointer (%llu new generations, %llu "
                        "shared by generation), %llu copied (not the lent entry); check (B3_PIPE_HEAD_CHECK %d): %llu generations copied, "
                        "%llu lent heads compared, %llu differ (since the start)\n",
                        (unsigned long long)(st_.lent_new + st_.lent_same), (unsigned long long)st_.lent_new, (unsigned long long)st_.lent_same,
                        (unsigned long long)st_.head_copies, cfg_.head_check, (unsigned long long)chk_gens_, (unsigned long long)chk_n_,
                        (unsigned long long)chk_bad_);
            std::fflush(stdout);
        }
        if (tq_queued_ || tq_bad_.load(std::memory_order_relaxed)) {   // RACE-STAB F2 (only with B3NATIVE_HUD_TEX_RACE 1)
            std::printf("[b3live] RACE-STAB F2 queued texture creates (B3NATIVE_HUD_TEX_RACE 1): %llu queued as jobs (next id learned by "
                        "%llu synced calls), failed creates %llu (slot kept, drawn as no texture), id mismatches %llu (must be 0)%s "
                        "(since the start)\n",
                        (unsigned long long)tq_queued_, (unsigned long long)tq_learned_, (unsigned long long)tq_fail_.load(std::memory_order_relaxed),
                        (unsigned long long)tq_bad_.load(std::memory_order_relaxed), tq_off_.load(std::memory_order_relaxed) ? ": QUEUE OFF" : "");
            std::fflush(stdout);
        }
        const std::uint64_t last = st_.last_handoff;
        st_ = Stats2{};
        for (auto& c : sync_names_) c = {nullptr, 0};
        for (auto& r : sync_tags_) r = SyncTagRow{};   // the next window's rows
        sync_tag_others_ = sync_tag_others_ns_ = 0;
        st_.last_handoff = last;
        st_.list_run0 = list_run;
        st_.sub_run0 = sub_run;
        st_.shown0 = shown;
        st_.vcount0 = vc;
        st_.wall0 = wall;
        st_.flips0 = fl;
        st_.one0 = fo;
    }

    // ---- the submitter's side
    void place() {
        char sc[16];
#if defined(__vita__)
        sub_thid_.store(sceKernelGetThreadId());
        unsigned mask = cfg_.sub_mask;
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
            mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
        }
        sub_mask_set_ = mask;
        // Set always
        const int want = base_prio_ + cfg_.prio_add;
        if (want >= 64 && want <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, want);
        sub_prio_ = sceKernelGetThreadCurrentPriority();
        if (b3vita_thread_label) b3vita_thread_label("rpipe");
        b3rmark::follow_here(sceKernelGetThreadId());   // B3VITA_RPROF_SUB=1: the marker sampler follows this thread
#else
        sub_mask_set_ = cfg_.sub_mask;
#endif
        std::printf("[b3live] RES-P submitter thread: core %s, priority %d (the loop thread's %d)\n", b3live::core_text(sub_mask_set_, sc),
                    sub_prio_, base_prio_);
        std::fflush(stdout);
    }
    void run() {
        place();
        std::uint64_t idle0 = now_ns();
        int rd = 0;   // the next slot to record (the slots in the order handed: hand_off's next_ a lap ahead)
        for (;;) {
            int k = -1;
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [this] { return stop_ || q_ > 0; });
                if (q_ == 0) return;   // stop with nothing handed
                k = rd;
                if (depth_ > 1) rec_ = true;   // DT-RG E1 (display_info's count)
            }
            const std::uint64_t t0 = now_ns();
            rec_t0_.store(t0, std::memory_order_relaxed);   // DT-SJ R2 (rec_left_ns)
            if (b3live::substamp_on()) b3live::g_sub_jobs_ns.store(b3live::substamp_now_ns(), std::memory_order_relaxed);
            Slot& s = slots_[k];
            run_jobs(s.jobs);
            if (s.pt) real_->display_target(s.pt_vc, s.pt_min);   // the frame's PACE-1 VBlank, right before its draw_frame
            const std::uint64_t t1 = now_ns();
            int w = 0, h = 0;
            bool ok = true;
            if (s.fp.replay.kind == 2 && !real_->replay_ready(s.fp.replay.tick))   // (its record refused: not drawn, see kRrStreak)
                pub_rr_dropped_.fetch_add(1, std::memory_order_relaxed);
            else
                ok = s.spans ? real_->draw_frame_spans(s.fp, head_data(s), head_size(s), s.items.data(), s.items.size(), &w, &h)
                             : real_->draw_frame(s.fp, s.items, &w, &h);
            if (s.fp.replay.kind == 1) rr_note(real_->replay_ready(s.fp.replay.tick));
            if (motion_on_) {   // the frame's number, right after its draw
                DisplayInfo mdi;
                if (real_->display_info(mdi)) motion_map(mdi.queued, s.mt);
            }
            const std::uint64_t t2 = now_ns();
            {   // the record's time (jobs + draw_frame), an EMA of 1/8; no record running now
                const std::uint64_t d = t2 - t0, e = rec_ema_ns_.load(std::memory_order_relaxed);
                rec_ema_ns_.store(e == 0 ? d : e - e / 8 + d / 8, std::memory_order_relaxed);
                rec_t0_.store(0, std::memory_order_relaxed);
            }
            const Stats ds = real_->take_stats();   // (published for the loop's reads: lock-free)
            pub_draws_.fetch_add(ds.draws, std::memory_order_relaxed);
            pub_uploads_.fetch_add(ds.uploads, std::memory_order_relaxed);
            pub_upload_bytes_.fetch_add(ds.upload_bytes, std::memory_order_relaxed);
            pub_grows_.fetch_add(ds.buffer_grows, std::memory_order_relaxed);
            pub_wait_ns_.fetch_add(real_->take_wait_ns(), std::memory_order_relaxed);
            pub_acq_ns_.fetch_add(real_->take_acquire_ns(), std::memory_order_relaxed);
            if (const double gm = real_->take_gpu_ms(); gm >= 0) pub_gpu_us_.store(std::int64_t(gm * 1000.0), std::memory_order_relaxed);
            if (s.fp.reproj.kind == 1) pub_rp_kept_.store(real_->reproj_ready() ? 1 : 2, std::memory_order_release);   // (1 kept, 2 refused)
            if (flips_on_) {
                FlipInfo fl[32];
                for (std::size_t n; (n = real_->take_flips(fl, 32)) > 0;) {
                    std::uint64_t one = 0;
                    std::uint64_t vb = 0;
                    for (std::size_t i = 0; i < n; ++i) {
                        one += fl[i].interval == 1;
                        vb += fl[i].interval ? fl[i].interval : 1;   // (the first flip has none: one)
                    }
                    if (motion_on_) {   // a copy for the loop's display-motion line
                        std::lock_guard<std::mutex> l(mm_);
                        if (mflips_.size() < 4096) mflips_.insert(mflips_.end(), fl, fl + n);
                    }
                    pub_flip_vbl_.fetch_add(vb, std::memory_order_relaxed);
                    pub_flips_.fetch_add(n, std::memory_order_relaxed);
                    pub_flips_one_.fetch_add(one, std::memory_order_relaxed);
                    if (n < 32) break;
                }
            }
            {   // the frames the display has shown and its VBlank count (the delivered rate in the line)
                DisplayInfo di;
                if (real_->display_info(di)) {
                    pub_shown_.store(di.shown, std::memory_order_relaxed);
                    pub_vcount_.store(di.vcount, std::memory_order_relaxed);
                    pub_gpu_p90_us_.store(std::uint32_t(std::max(0.0, di.gpu_p90_ms) * 1000.0), std::memory_order_relaxed);   // FRAMERATE
                }
            }
            if (s.check) check(s);
            const std::uint64_t t3 = now_ns();
            {
                std::lock_guard<std::mutex> l(mu_);
                sub_.ok = ok;
                sub_.w = w;
                sub_.h = h;
                sub_.result_ready = true;
                sub_.idle_ns += t0 - idle0;
                sub_.jobs_ns += t1 - t0;
                sub_.draw_ns += t2 - t1;
                sub_.check_ns += t3 - t2;
                ++sub_.frames;
                --q_;   // this slot finished (depth 1: q_ 1 -> 0, busy_ = false before)
                rec_ = false;
            }
            rd = rd + 1 == nslots_ ? 0 : rd + 1;
            idle0 = t3;
            cv_done_.notify_all();
        }
    }
    void check(const Slot& s) {   // B: the frame again, offscreen, while the loop builds the next one
        std::vector<DrawItem> joined;
        joined.reserve(head_size(s) + s.items.size());
        if (head_size(s)) joined.insert(joined.end(), head_data(s), head_data(s) + head_size(s));
        joined.insert(joined.end(), s.items.begin(), s.items.end());
        std::vector<std::uint8_t> px;
        const bool ok = !s.ref.empty() && real_->draw_offscreen(s.cw, s.ch, s.fp, joined, px);
        std::size_t differ = 0, first = 0;
        if (ok) {
            const std::size_t n = std::min(px.size(), s.ref.size());
            for (std::size_t i = 0; i < n; ++i)
                if (px[i] != s.ref[i]) { if (!differ) first = i; ++differ; }
            differ += std::max(px.size(), s.ref.size()) - n;
        }
        ++checks_;
        if (!ok || differ) ++checks_bad_;
        std::printf("[b3live] RES-P pipe check frame %llu (%dx%d, %zu items: A on the loop thread before the hand-off, B on the submitter "
                    "after its draw_frame): %s (%zu bytes differ, the first at %zu); %u of %u checks differed\n",
                    (unsigned long long)s.seq, s.cw, s.ch, joined.size(), !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, first,
                    checks_bad_, checks_);
        std::fflush(stdout);
    }

    std::unique_ptr<b3gfx::Device> real_;
    PipeConfig cfg_;
    std::thread::id builder_id_;
    bool active_ = false, first_line_ = false, foreign_told_ = false;
    std::uint32_t buf_hw_ = 0, tex_hw_ = 0;   // ids below these were made through here
    // the next texture id (kNone: learn it), the counts since the start, the submitter's id mismatches (must be 0) and
    // the queue's off switch after one
    std::uint32_t tex_next_ = b3gfx::kNone;
    std::uint64_t tq_queued_ = 0, tq_learned_ = 0;
    std::atomic<std::uint64_t> tq_bad_{0}, tq_fail_{0};   // (tq_fail_: device halves failed, the slot kept by reserve_texture)
    std::atomic<bool> tq_off_{false};
    JobList pending_;                         // the jobs of the frame being built
    std::vector<DrawItem>* lent_ = nullptr;   // the loop's list lent for the next draw (lend_items)
    std::shared_ptr<RawItems> last_head_, spare_head_;   // the last head copied; a copy's storage to reuse
    // the head lent for the next hand-off (lend_head; reset by every hand-off and direct draw), the last lent
    // generation, B3_PIPE_HEAD_CHECK's copy of the current generation and its counts
    const std::shared_ptr<std::vector<DrawItem>>* lent_head_ = nullptr;
    std::uint64_t lent_gen_ = 0, last_lent_gen_ = ~std::uint64_t(0);
    RawItems chk_copy_;
    std::uint64_t chk_gen_ = 0, chk_gens_ = 0, chk_n_ = 0, chk_bad_ = 0;
    bool chk_have_ = false;
    // B3NATIVE_RENDER_PIPE_DEPTH: the ring of nslots_ = depth_ + 1 slots (made in the constructor), the next to fill
    // (loop thread)
    std::unique_ptr<Slot[]> slots_;
    // the record running now (its start; 0 none), the records' time EMA (submitter writes)
    std::atomic<std::uint64_t> rec_t0_{0}, rec_ema_ns_{0};
    int depth_ = 1, nslots_ = 2;
    int next_ = 0;
    int q_ = 0;
    bool rec_ = false, pt_sync_told_ = false;
    std::uint64_t seq_ = 0;
    bool last_ok_ = true;
    int last_w_ = 0, last_h_ = 0;
    // the submitter's device counters, published after each frame (the loop takes them by exchange: no lock, no wait)
    std::atomic<std::uint64_t> pub_draws_{0}, pub_uploads_{0}, pub_upload_bytes_{0}, pub_grows_{0}, pub_wait_ns_{0}, pub_acq_ns_{0};
    std::atomic<std::int64_t> pub_gpu_us_{-1};
    std::atomic<std::uint64_t> pub_shown_{0}, pub_vcount_{0};   // the display's frames shown, its VBlank count
    std::atomic<std::uint32_t> pub_gpu_p90_us_{0};   // display_info's gpu_p90_ms after the last frame (us; 0 not known)
    std::atomic<std::uint64_t> pub_flips_{0}, pub_flips_one_{0}, pub_flip_vbl_{0};   // flips taken (all, at one VBlank; their VBlanks)
    // WP-R1's replay piped. The device's record of a tick frame (FrameParams::replay kind 1) is known only after the
    // submitter drew it, so replay_ready is predicted
    static constexpr int kRrStreak = 4;
    std::atomic<int> pub_rr_streak_{0};
    std::atomic<std::uint64_t> pub_rr_ok_{0}, pub_rr_bad_{0}, pub_rr_dropped_{0};
    bool rr_have_ = false;              // a kind-1 frame handed (rr_tick_), rr_since_ frames ago
    std::uint64_t rr_tick_ = 0;
    int rr_since_ = 99;
    std::atomic<int> pub_rp_kept_{0};   // the last kept frame (kind 1): 0 none yet, 1 kept, 2 refused by the device
    bool rp_pred_ = false;              // a kept frame handed since the last kind-0 frame
    // then not here
    const bool flips_on_ = [] { const char* e = std::getenv("B3NATIVE_PACE1"); return !(e && *e && *e != '0'); }();
    // B3NATIVE_MOTION_DISPLAY: the frame joins and the flips kept for take_motion (under mm_); mt_ the loop's tag
    const bool motion_on_ = [] { const char* e = std::getenv("B3NATIVE_MOTION_DISPLAY"); return e && *e && *e != '0'; }();
    std::uint64_t mt_ = 0;
    std::mutex mm_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> mmap_;
    std::vector<FlipInfo> mflips_;
    void motion_map(std::uint64_t frame, std::uint64_t tag) {
        std::lock_guard<std::mutex> l(mm_);
        if (mmap_.size() < 4096) mmap_.emplace_back(frame, tag);
    }
    // the submitter's results and counters (under mu_)
    struct Sub {
        std::uint64_t jobs_ns = 0, draw_ns = 0, check_ns = 0, idle_ns = 0, frames = 0;
        bool ok = true, result_ready = false;
        int w = 0, h = 0;
    } sub_;
    struct Stats2 {
        std::uint64_t frames = 0, direct = 0, synced = 0, jobs = 0, job_bytes = 0, head_items = 0, own_items = 0, head_shared = 0, lent = 0;
        std::uint64_t shown0 = 0, vcount0 = 0, wall0 = 0, flips0 = 0, one0 = 0, kept = 0, reprojected = 0, replayed = 0;
        std::uint64_t copy_ns = 0, handoff_wait_ns = 0, sync_wait_ns = 0, period_ns = 0, periods = 0, last_handoff = 0;
        std::uint64_t sub_jobs_ns = 0, sub_draw_ns = 0, sub_check_ns = 0, sub_idle_ns = 0, sub_frames = 0;
        std::uint64_t list_run0 = 0, sub_run0 = 0;
        std::uint64_t lent_new = 0, lent_same = 0, head_copies = 0;
        // hand-offs by the frames in the pipe at their arrival (0 / 1 / 2), the hand-offs that waited (the longest
        // wait), the check frames that waited only for the check's drain, the free slots' heads let go
        std::uint64_t dq[3] = {0, 0, 0}, dwaits = 0, dwait_max_ns = 0, dcheck_drains = 0, dhead_freed = 0;
    } st_;
    std::pair<const char*, std::uint64_t> sync_names_[8] = {};
    // count_sync_tag; b3live/longframe.h: the switches read once; the window's (call, tag) rows
    const bool sync_tag_on_ = b3live::sync_tag_on();
    const bool lf_split_ = b3live::longframe_split_on();
    struct SyncTagRow {
        const char* what = nullptr;
        const char* tag = nullptr;
        std::uint64_t n = 0, wait_ns = 0;
    };
    static constexpr int kSyncTagRows = 24;
    SyncTagRow sync_tags_[kSyncTagRows] = {};
    std::uint64_t sync_tag_others_ = 0, sync_tag_others_ns_ = 0;
    unsigned checks_ = 0, checks_bad_ = 0;
    std::mutex mu_;
    std::condition_variable cv_, cv_done_;
    bool stop_ = false, joinable_ = false;
    int base_prio_ = 0, sub_prio_ = 0;
    unsigned sub_mask_set_ = 0;
    int builder_thid_ = 0;
    std::atomic<int> sub_thid_{0};
    int list_old_mask_ = -1;
#if defined(__vita__)
    pthread_t th_{};
#else
    std::thread th_;
#endif
};

}  // namespace b3replay

#endif
