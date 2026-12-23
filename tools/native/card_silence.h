// card_silence.h -- save1 (remaster-features): the card is the port's own save file (src/native/save_store.h; always
// present, formatted, roomy)
//   - func_00449F10: a progress box with a card text
//   - func_00449150: answers 2 (OK) once for that box, as a confirm press would.
#ifndef B3NATIVE_CARD_SILENCE_H
#define B3NATIVE_CARD_SILENCE_H

#include "b3host/call.h"
#include "b3host/host.h"
#include "fast_load.h"
#include "hook_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace b3native {

class CardSilence {
public:
    // Off with B3NATIVE_CARD_MESSAGES=1.
    static bool requested() {
        const char* e = std::getenv("B3NATIVE_CARD_MESSAGES");
        return !(e && e[0] == '1' && e[1] == 0);
    }
    // On the hook table's port layer (after PcMenu::install).
    bool install(HookTable& hooks);
    std::uint64_t hidden() const { return hidden_; }
    std::uint64_t confirmed() const { return confirmed_; }

    // GLOBALUS.BIN string ids [C DATA/GLOBALUS.BIN: count at +8, u32 offsets from 0x10, UTF-16]
    static bool progress(std::uint32_t id) {
        switch (id) {
        case 120:    // "Checking memory card (PS2) in MEMORY CARD slot 1. Do not remove ..." (network configuration)
        case 168:    // "Checking memory card (PS2) in MEMORY CARD slot 1.  Do not remove ..."
        case 169:    // "Loading save game data from memory card (PS2) ... Do not remove ..."
        case 171:    // "Saving game data to memory card (PS2) ... Do not remove ..."
        case 175:    // "Formatting memory card (PS2) ... Do not remove ..."
        case 2260:   // "Autosaving"
        case 2261:   // "Saving"
        case 2262:   // "Loading"
            return true;
        default:
            return false;
        }
    }
    static bool auto_ok(std::uint32_t id) {
        return id == 205 /* "Load successful" */ || id == 2256 /* "Save successful" */ || id == 2263 /* "Autosave successful" */;
    }
    static bool auto_yes(std::uint32_t id) { return id == 2257; /* "Would you like to save your profile?" */ }

private:
    static CardSilence*& instance() { static CardSilence* p = nullptr; return p; }
    static void show(const b3host::CallArgs& a, b3host::CallResult& r);
    static void answer(const b3host::CallArgs& a, b3host::CallResult& r);
    static void name_entered(const b3host::CallArgs& a, b3host::CallResult& r);

    void (*show_)(const b3host::CallArgs&, b3host::CallResult&) = nullptr;
    void (*answer_)(const b3host::CallArgs&, b3host::CallResult&) = nullptr;
    void (*name_entered_)(const b3host::CallArgs&, b3host::CallResult&) = nullptr;
    int pending_answer_ = -1;          // the answer func_00449150 gives next for a box not shown (-1: none)
    std::uint32_t pending_page_ = 0;   // the menu page current when it was hidden (only that page gets it)
    int naming_ = 0;                   // inside func_003F4160 (the NEW PROFILE name entered)
    std::uint64_t hidden_ = 0, confirmed_ = 0;
};

namespace card_silence_detail {
constexpr b3host::gaddr kMessage = 0x01E8F360u;                   // the message component [C every card page]
constexpr b3host::gaddr kShow = 0x00449F10u, kAnswer = 0x00449150u;
constexpr b3host::gaddr kNameEntered = 0x003F4160u;               // [C] the NEW PROFILE page: the name entered -> 2257
inline std::uint32_t current_page() { return b3host::load<std::uint32_t>(kMenuCurrentPage) & 0x01FFFFFFu; }
constexpr std::uint32_t kTypeProgress = 0, kTypeYesNo = 1, kTypeOk = 2, kAnswerYes = 0, kAnswerOk = 2;
inline u_long128 reg(std::uint32_t v) { u_long128 q{}; q.w[0] = v; return q; }
}  // namespace card_silence_detail

