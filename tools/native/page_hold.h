// page_hold.h -- when native_play withholds the pad from the game for the PC SETTINGS page, on the game's VBlank grid
// (online-det).
#ifndef B3NATIVE_PAGE_HOLD_H
#define B3NATIVE_PAGE_HOLD_H

#include <cstdint>

namespace b3native {

class PageHold {
public:
    // A DualShock 2 report (platform_dbc.cpp layout: buttons in bytes 0-1, active low; sticks in 2-5, 0x80 centre) with
    // no button down and the sticks within 0x40 of the centre (the page takes a stick past that as the D-pad).
    static bool released(const std::uint8_t* s) {
        if (s[0] != 0xFF || s[1] != 0xFF) return false;
        for (int k = 2; k < 6; ++k)
            if (s[k] < 0x80 - 0x40 || s[k] > 0x80 + 0x40) return false;
        return true;
    }
    // The buttons down in a report (bytes 0-1, active low): bit i = report bit i
    static std::uint16_t buttons_down(const std::uint8_t* s) { return std::uint16_t(~(unsigned(s[0]) | unsigned(s[1]) << 8) & 0xFFFFu); }
    static bool sticks_centred(const std::uint8_t* s) {
        for (int k = 2; k < 6; ++k)
            if (s[k] < 0x80 - 0x40 || s[k] > 0x80 + 0x40) return false;
        return true;
    }
    // B3NATIVE_PAGE_CLOSE_CAP (native_play, PLAY 1). On: after the close the pad goes back to the game once the buttons
    // down at the close are up and the sticks centred, or after kMaxCloseHold VBlanks, whichever comes first
    static constexpr int kMaxCloseHold = 20;
    void set_close_cap(bool on) { cap_ = on; }
    // The page was requested this VBlank (b3r_settings_open returned 1).
    void opened() {
        state_ = kRequested;
        mask_ = 0;
    }
    // Once per VBlank, after opened(): `active` the render thread's b3r_settings_active, `window` this VBlank's pad
    // sample from the window (null: none). True while the game must see a neutral pad.
    bool step(bool active, const std::uint8_t* window) {
        if (state_ == kRequested && active) state_ = kShown;
        if (state_ == kShown && !active) {
            state_ = kClosed;
            closed_n_ = 0;
            held_ = window ? buttons_down(window) : 0;
        }
        if (state_ == kClosed) {
            ++closed_n_;
            if (!cap_) {
                if (!window || released(window)) state_ = kIdle;
            } else {
                if (window) held_ &= buttons_down(window);   // (a key of the close let go: not waited for again)
                if (!window || (held_ == 0 && sticks_centred(window))) {
                    state_ = kIdle;
                } else if (closed_n_ >= kMaxCloseHold) {
                    state_ = kIdle;
                    mask_ = held_;   // withheld from the game until released (filter)
                    capped_ = true;
                }
            }
        }
        return state_ != kIdle || active;
    }
    bool holding() const { return state_ != kIdle; }
    // the game's report once the pad is back: a button still down from the close stays up for the game until the
    // window's report shows it released (then it is the game's again). Nothing without the cap or a mask.
    void filter(std::uint8_t* s) {
        if (!mask_) return;
        mask_ &= buttons_down(s);
        s[0] = std::uint8_t(s[0] | (mask_ & 0xFFu));
        s[1] = std::uint8_t(s[1] | (mask_ >> 8));
    }
    // the last close's hold in VBlanks (from the close to the pad given back), whether the cap ended it, and the
    // buttons it then withheld (filter)
    int closed_vblanks() const { return closed_n_; }
    bool capped() const { return capped_; }
    std::uint16_t masked() const { return mask_; }
    void clear_capped() { capped_ = false; }

private:
    enum State : std::uint8_t { kIdle, kRequested, kShown, kClosed };
    State state_ = kIdle;
    bool cap_ = false, capped_ = false;
    int closed_n_ = 0;
    std::uint16_t held_ = 0, mask_ = 0;
};

}  // namespace b3native

#endif
