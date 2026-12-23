// movie_image.h -- the movie worker's linear RGBA image (Mpeg2Picture::linear, the feed's HudPicture::ext) as its own type,
// so its bytes can live where the GPU samples them in place.
// B3NATIVE_MOVIE_ZEROCOPY (default 1; 0: always the heap): an image is made in a block the platform hands out
// (movie_image_pool(): the Vita's GXM device, b3gfx_gxm.cpp) when one is free, else on the heap. Once written, the worker
// has the bytes put in memory for the GPU (clean(); false: not gpu_ready(), the renderer copies it) before the picture is
// published; the renderer references a gpu_ready() image as the texture (Device::update_texture_ref), and the device keeps
// it alive until the GPU showed the last frame that sampled it. Without the platform's hooks (the PC) every image is on
// the heap. An image is never written again while anyone other than the decoder's pool holds it.
// The side fill (B3NATIVE_MOVIE_FILL, default 1): after the image, in the same block, fill_blur's (w / 8) x (h / 8) RGBA
// bytes, made by the worker (b3host/movie_fill.h) and cleaned with the image; fill_ready() once made.
#ifndef B3HOST_MOVIE_IMAGE_H
#define B3HOST_MOVIE_IMAGE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

namespace b3host {

// the platform's blocks (set once by the platform; any thread may read them)
struct MovieImagePool {
    std::atomic<void* (*)(std::size_t)> get{nullptr};              // a block of at least n bytes, 4 KB aligned (null: none free)
    std::atomic<void (*)(void*)> put{nullptr};                     // a block back
    std::atomic<bool (*)(void*, std::size_t)> clean{nullptr};      // the bytes to memory for the GPU (false: not done)
    std::atomic<std::uint64_t> made{0}, heap{0}, cleaned{0}, unclean{0};   // images in blocks / on the heap; cleans
    // B3NATIVE_MOVIE_GPUCSC: pictures handed over as planes; converted on the CPU (why: not mapped, a size not a multiple of 16,
    // the box sums not all from the registers); the worker's reference checks (=2) and differences
    std::atomic<std::uint64_t> planes{0}, planes_cpu{0}, ref_checked{0}, ref_differ{0};
};
inline MovieImagePool& movie_image_pool() {
    static MovieImagePool p;
    return p;
}
// B3NATIVE_MOVIE_ZEROCOPY: 0 off, 1 (default) on
inline int movie_zerocopy() {
    static const int v = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY"); return e && *e ? std::atoi(e) : 1; }();
    return v;
}
// B3NATIVE_MOVIE_FILL: 0 off, 1 (default) on: the worker makes each picture's side fill.
// B3NATIVE_MOVIE_GPUCSC (default 0; 2: + the worker's check of the reference conversion): an image may hold the picture's
// Y / Cb / Cr planes instead of RGBA (set_planes: Y w x h, then Cb, then Cr, (w / 2) x (h / 2) each, packed from data();
// the side fill after); the renderer converts them on the GPU (Device::update_texture_yuv; b3host/movie_csc.h on the CPU)
inline int movie_gpucsc() {
    static const int v = [] { const char* e = std::getenv("B3NATIVE_MOVIE_GPUCSC"); return e && *e ? std::atoi(e) : 0; }();
    return v;
}
inline bool movie_fill_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_FILL"); return !(e && *e == '0'); }();
    return on;
}

class MovieImage {
public:
    explicit MovieImage(std::size_t n) { alloc(n); }
    ~MovieImage() { release(); }
    MovieImage(const MovieImage&) = delete;
    MovieImage& operator=(const MovieImage&) = delete;

    std::uint8_t* data() { return ext_ ? ext_ : heap_.data(); }
    const std::uint8_t* data() const { return ext_ ? ext_ : heap_.data(); }
    std::size_t size() const { return n_; }
    bool mapped() const { return ext_ != nullptr; }             // in a platform block
    bool gpu_ready() const { return ext_ != nullptr && ready_; }   // ... and cleaned since its last write: sample in place
    // the side fill: fill_bytes() bytes right after the image (16-byte aligned: n is a multiple of 1024)
    std::size_t fill_bytes() const { return n_ / 64u; }
    std::uint8_t* fill_data() { return data() + n_; }
    const std::uint8_t* fill_data() const { return data() + n_; }
    bool fill_ready() const { return fill_w_ > 0; }
    int fill_w() const { return fill_w_; }
    int fill_h() const { return fill_h_; }
    std::uint8_t fill_amin() const { return fill_amin_; }
    // the image holds the planes of a pw x ph picture (B3NATIVE_MOVIE_GPUCSC), not its RGBA
    bool planes() const { return planes_w_ > 0; }
    int planes_w() const { return planes_w_; }
    int planes_h() const { return planes_h_; }
    void set_planes(int w, int h) { planes_w_ = w; planes_h_ = h; }   // (the worker, before clean())
    void set_fill(int w, int h, std::uint8_t amin) {   // the worker, the fill written (before clean())
        fill_w_ = w;
        fill_h_ = h;
        fill_amin_ = amin;
    }
    // (the decoder's pool: every byte is written again after a resize; not ready until cleaned again, no fill)
    void resize(std::size_t n) {
        ready_ = false;
        fill_w_ = fill_h_ = 0;
        planes_w_ = planes_h_ = 0;
        if (n == n_) return;
        if (ext_ && n + n / 64u <= cap_) { n_ = n; return; }
        release();
        alloc(n);
    }
    void reuse() { ready_ = false; fill_w_ = fill_h_ = 0; planes_w_ = planes_h_ = 0; }   // (the decoder's pool, the same size: written again)
    // the decoder, after its last write (every writer drained): the bytes (and the fill) to memory for the GPU
    bool clean() {
        ready_ = false;
        if (!ext_) return false;
        MovieImagePool& p = movie_image_pool();
        auto* f = p.clean.load(std::memory_order_acquire);
        ready_ = f && f(ext_, n_ + (fill_ready() ? fill_bytes() : 0u));
        (ready_ ? p.cleaned : p.unclean).fetch_add(1, std::memory_order_relaxed);
        return ready_;
    }

private:
    void alloc(std::size_t n) {
        n_ = n;
        const std::size_t total = n + n / 64u;
        MovieImagePool& p = movie_image_pool();
        if (movie_zerocopy() > 0 && n > 0)
            if (auto* g = p.get.load(std::memory_order_acquire)) {
                ext_ = static_cast<std::uint8_t*>(g(total));
                if (ext_) {
                    cap_ = total;
                    p.made.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        heap_.resize(total);
        p.heap.fetch_add(1, std::memory_order_relaxed);
    }
    void release() {
        if (ext_) {
            if (auto* f = movie_image_pool().put.load(std::memory_order_acquire)) f(ext_);
            ext_ = nullptr;
        }
        std::vector<std::uint8_t>().swap(heap_);
        n_ = cap_ = 0;
        ready_ = false;
        fill_w_ = fill_h_ = 0;
        planes_w_ = planes_h_ = 0;
    }
    std::vector<std::uint8_t> heap_;
    std::uint8_t* ext_ = nullptr;
    std::size_t n_ = 0, cap_ = 0;
    bool ready_ = false;
    int fill_w_ = 0, fill_h_ = 0;
    std::uint8_t fill_amin_ = 0;
    int planes_w_ = 0, planes_h_ = 0;
};
using MovieImagePtr = std::shared_ptr<const MovieImage>;

}  // namespace b3host

#endif
