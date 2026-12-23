// safemode.h -- safe mode of the native game's window (docs/remaster-features.md §8: when the chosen settings make the game
// unstable, it launches with the settings turned right down).
// A run state file beside the user's settings (`run_state.ini`) says whether the last window run is still marked running and
// how many runs in a row did not end cleanly. A run that never reached its clean end leaves `running = 1`; the next start
// counts it. After two such runs in a row (or with --safe-mode / B3_SAFE_MODE=1, or the launcher's "start in safe mode") the
// game starts with safe settings for that run only (the user's file is not rewritten). A clean end clears the count.
// Safe settings touch the display and quality only (the Low preset, no MSAA, no HD pack, a window, vsync, the default
// latency), never the game.
#ifndef B3SETTINGS_SAFEMODE_H
#define B3SETTINGS_SAFEMODE_H

#include <string>
#include <string_view>

#include "b3settings/settings.h"

namespace b3settings {

constexpr int kSafeModeAfter = 2;   // unclean runs in a row before safe mode

struct RunState {
    bool running = false;   // the last run started and has not ended cleanly (yet)
    int unclean = 0;        // runs in a row that did not end cleanly
    bool operator==(const RunState&) const = default;
};

std::string run_state_to_ini(const RunState& r);
RunState run_state_from_ini(std::string_view text);   // unknown keys ignored, bad values: the defaults
RunState load_run_state(const std::string& path);      // a missing file: the defaults
bool save_run_state(const std::string& path, const RunState& r);

// The decision at a start: the state to write while this run lasts (running, with the previous run counted when it
// never ended cleanly) and whether this run starts in safe mode.
struct StartDecision {
    RunState now;
    bool safe = false;
    bool forced = false;   // asked for (--safe-mode), not the count
};
StartDecision start_run(const RunState& previous, bool force_safe);
// The state a clean end writes
inline RunState clean_end() { return RunState{}; }

// The guest RAM guards in safe mode: asked for (--safe-mode, B3_SAFE_MODE=1) starts with them off; the automatic one keeps
// them on unless the previous run's log shows a "guest memory overrun". The reason NativeBackend logs ("guest RAM guards:
// off (<reason>)"); empty: on. (B3_GUEST_GUARDS=0 turns them off in any run.)
constexpr const char* kGuardsOffAsked = "safe mode";
constexpr const char* kGuardsOffOverrun = "safe mode after a guest memory overrun";
std::string safe_mode_guards_off(const StartDecision& d, bool last_run_overrun);
// true when the run log at `path` (UTF-8) shows a guest memory overrun (see above); a missing file: false
bool log_shows_guard_overrun(const std::string& path);

// The user's settings lowered for a safe start (display and quality only)
Settings safe_settings(Settings s);

}  // namespace b3settings

#endif
