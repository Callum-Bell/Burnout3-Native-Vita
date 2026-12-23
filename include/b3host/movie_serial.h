// movie_serial.h -- a movie picture handed to the feed by serial (b3host/movie_pictures.h) no longer also goes through the
// capture record as its 900 KB slot.
// B3PORT_SCENE_MOVIE_SERIAL (default 1; only with B3_FEED_MOVIE_LINEAR and B3_FEED_MOVIE_STAMP on): when the capture
// (hud_capture.cpp observe_video) hands a picture's linear image over by serial, it sets kSlotNotGrabbed in the VIDEO
// event's serial word and leaves the slot out of the poll's grabs; the feed (src/b3replay/hud.cpp kEvVideo) takes the image
// by serial and marks its picture as not in the slot, so a later picture made from the slot is built from its bytes. A
// picture not handed is grabbed whole. Only the record changes: guest RAM, the pictures and the game do not.
// A missed take (the image dropped first: the handed list holds 6): the feed keeps the last picture, counts it and sets
// regrab, and the capture's next picture is grabbed whole.
// B3_FEED_MOVIE_LINEAR_CHECK=1 with this on: the capture keeps the last 8 handed pictures' strips (keep_strips) and the
// feed's check untiles those.
// B3NATIVE_MOVIE_NOGUEST (default 0; not exact: guest RAM differs): platform_movie.cpp write_picture does not copy a picture
// with a linear image into the guest's slot; the capture and the feed have it by reference. RAM hashes then differ;
// B3PORT_SCENE_MOVIE_DIRECT_CHECK must be off.
#ifndef B3HOST_MOVIE_SERIAL_H
#define B3HOST_MOVIE_SERIAL_H

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace b3host {

constexpr std::uint32_t kSlotNotGrabbed = 0x80000000u;   // in the VIDEO event's serial word (serials stay below)

inline bool movie_serial_only_on() {
    static const bool on = [] {
        const auto zero = [](const char* name) { const char* e = std::getenv(name); return e && *e == '0'; };
        return !zero("B3PORT_SCENE_MOVIE_SERIAL") && !zero("B3_FEED_MOVIE_LINEAR") && !zero("B3_FEED_MOVIE_STAMP");
    }();
    return on;
}
inline bool movie_noguest_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_NOGUEST"); return e && *e && *e != '0'; }();
    return on;
}
inline bool movie_linear_check_on() {   // (src/b3replay/hud.cpp's B3_FEED_MOVIE_LINEAR_CHECK)
    static const bool on = [] { const char* e = std::getenv("B3_FEED_MOVIE_LINEAR_CHECK"); return e && *e && *e != '0'; }();
    return on;
}

struct MovieSerialOnly {
    std::atomic<bool> regrab{false};                  // the feed missed a take: the capture's next picture grabbed whole
    std::atomic<std::uint64_t> handed{0}, grabbed{0}, missed{0}, noguest{0};
    std::mutex mu;
    std::vector<std::pair<std::uint32_t, std::shared_ptr<const std::vector<std::uint8_t>>>> strips;   // (the check only)
    void keep_strips(std::uint32_t serial, std::shared_ptr<const std::vector<std::uint8_t>> buf) {
        std::lock_guard<std::mutex> l(mu);
        for (const auto& s : strips)
            if (s.first == serial) return;
        if (strips.size() >= 8) strips.erase(strips.begin());
        strips.emplace_back(serial, std::move(buf));
    }
    std::shared_ptr<const std::vector<std::uint8_t>> strips_of(std::uint32_t serial) {
        std::lock_guard<std::mutex> l(mu);
        for (const auto& s : strips)
            if (s.first == serial) return s.second;
        return nullptr;
    }
};
inline MovieSerialOnly*& movie_serial_only_shared() {   // (as movie_pictures_shared: the program's, handed to the library)
    static MovieSerialOnly* p = nullptr;
    return p;
}
inline MovieSerialOnly& movie_serial_only() {
    static MovieSerialOnly s;
    MovieSerialOnly* const p = movie_serial_only_shared();
    return p ? *p : s;
}

}  // namespace b3host

#endif
