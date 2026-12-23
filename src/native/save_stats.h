// save_stats.h -- the stats the game keeps in its own save, read back for the launcher's STATS page and `save_tool
// stats` (remaster-features "Local achievements and stats"), and a few local achievements worked out from them.
//   +0x0000 u32 version, 0x10 (the check returns "corrupt" for any other)
//   ...     the record tables and options (not decoded here)
//   +0xE374 CB3Profile[3], 0x49C bytes each (the three profiles of one save; the load check walks i * 0x49C from here)
//   +0xF148 u32 checksum: the 32-bit sum of the 0x3C52 words before it
//   +0x000 f32   save stamp (GetTimeStamp / SetTimeStamp, func_0013A560 / func_0013A570)
//   +0x008 u16[9] the name, UTF-16, NUL-terminated (func_0013B730 / func_0013B740: CopyN 9)
//   +0x040 u32   Burnout points (STATS row 1: func_0013B660; also event unlock thresholds, func_00138530)
//   +0x044 u32   crash damage total, clamped to 1,999,999,999 (row 2: func_0013B570 / func_0013B580)
//   +0x048 u32[67] race events per car
//   +0x154 u32[7] takedowns per car series, offline + online (func_0013B260)
#ifndef B3NATIVE_SAVE_STATS_H
#define B3NATIVE_SAVE_STATS_H

#include "save_formats.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace b3native::save {

inline constexpr std::size_t kGameSaveBytes = 61772;
inline constexpr std::uint32_t kGameSaveVersion = 0x10;
inline constexpr std::size_t kProfilesOffset = 0xE374, kProfileBytes = 0x49C, kChecksumOffset = 0xF148;
inline constexpr int kProfilesPerSave = 3;
// the options block's copy in the save (func_00421AF0: D_004F5040 at the card image's +0xE350, the file's +0xE334): the
// 44 songs' EA TRAX bits, then the other options; +0x37 the last song (D_004F5077; 0xFF: none)
inline constexpr std::size_t kOptionsOffset = 0xE334, kSongBits = 44, kLastSongOffset = kOptionsOffset + 0x37;
inline constexpr int kRaceEvents = 73, kCrashEvents = 100, kEvents = kRaceEvents + kCrashEvents;
inline constexpr int kSignatureTakedowns = 20, kHeadlines = 10, kCars = 67, kTracks = 36;

struct MedalCounts {
    int gold = 0, silver = 0, bronze = 0;
    int medals() const { return gold + silver + bronze; }
};

struct ProfileStats {
    int index = 0;                 // 0..2 in the save
    std::string name;              // UTF-8
    std::uint32_t burnout_points = 0, crash_damage = 0;
    std::uint32_t takedowns_offline = 0, takedowns_online = 0;
    std::uint32_t slams_offline = 0, slams_online = 0;
    std::uint32_t race_events_offline = 0, race_events_online = 0;
    std::uint32_t crash_events_offline = 0, crash_events_online = 0;
    float longest_oncoming_m = 0, longest_drift_m = 0;
    MedalCounts race, crash;       // over the 73 race and 100 crash events
    int signature_takedowns = 0, headlines = 0;
    int cars_driven = 0;           // cars with at least one race event
    std::uint64_t car_events = 0;  // race events summed over the cars

    std::uint64_t takedowns() const { return std::uint64_t{takedowns_offline} + takedowns_online; }
    std::uint64_t events_played() const {
        return std::uint64_t{race_events_offline} + race_events_online + crash_events_offline + crash_events_online;
    }
    MedalCounts all() const { return {race.gold + crash.gold, race.silver + crash.silver, race.bronze + crash.bronze}; }
};

// The profiles in use in the game's save file bytes (empty slots left out). nullopt (and *error) for a file that is not
// the game's save: wrong size, version or checksum (the game itself would not load it).
std::optional<std::vector<ProfileStats>> decode_game_save(const std::uint8_t* bytes, std::size_t size, std::string* error = nullptr);
// The same from card directories (the game's save among them: save_formats.h game_save).
std::optional<std::vector<ProfileStats>> decode_game_save(const Directories& dirs, std::string* error = nullptr);
// From any file or folder save_formats.h read_any takes (.sav, .psu, .max, a card image, a folder card).
std::optional<std::vector<ProfileStats>> read_profile_stats(const std::filesystem::path& p, std::string* error = nullptr);

// ---- local achievements: worked out from the stats alone ----
struct Achievement {
    const char* id;
    const char* title;
    const char* description;
    std::uint64_t progress = 0, target = 1;
    bool unlocked() const { return progress >= target; }
};
std::vector<Achievement> achievements(const ProfileStats& s);

std::string group_digits(std::uint64_t v);
// A text report of a save's profiles and their achievements (save_tool stats).
std::string format_stats(const std::vector<ProfileStats>& profiles);

}  // namespace b3native::save

#endif