inline bool CardSilence::install(HookTable& hooks) {
    using namespace card_silence_detail;
    const bool sp = hooks.has_row(kShow), ap = hooks.has_row(kAnswer);
    if (!sp || !ap) {
        std::fprintf(stderr, "card_silence: the message component's functions are not native (%d %d): card messages as retail\n",
                     sp, ap);
        return false;
    }
    // without the name step's row, "Would you like to save your profile?" is never answered (the game asks)
    const bool np = hooks.has_row(kNameEntered);
    if (!np) std::fprintf(stderr, "card_silence: the NEW PROFILE name step is not native: its save question is shown\n");
    std::vector<Hook> specs = {{kShow, HookLayer::kPort, &show, &show_}, {kAnswer, HookLayer::kPort, &answer, &answer_}};
    if (np) specs.push_back({kNameEntered, HookLayer::kPort, &name_entered, &name_entered_});
    std::string error;
    if (!hooks.install("port:card_silence", specs, &error)) {
        std::fprintf(stderr, "card_silence: %s: card messages as retail\n", error.c_str());
        return false;
    }
    instance() = this;
    std::printf("card_silence: memory card progress and save-confirmation messages hidden (B3NATIVE_CARD_MESSAGES=1: shown)\n");
    return true;
}

// func_00449F10(component, type, string id, buttons, ...)
inline void CardSilence::show(const b3host::CallArgs& a, b3host::CallResult& r) {
    using namespace card_silence_detail;
    CardSilence* p = instance();
    const b3host::gaddr self = a.gpr[0].w[0] & 0x01FFFFFFu;
    const std::uint32_t type = a.gpr[1].w[0], id = a.gpr[2].w[0];
    if (self == kMessage) {
        const bool hide_progress = type == kTypeProgress && progress(id);
        const bool hide_ok = type == kTypeOk && auto_ok(id);
        const bool hide_yes = type == kTypeYesNo && auto_yes(id) && p->naming_ > 0;   // the name step's only
        if (hide_progress || hide_ok || hide_yes) {
            p->pending_answer_ = hide_ok ? int(kAnswerOk) : hide_yes ? int(kAnswerYes) : -1;
            p->pending_page_ = current_page();
            ++p->hidden_;
            std::printf("card_silence: message %u (type %u) not shown%s\n", id, type,
                        hide_ok ? ", answered OK" : hide_yes ? ", answered YES" : "");
            std::fflush(stdout);
            r.v0 = reg(0);
            return;
        }
        p->pending_answer_ = -1;
        std::printf("card_silence: message %u (type %u) shown\n", id, type);   // the game's own (tools/native/save_check.sh reads it)
        std::fflush(stdout);
    }
    p->show_(a, r);
}

// func_00449150(component, pad, 1): the answer of a box not shown (OK / YES), once
inline void CardSilence::answer(const b3host::CallArgs& a, b3host::CallResult& r) {
    using namespace card_silence_detail;
    CardSilence* p = instance();
    if ((a.gpr[0].w[0] & 0x01FFFFFFu) == kMessage && p->pending_answer_ >= 0) {
        const int answer = p->pending_answer_;
        p->pending_answer_ = -1;
        // a YES only to the page that asked
        if (answer != int(kAnswerYes) || current_page() == p->pending_page_) {
            r.v0 = reg(static_cast<std::uint32_t>(answer));
            ++p->confirmed_;
            return;
        }
        // another page reads the component: the hidden question's page left without its answer; the YES is dropped
        std::printf("card_silence: a YES for page %08X dropped (page %08X asks)\n", p->pending_page_, current_page());
        std::fflush(stdout);
    }
    p->answer_(a, r);
}

// func_003F4160(page): the NEW PROFILE page's name step; when a name was entered it asks 2257 (show() answers it YES)
inline void CardSilence::name_entered(const b3host::CallArgs& a, b3host::CallResult& r) {
    CardSilence* p = instance();
    ++p->naming_;
    p->name_entered_(a, r);
    --p->naming_;
}

}  // namespace b3native

#endif
