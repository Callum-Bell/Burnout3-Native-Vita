// save_screens.h -- PC SETTINGS > SAVES > SAVE SCREENS: the AUTOSAVE page after a race is not shown.
//   - the display holds the picture of the page before it
//   - a paced run does not wait for real time during those VBlanks
#ifndef B3NATIVE_SAVE_SCREENS_H
#define B3NATIVE_SAVE_SCREENS_H

#include <cstdint>
#include <cstdlib>
#include "b3live/env_cache.h"   // STEP-CPU #2: B3NATIVE_HOOK_ENVCACHE

namespace b3native {

constexpr std::uint32_t kAutosavePage = 0x01E97DACu;   // [C] the card flow's page object func_00420A50 prepares

// The AUTOSAVE page is up: the page manager's current page word.
inline bool autosave_page_up(std::uint32_t current_page) { return (current_page & 0x01FFFFFFu) == kAutosavePage; }

// the card pages' message component (card_silence.h kMessage, D_01E8F360) shows a box: its +0xA byte [C every card
// page's setter hides the box before the next one when it is set].
constexpr std::uint32_t kMessageShown = 0x01E8F36Au;
inline bool message_box_up(std::uint8_t shown_byte) { return shown_byte != 0; }

// B3NATIVE_SAVE_SCREENS=show | hide (0 / 1); -1: not set (the setting decides)
inline int save_screens_env() {
    const char* e = B3_ENVC("B3NATIVE_SAVE_SCREENS");   // STEP-CPU #2: B3NATIVE_HOOK_ENVCACHE
    if (!e || !*e) return -1;
    return (e[0] == 's' || e[0] == 'S' || e[0] == '0') ? 0 : 1;
}

}  // namespace b3native

#endif
