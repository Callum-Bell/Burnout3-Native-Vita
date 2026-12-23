// where the feed decoder's time goes. The decoder thread (livefeed.cpp's worker) publishes its current phase in g_phase
// (one store a phase, always on)
#pragma once

#include <cstdint>

namespace b3feedmark {

enum Phase : std::uint32_t {
    kIdle = 0,   // the worker's loop: waiting for records, or full
    kDelta,      // apply_record: the record's runs written into the image
    kConsts,     // decode_consts
    kVehicles,   // decode_tick: camera, track, vehicles (the per-vehicle decode)
    kAnim,       // decode_anim + game_draws
    kProps,      // decode_props
    kGame,       // decode_crash / lap / score / post
    kEffects,    // decode_effects (trails, shadows)
    kCoronas,    // decode_coronas
    kContact,    // decode_contact (scrapes, sparks, popcorn, particles)
    kHud,        // hud.decode
    kHost,       // settings / fonts / hold / menu / mod overlay / FE car
    kHand,       // the worker's handoff (model / texture additions, the queue)
    kCount
};
inline constexpr const char* kName[kCount] = {"idle", "delta", "consts", "vehicles", "anim", "props", "game",
                                              "effects", "coronas", "contact", "hud", "host", "hand"};

extern volatile std::uint32_t g_phase;
extern volatile int g_tid;   // the decoder thread's kernel id (Vita; 0: none yet)

// B3_FEED_SPLIT: the per-record phase timer (capture.cpp); with it, Image::read's calls and bytes counted by phase
extern const bool g_split;
inline bool split_on() { return g_split; }
extern std::uint64_t g_reads, g_read_bytes;   // the decoder thread's (counted only with B3_FEED_SPLIT)
void split_mark(Phase p);   // the phase before ends here
inline void mark(Phase p) {
    g_phase = p;
    if (split_on()) split_mark(p);
}
void split_begin();            // a record starts (phase kDelta)
void split_end(bool race);     // the record's phases folded into the race / other totals
void split_report(const char* name, bool final);   // the summary line(s)

}  // namespace b3feedmark
