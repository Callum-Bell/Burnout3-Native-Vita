// training_voice.h -- the race training's narration in the player's language (djlang; docs/pc-settings.md).
#ifndef B3NATIVE_TRAINING_VOICE_H
#define B3NATIVE_TRAINING_VOICE_H

#include "hook_table.h"
#include "platform.h"

#include "b3host/host.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace b3native {

class TrainingVoice {
public:
    static constexpr b3host::gaddr kStartMovie = 0x00424750u;   // func_00424750(page, movie, flag, help text, duration)
    static constexpr std::uint32_t kEnglishTrC = 0xB, kEnglishTrD = 0x13;
    // The language's two training movies (TrC, TrD) for a disc code; false for a language without its own narration
    static bool movies(const std::string& code, std::uint32_t& trc, std::uint32_t& trd) {
        if (code == "FR") trc = 0xC, trd = 0x14;
        else if (code == "GE") trc = 0xD, trd = 0x15;
        else if (code == "IT") trc = 0xE, trd = 0x16;
        else if (code == "SP") trc = 0x10, trd = 0x18;
        else return false;
        return true;
    }
    // The movie the wrapped call starts instead of `movie`
    std::uint32_t map(std::uint32_t movie) const { return movie == kEnglishTrC ? trc_ : movie == kEnglishTrD ? trd_ : movie; }

    bool install(HookTable& hooks, const std::string& code) {
        if (!movies(code, trc_, trd_)) return false;
        if (!hooks.has_row(kStartMovie)) {
            std::fprintf(stderr, "training_voice: %08X is not native: the English narration\n", kStartMovie);
            return false;
        }
        instance() = this;
        if (!hooks.install("port:training_voice", {{kStartMovie, HookLayer::kPort, &call, &next_}})) {
            instance() = nullptr;
            return false;
        }
        code_ = code;
        std::printf("training_voice: the race training's narration in %s (TrC 0x%X for 0x%X, TrD 0x%X for 0x%X)\n", code.c_str(), trc_,
                    kEnglishTrC, trd_, kEnglishTrD);
        return true;
    }

private:
    static TrainingVoice*& instance() { static TrainingVoice* p = nullptr; return p; }
    static inline HookEntry next_ = nullptr;
    static void call(const b3host::CallArgs& a, b3host::CallResult& r) {
        const TrainingVoice* p = instance();
        const std::uint32_t movie = a.gpr[1].w[0];
        const std::uint32_t want = p ? p->map(movie) : movie;
        if (want == movie) return next_(a, r);
        b3host::CallArgs b = a;
        b.gpr[1].w[0] = want;
        b.gpr[1].w[1] = 0;
        std::printf("training_voice: VBlank %llu: training movie 0x%X -> 0x%X (%s)\n", static_cast<unsigned long long>(platform::vblank_count()),
                    movie, want, p->code_.c_str());
        std::fflush(stdout);
        next_(b, r);
    }
    std::uint32_t trc_ = 0, trd_ = 0;
    std::string code_;
};

}  // namespace b3native

#endif
