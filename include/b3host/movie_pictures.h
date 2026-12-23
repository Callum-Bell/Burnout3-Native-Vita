// movie_pictures.h -- the movie pictures the platform wrote into guest RAM, by guest address, with the host buffer they were
// copied from (platform_movie.cpp's sceMpegGetPicture: a buffer never written again while held). The scene capture's movie
// grab (hud_capture.cpp observe_video) takes that buffer by reference instead of copying the guest's 900 KB again. The game
// writes a picture slot only through sceMpegGetPicture, so the guest bytes are the buffer's until the next picture into
// that slot; a movie created, reset or deleted clears every entry. B3PORT_SCENE_MOVIE_DIRECT_CHECK=1 compares at each use.
// Header-only: one registry per program.
// B3NATIVE_MOVIE_LINEAR (default 1): an entry may also carry the worker's linear RGBA image (mpeg2_decoder.h
// Mpeg2Picture::linear) and a serial; the capture hands it over by serial and the feed takes it (src/b3replay/hud.cpp),
// so the renderer uploads only on a new picture.
// B3NATIVE_MPEG_NOSTRIPS (b3host/movie_strips.h): an entry may hold a source of the strips instead of the buffer (buf null):
// the strips made on first use (Entry::strips()).
#ifndef B3HOST_MOVIE_PICTURES_H
#define B3HOST_MOVIE_PICTURES_H

#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "b3host/movie_image.h"    // the linear image's type
#include "b3host/movie_strips.h"   // the strips made on first use

namespace b3host {

struct MoviePictures {
    struct Entry {
        std::uint32_t bytes = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> buf;
        MovieImagePtr linear;
        std::uint32_t serial = 0;
        int mbw = 0, mbh = 0;                                      // the linear image's macroblocks
        MovieStripsSourcePtr src;                                  // the strips' source when buf is null
        // the buffer, or the source's strips, made now if not yet (null: none)
        std::shared_ptr<const std::vector<std::uint8_t>> strips() const { return buf ? buf : src ? src->get() : nullptr; }
        bool holds(std::uint32_t n) const { return buf ? buf->size() == n : src && src->bytes() == n; }
    };
    struct Handed {   // an image the capture put in a VIDEO event, until the feed takes it
        std::uint32_t serial = 0;
        int mbw = 0, mbh = 0;
        MovieImagePtr px;
    };
    std::mutex mu;
    std::map<std::uint32_t, Entry> at;   // by guest address (cached mirror, 0x0FFFFFFF)
    std::vector<Handed> handed;          // oldest first (at most kHanded)
    std::uint32_t serials = 0;
    static constexpr std::size_t kHanded = 6;

    // (src, the strips' source, when buf is null)
    void put(std::uint32_t addr, std::uint32_t bytes, std::shared_ptr<const std::vector<std::uint8_t>> buf,
             MovieImagePtr linear = nullptr, int mbw = 0, int mbh = 0, MovieStripsSourcePtr src = nullptr) {
        std::lock_guard<std::mutex> l(mu);
        if (buf ? buf->size() == bytes : src && src->bytes() == bytes) {
            Entry& e = at[addr & 0x0FFFFFFFu];
            const bool same = buf ? e.buf == buf : e.src == src;
            e.bytes = bytes;
            e.src = buf ? nullptr : std::move(src);
            e.buf = std::move(buf);
            if (linear && linear->size() == bytes && mbw > 0 && mbh > 0 && std::uint32_t(mbw * mbh) * 1024u == bytes) {
                if (!same || e.linear != linear) e.serial = ++serials ? serials : ++serials;   // (never 0)
                e.linear = std::move(linear);
                e.mbw = mbw;
                e.mbh = mbh;
            } else {
                e.linear.reset();
                e.serial = 0;
            }
        } else at.erase(addr & 0x0FFFFFFFu);
    }
    // the entry for addr / bytes (false: none)
    bool get_entry(std::uint32_t addr, std::uint32_t bytes, Entry& out) {
        std::lock_guard<std::mutex> l(mu);
        const auto it = at.find(addr & 0x0FFFFFFFu);
        if (it == at.end() || it->second.bytes != bytes || !it->second.holds(bytes)) return false;
        out = it->second;
        return true;
    }
    // the capture: e's image handed over for the feed; its serial for the event (0: none)
    std::uint32_t hand(const Entry& e) {
        if (!e.linear || !e.serial) return 0;
        std::lock_guard<std::mutex> l(mu);
        for (const Handed& h : handed)
            if (h.serial == e.serial) return e.serial;
        if (handed.size() >= kHanded) handed.erase(handed.begin());
        handed.push_back(Handed{e.serial, e.mbw, e.mbh, e.linear});
        return e.serial;
    }
    // the feed: the image of `serial` (null: not handed, dropped, or not that size); the older ones are dropped (the
    // feed takes the events in the capture's order)
    MovieImagePtr take(std::uint32_t serial, int mbw, int mbh) {
        std::lock_guard<std::mutex> l(mu);
        MovieImagePtr px;
        std::size_t k = 0;
        for (; k < handed.size(); ++k)
            if (handed[k].serial == serial) {
                if (handed[k].mbw == mbw && handed[k].mbh == mbh) px = handed[k].px;
                break;
            }
        if (k < handed.size()) handed.erase(handed.begin(), handed.begin() + std::ptrdiff_t(k));   // (this one stays: a repeat)
        return px;
    }
    void drop(std::uint32_t addr) {
        std::lock_guard<std::mutex> l(mu);
        at.erase(addr & 0x0FFFFFFFu);
    }
    // the handed images the feed did not take (take() keeps the last one taken: a repeat) dropped; returns how many.
    // A later take of their serials finds none (the feed then makes the picture from the image's slot: the same
    // pixels).
    std::size_t drop_handed() {
        std::lock_guard<std::mutex> l(mu);
        const std::size_t n = handed.size();
        handed.clear();
        return n;
    }
    void clear() {
        std::lock_guard<std::mutex> l(mu);
        at.clear();   // (the handed images stay: the feed may not have taken them yet; they are what was shown)
    }
    // the buffer whose first `bytes` bytes are the guest's at addr now (null: none known)
    // (a source's strips made here, outside the lock)
    std::shared_ptr<const std::vector<std::uint8_t>> get(std::uint32_t addr, std::uint32_t bytes) {
        MovieStripsSourcePtr src;
        {
            std::lock_guard<std::mutex> l(mu);
            const auto it = at.find(addr & 0x0FFFFFFFu);
            if (it == at.end() || it->second.bytes != bytes || !it->second.holds(bytes)) return nullptr;
            if (it->second.buf) return it->second.buf;
            src = it->second.src;
        }
        return src->get();
    }
};
// B3PORT_SCENE_MOVIE_DIRECT
inline bool movie_direct_on() {
    static const bool on = [] { const char* e = std::getenv("B3PORT_SCENE_MOVIE_DIRECT"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_MOVIE_LINEAR
inline bool movie_linear_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_LINEAR"); return !(e && *e == '0'); }();
    return on;
}
// One registry for a program and a library it loads that does not see its symbols (the PC's native_play and
// libb3render.so, dlopen'ed RTLD_LOCAL): the program hands its own over before the renderer starts (scene_capture.cpp
// open_render -> b3r_share_movies). The Vita links one program: nothing to share.
inline MoviePictures*& movie_pictures_shared() {
    static MoviePictures* p = nullptr;
    return p;
}
inline MoviePictures& movie_pictures() {
    static MoviePictures r;
    MoviePictures* const p = movie_pictures_shared();
    return p ? *p : r;
}

}  // namespace b3host

#endif
