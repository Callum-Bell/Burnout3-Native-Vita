// soak_driver.h -- SOAK-1: a menu driver for soak and coverage runs: many events back to back, each one SINGLE EVENT >
// <mode> > REGION / TRACK > the default car > the event
// 0x01E94EF0, the loading screen 0x01E9583C, the pause page 0x01E94C94 (QUIT its last row: Down x8 clamps there, then
// the confirm's YES: Up, Left, Cross), the race on page 0 (the pre-race page 0x01E9584C first).
#ifndef B3NATIVE_SOAK_DRIVER_H
#define B3NATIVE_SOAK_DRIVER_H

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace b3native {

struct SoakView {                 // this VBlank's reads (native_play)
    std::uint32_t page = 0;       // the current page word & 0x01FFFFFF
    bool loading = false;         // the loading screen is up
    int mode_sel = -1;            // SELECT MODE +8 (valid on that page)
    int mode_rows = -1;           // SELECT MODE +4
    int opt_mode = -1;            // SELECT OPTIONS +0x20 (valid on that page)
    int opt_row = -1;             // SELECT OPTIONS +0x24 (u16: the cursor row; +0x26 the rows)
    int region = -1, regions = -1, entry = -1, entries = -1;   // SELECT OPTIONS +0x6B4 / +0xEC / +0x6B8 / +0x1E0
};

class SoakDriver {
public:
    static constexpr std::uint32_t kSelectMode = 0x01E94E4Cu, kOptions = 0x01E96F78u, kCarSelect = 0x01E94EF0u;
    static constexpr std::uint32_t kPause = 0x01E94C94u, kPreRace = 0x01E9584Cu;
    static constexpr std::uint32_t kCrashSelect = 0x01E97F38u;   // CRASH's junction page (from a run's log)
    // SDL scancodes (input_keys.cpp default_key_map): Z = Cross, Escape = Start, arrows
    static constexpr int kCross = 29, kStart = 41, kUp = 82, kDown = 81, kLeft = 80, kRight = 79;

    struct Target { int row = 0, region = 1, lo = 1, hi = -1; };   // hi -1: to the region's last entry
    struct Key { int scancode; int down; };

    static std::unique_ptr<SoakDriver> from_env() {
        const char* e = std::getenv("B3NATIVE_SOAK");
        if (!e || !*e) return nullptr;
        auto d = std::make_unique<SoakDriver>();
        d->targets_ = parse(e);
        if (d->targets_.empty()) {
            std::printf("native_play: SOAK (B3NATIVE_SOAK \"%s\"): no target read: off\n", e);
            return nullptr;
        }
        if (const char* r = std::getenv("B3NATIVE_SOAK_RACE_VB"); r && *r) d->race_vb_ = std::max(300, std::atoi(r));
        if (const char* r = std::getenv("B3NATIVE_SOAK_END_VB"); r && *r) d->end_vb_ = std::max(60, std::atoi(r));
        d->entry_ = d->targets_[0].lo;
        std::printf("native_play: SOAK-1 driver (B3NATIVE_SOAK \"%s\"): %zu targets, %d VBlanks of each event, then START > QUIT\n", e,
                    d->targets_.size(), d->race_vb_);
        std::fflush(stdout);
        return d;
    }

    static std::vector<Target> parse(const std::string& s) {
        std::vector<Target> out;
        std::size_t a = 0;
        while (a < s.size()) {
            std::size_t b = s.find(',', a);
            if (b == std::string::npos) b = s.size();
            const std::string t = s.substr(a, b - a);
            a = b + 1;
            Target x;
            char hi[16] = {0};
            int lo = 1;
            if (std::sscanf(t.c_str(), "%d:%d:%d-%15s", &x.row, &x.region, &lo, hi) >= 3) {
                x.lo = lo;
                x.hi = hi[0] == 0 ? (t.find('-') == std::string::npos ? lo : -1) : (hi[0] == '*' ? -1 : std::atoi(hi));
            } else if (std::sscanf(t.c_str(), "%d:%d:*", &x.row, &x.region) == 2) {
                x.lo = 1;
                x.hi = -1;
            } else {
                continue;
            }
            if (x.row < 0 || x.row > 9 || x.region < 0 || x.region > 9 || x.lo < 0) continue;
            out.push_back(x);
        }
        return out;
    }

    // One VBlank: the keys to apply now (presses and releases). finished(): the run may end.
    std::vector<Key> step(std::uint64_t v, const SoakView& s) {
        std::vector<Key> keys;
        v_ = v;
        // releases due
        for (std::size_t i = 0; i < held_.size();)
            if (held_[i].second <= v) {
                keys.push_back({held_[i].first, 0});
                held_.erase(held_.begin() + std::ptrdiff_t(i));
            } else {
                ++i;
            }
        if (s.page != page_) {   // every page change, for the log's reader
            say("page %08X%s (was %08X, %llu VBlanks)", unsigned(s.page), s.loading ? " (loading screen)" : "", unsigned(page_),
                static_cast<unsigned long long>(v - page_from_));
            page_ = s.page;
            page_from_ = v;
        }
        const std::uint64_t on_page = v - page_from_;
        if (done_ || v < next_) return keys;
        switch (st_) {
        case St::List:   // SELECT MODE: the target's row, then Cross
            if ((s.page == kOptions || s.page == kCarSelect) && !s.loading && on_page > 120) {   // (after a failure) Back
                press(42, 120);   // Backspace = Triangle
                break;
            }
            if (s.page != kSelectMode || s.loading) {
                if (v - st_from_ > 3600 && !warned_) {
                    warned_ = true;
                    say("still waiting for SELECT MODE (page %08X)", unsigned(s.page));
                }
                break;
            }
            if (on_page < 90) break;
            if (cycle_from_ == 0) cycle_from_ = v;
            if (cur().row >= s.mode_rows && s.mode_rows > 0 && s.mode_rows <= 10) {
                say("SELECT MODE has %d rows: no row %d: skipping target", s.mode_rows, cur().row);
                next_target();
                if (have_target()) go(St::List);
                break;
            }
            if (row_ != cur().row && tries_ < 10) {   // the cursor by the driver's own count
                press(row_ < cur().row ? kDown : kUp, 45);
                row_ += row_ < cur().row ? 1 : -1;
                ++tries_;
                break;
            }
            say("cycle %d: SELECT MODE row %d of %d (+8 reads %d): Cross", cycle_ + 1, row_, s.mode_rows, s.mode_sel);
            rows_seen_ = s.mode_rows;
            press(kCross, 30);
            mode_checked_ = false;
            go(St::Options);
            break;
        case St::Options:   // SELECT OPTIONS: REGION, Down, TRACK, Cross
            if (s.page == kSelectMode && on_page > 300) {   // the Cross went nowhere: again
                if (++retries_ > 3) { fail("no SELECT OPTIONS after 3 Cross presses"); break; }
                go(St::List);
                break;
            }
            if (s.page == kCrashSelect && !s.loading && game_mode() == 3) {   // CRASH opens its junction page
                if (on_page < 120) break;
                say("cycle %d: CRASH's junction page %08X: Cross (its first junction)", cycle_ + 1, unsigned(s.page));
                mode_ = 3;
                press(kCross, 30);
                go(St::Car);
                break;
            }
            if (s.page != kOptions || s.loading) {
                if (v - st_from_ > 1200) fail("no SELECT OPTIONS 1200 VBlanks after SELECT MODE");
                break;
            }
            if (on_page < 60) break;
            if (!mode_checked_) {   // the row confirmed by the mode the page shows (rows 0-3 are modes 0-3; with
                                    // ELIMINATOR's row (5 rows) row 3 is mode 0 and row 4 CRASH: game_mode())
                if (cur().row <= 3 && s.opt_mode >= 0 && s.opt_mode <= 3 && s.opt_mode != game_mode()) {
                    say("cycle %d: SELECT OPTIONS shows mode %d, not row %d's: Back, the cursor counted from %d", cycle_ + 1, s.opt_mode,
                        cur().row, s.opt_mode);
                    row_ = s.opt_mode;
                    if (++mode_misses_ > 3) { fail("the mode row not reached"); break; }
                    press(42, 120);   // Backspace = Triangle: SELECT MODE again
                    go(St::List);
                    break;
                }
                mode_checked_ = true;
            }
            if (!down_done_) {
                if (s.opt_row > 0 && s.opt_row < 8) {   // the cursor below REGION (+0x24 readable): up to it first
                    if (++tries_ > 12) { fail("the cursor not back on REGION"); break; }
                    press(kUp, 40);
                    break;
                }
                if (s.region != cur().region) {
                    if (++tries_ > 10) { fail("REGION entry not reached"); break; }
                    press(s.region < cur().region ? kRight : kLeft, 40);
                    break;
                }
                if (cur().hi < 0 || cur().hi >= s.entries) {   // the region's last entry
                    if (cur().hi >= s.entries) say("TRACK entries %d of this region: the target's %d clipped", s.entries, cur().hi);
                    targets_[ti_].hi = s.entries - 1;
                }
                if (entry_ > cur().hi) {   // nothing left of this target
                    next_target();
                    if (!have_target()) break;
                    go(St::List);
                    break;
                }
                down_done_ = true;
                tries_ = 0;
                press(kDown, 40);   // the TRACK row
                break;
            }
            if (s.opt_row >= 0 && s.opt_row < 8 && s.opt_row != 1) {   // (+0x24 readable) the TRACK row is row 1
                if (++tries_ > 12) { fail("the cursor not on TRACK"); break; }
                press(s.opt_row < 1 ? kDown : kUp, 40);
                break;
            }
            if (s.entry != entry_) {
                if (++tries_ > 30) { fail("TRACK entry not reached"); break; }
                press(s.entry < entry_ ? kRight : kLeft, 40);
                break;
            }
            say("cycle %d: mode %d, REGION %d of %d, TRACK %d of %d (cursor row %d): Cross", cycle_ + 1, s.opt_mode, s.region, s.regions,
                s.entry, s.entries, s.opt_row);
            mode_ = s.opt_mode;
            press(kCross, 30);
            go(St::Car);
            break;
        case St::Car:   // the car select: the default car
            if (s.page == kOptions && on_page > 300) {   // the Cross went nowhere
                if (++retries_ > 3) { fail("no car select after 3 Cross presses"); break; }
                press(kCross, 30);
                page_from_ = v;
                break;
            }
            if (s.loading) { go(St::Load); load_from_ = v; break; }   // (a mode with no car select)
            if (s.page != kCarSelect) {
                if (v - st_from_ > 1200) fail("no car select / loading screen 1200 VBlanks after SELECT OPTIONS");
                break;
            }
            if (on_page < 120) break;
            say("cycle %d: car select: Cross", cycle_ + 1);
            press(kCross, 30);
            go(St::WaitLoad);
            break;
        case St::WaitLoad:
            if (s.loading) {
                go(St::Load);
                load_from_ = v;
                break;
            }
            if (v - st_from_ > 400) {
                if (++retries_ > 3) { fail("no loading screen after 3 Cross presses on the car select"); break; }
                if (s.page == kCarSelect) press(kCross, 30);
                st_from_ = v;
            }
            break;
        case St::Load:   // the event's loading screen
            if (s.loading) break;
            say("cycle %d: the loading screen gone after %llu VBlanks (page %08X): Cross held, %d VBlanks of the event", cycle_ + 1,
                static_cast<unsigned long long>(v - load_from_), unsigned(s.page), race_vb_);
            keys.push_back({kCross, 1});
            cross_held_ = true;
            race_from_ = v;
            weave_left_ = true;
            go(St::Race);
            next_ = 0;
            break;
        case St::Race: {
            const std::uint64_t in = v - race_from_;
            if (s.loading) {   // the event ended into a load (results skipped?) or a restart
                release_cross(keys);
                say("cycle %d: a loading screen %llu VBlanks into the event (page %08X before)", cycle_ + 1, static_cast<unsigned long long>(in),
                    unsigned(last_race_page_));
                go(St::Back);
                load_from_ = v;
                break;
            }
            if (s.page != 0 && s.page != kPreRace && s.page != kPause) {
                if (on_page >= 120 && in > 300) {   // a results page: the event ended by itself
                    release_cross(keys);
                    say("cycle %d: the event ended by itself %llu VBlanks in (page %08X): Cross until the menus", cycle_ + 1,
                        static_cast<unsigned long long>(in), unsigned(s.page));
                    go(St::Ended);
                }
                break;
            }
            last_race_page_ = s.page;
            if (mode_ == 3 && s.page == kPreRace && cross_held_ && in >= 200 && (in - 200) % 240 == 0) {
                keys.push_back({kCross, 0});   // CRASH's pre-race page waits for a press
                repress_ = v + 10;             // and pressed again): Cross let go, pressed again 10 VBlanks later
                say("cycle %d: CRASH: still on the pre-race page %llu VBlanks in: Cross let go and pressed again", cycle_ + 1,
                    static_cast<unsigned long long>(in));
            }
            if (repress_ && v >= repress_) {
                keys.push_back({kCross, 1});
                repress_ = 0;
            }
            if (in >= std::uint64_t(race_vb_)) {
                release_cross(keys);
                say("cycle %d: %llu VBlanks of the event: START", cycle_ + 1, static_cast<unsigned long long>(in));
                press(kStart, 10);
                go(St::Pause);
                next_ = v + 20;
                break;
            }
            if (in >= 400 && (in - 400) % 50 == 0) {   // the weave: 8-VBlank taps, Left first
                press(weave_left_ ? kLeft : kRight, 8);
                weave_left_ = !weave_left_;
                next_ = 0;
            }
            break;
        }
        case St::Pause:   // the pause page: Down x8 (QUIT, clamped), Cross, the confirm's YES (Up, Left, Cross)
            if (s.loading) { go(St::Back); load_from_ = v; break; }
            if (s.page == kSelectMode && quit_step_ > 8) {   // the quit's load (171 VBlanks) fell inside the
                cycle_done(s);                              // confirm's 200-VBlank wait: back on SELECT MODE already
                break;
            }
            if (s.page != kPause) {
                if (v - st_from_ > 150) {
                    if (++retries_ > 6) { fail("no pause page after 6 START presses"); break; }
                    say("cycle %d: no pause page (page %08X): START again", cycle_ + 1, unsigned(s.page));
                    press(kStart, 10);
                    st_from_ = v;
                    next_ = v + 20;
                }
                break;
            }
            if (on_page < 40) break;
            if (quit_step_ < 8) { press(kDown, 40); ++quit_step_; break; }
            if (quit_step_ == 8) { say("cycle %d: pause page: QUIT (Down x8), Cross, Up, Left, Cross", cycle_ + 1); press(kCross, 60); ++quit_step_; break; }
            if (quit_step_ == 9) { press(kUp, 60); ++quit_step_; break; }
            if (quit_step_ == 10) { press(kLeft, 60); ++quit_step_; break; }
            if (quit_step_ == 11) { press(kCross, 200); ++quit_step_; break; }
            // still on the pause page 200 VBlanks after the confirm: once more
            if (++retries_ > 3) { fail("the pause page stayed after 3 QUIT tries"); break; }
            say("cycle %d: still paused after the QUIT confirm: again", cycle_ + 1);
            quit_step_ = 0;
            break;
        case St::Ended:   // results pages: Cross every 150 VBlanks until a loading screen or SELECT MODE
            if (s.loading) { go(St::Back); load_from_ = v; break; }
            if (s.page == kSelectMode) { cycle_done(s); break; }
            if ((s.page == 0 || s.page == kPreRace) && on_page >= 60 && reenters_ < 2) {   // a page before the event
                ++reenters_;                                                                // (CRASH's training video): the event again
                say("cycle %d: in the event again after page %08X: Cross held, %d VBlanks", cycle_ + 1, unsigned(last_race_page_), race_vb_);
                keys.push_back({kCross, 1});
                cross_held_ = true;
                race_from_ = v;
                go(St::Race);
                next_ = 0;
                break;
            }
            if (++tries_ > 25) { fail("results pages: no way back after 25 Cross presses"); break; }
            press(kCross, 150);
            break;
        case St::Back:   // the loading screen back to the menus, then SELECT MODE
            if (s.loading) break;
            if (s.page == kSelectMode) {
                if (on_page >= 30) cycle_done(s);
                break;
            }
            if ((s.page == 0 || s.page == kPreRace) && mode_ == 3 && reenters_ < 2) {   // CRASH after its junction
                ++reenters_;                                                           // preview: the event itself, driven
                say("cycle %d: CRASH: in the event after the load (page %08X): Cross held, %d VBlanks", cycle_ + 1, unsigned(s.page), race_vb_);
                keys.push_back({kCross, 1});
                cross_held_ = true;
                race_from_ = v;
                weave_left_ = true;
                go(St::Race);
                next_ = 0;
                break;
            }
            if (s.page == 0 || s.page == kPreRace) {   // a restart, not a quit: drive it as the event again
                say("cycle %d: back in an event after the load (page %08X): START > QUIT again", cycle_ + 1, unsigned(s.page));
                go(St::Race);
                race_from_ = v - std::uint64_t(race_vb_) + 200;
                break;
            }
            if (on_page > 300 && v - st_from_ > 600) {   // another page (an autosave, a results page): Cross
                if (++tries_ > 20) { fail("no SELECT MODE after the event"); break; }
                say("cycle %d: page %08X after the event: Cross", cycle_ + 1, unsigned(s.page));
                press(kCross, 150);
            }
            break;
        case St::End:
            if (v - st_from_ >= std::uint64_t(end_vb_)) done_ = true;
            break;
        }
        for (const Key& k : pending_) keys.push_back(k);
        pending_.clear();
        return keys;
    }

    bool finished() const { return done_; }
    int cycles() const { return cycle_; }
    int failures() const { return failures_; }

private:
    enum class St { List, Options, Car, WaitLoad, Load, Race, Pause, Ended, Back, End };
    const Target& cur() const { return targets_[ti_]; }
    int game_mode() const {   // the game's Single Event mode of the target's row
        const int r = cur().row;
        if (rows_seen_ == 5) return r == 3 ? 0 : r == 4 ? 3 : r;
        return r;
    }
    void say(const char* fmt, ...) {
        char line[400];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        std::printf("native_play: VBlank %llu: SOAK %s\n", static_cast<unsigned long long>(v_), line);
        std::fflush(stdout);
    }
    void press(int sc, int gap, int len = 10) {   // a press of len VBlanks; nothing else for gap VBlanks
        pending_.push_back({sc, 1});
        held_.push_back({sc, v_ + std::uint64_t(len)});
        next_ = v_ + std::uint64_t(gap);
    }
    void release_cross(std::vector<Key>& keys) {
        if (cross_held_) keys.push_back({kCross, 0});
        cross_held_ = false;
    }
    void go(St s) {
        st_ = s;
        st_from_ = v_;
        tries_ = 0;
        retries_ = 0;
        quit_step_ = 0;
        warned_ = false;
    }
    void next_target() {
        ++ti_;
        down_done_ = false;
        if (ti_ < targets_.size()) entry_ = targets_[ti_].lo;
    }
    void cycle_done(const SoakView& s) {
        ++cycle_;
        say("cycle %d done: mode %d, REGION %d TRACK %d; %llu VBlanks since SELECT MODE (page %08X)", cycle_, mode_, cur().region, entry_,
            static_cast<unsigned long long>(v_ - cycle_from_), unsigned(s.page));
        cycle_from_ = 0;
        down_done_ = false;
        mode_misses_ = 0;
        reenters_ = 0;
        ++entry_;
        if (cur().hi >= 0 && entry_ > cur().hi) next_target();
        if (have_target()) go(St::List);
    }
    bool have_target() {   // false: every target done, the run's end begins
        if (ti_ < targets_.size()) return true;
        say("all %d events done (%d failures): the run ends after %d VBlanks", cycle_, failures_, end_vb_);
        go(St::End);
        return false;
    }
    void fail(const char* why) {   // this target's current entry given up; back to SELECT MODE by Triangle presses
        ++failures_;
        say("FAILED cycle %d (%s), state %d, page %08X: Back, then the next entry", cycle_ + 1, why, int(st_), unsigned(page_));
        pending_.push_back({42, 1});   // Backspace = Triangle (Back)
        held_.push_back({42, v_ + 10});
        next_ = v_ + 120;
        ++entry_;
        if (cur().hi >= 0 && entry_ > cur().hi) next_target();
        down_done_ = false;
        mode_misses_ = 0;
        if (failures_ > 8) {
            say("the run ends: more than 8 failures");
            go(St::End);
            return;
        }
        if (have_target()) go(St::List);
    }

    std::vector<Target> targets_;
    std::size_t ti_ = 0;
    int entry_ = 1, mode_ = -1, row_ = 0, mode_misses_ = 0, rows_seen_ = -1, reenters_ = 0;   // row_: SELECT MODE's cursor as the driver counts it
    std::uint64_t repress_ = 0;   // the VBlank Cross goes down again (CRASH's pre-race page)
    int race_vb_ = 2400, end_vb_ = 600;
    St st_ = St::List;
    std::uint64_t v_ = 0, st_from_ = 0, next_ = 0, page_from_ = 0, load_from_ = 0, race_from_ = 0, cycle_from_ = 0;
    std::uint32_t page_ = 0xFFFFFFFFu, last_race_page_ = 0;
    int tries_ = 0, retries_ = 0, quit_step_ = 0, cycle_ = 0, failures_ = 0;
    bool down_done_ = false, cross_held_ = false, weave_left_ = true, done_ = false, warned_ = false, mode_checked_ = false;
    std::vector<Key> pending_;
    std::vector<std::pair<int, std::uint64_t>> held_;   // presses to release at a VBlank
};

}  // namespace b3native

#endif
