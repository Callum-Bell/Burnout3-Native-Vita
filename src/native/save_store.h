// save_store.h -- the user's save folder (remaster-features): one .sav per profile slot, the active slot, the old the
// older folder layout read and migrated, export and import (src/native/save_formats.h holds the formats).
//   profile-<N>.sav     slot N's card (N 1..5), written by the port whenever the game saved
//   active-slot.txt     the slot the card shows (1 when missing)
//   profile-<N>/        the older folder layout (profile-N/BASLUS-21050/...): read when profile-<N>.sav is absent
#ifndef B3NATIVE_SAVE_STORE_H
#define B3NATIVE_SAVE_STORE_H

#include "save_formats.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace b3native::save {

// The per-user data folder the port's settings live in (pc_settings.ini and the rest): b3io::user_dir()
// (include/b3port/user_dir.h)
std::filesystem::path user_data_dir();
// user_data_dir() / "saves" (empty when user_data_dir() is).
std::filesystem::path default_saves_root();

// Steam's Flatpak (com.valvesoftware.Steam) starts a non-Steam game inside its own sandbox, where XDG_DATA_HOME is
// ~/.var/app/com.valvesoftware.Steam/data
struct SandboxData {
    bool sandbox = false;           // running in a Flatpak sandbox
    bool host = false;              // ... and the host's data folder is used (XDG_DATA_HOME set)
    bool two = false;               // ... the sandbox's own is used, and the host's holds data too
    std::filesystem::path dir;      // the data folder in use (user_data_dir())
    std::filesystem::path other;    // two: the host's data folder
    std::filesystem::path left;     // host: the sandbox's own data folder, whose settings (no save) were left behind
};
SandboxData use_host_data_in_sandbox();
// The rule itself, from what is on disk
enum class SandboxUse : std::uint8_t {
    kOwn,             // the sandbox's own folder
    kHost,            // the host's folder (XDG_DATA_HOME set to it, or already pointing there)
    kHostOwnLeft,     // the host's folder; the sandbox's own holds settings only, left behind (the player is told once)
    kOwnBothHaveData  // the sandbox's own: it holds a save and the host's holds data (the player is told there are two)
};
// own_has_saves: a save in the sandbox's own folder (only a save keeps it); own_has_settings: its pc_settings.ini or
// launcher.ini; host_has_data: anything of the player's in the host's (holds_data)
SandboxUse sandbox_use(bool sandbox, bool already_host, bool host_reachable, bool host_writable, bool own_has_saves,
                       bool own_has_settings, bool host_has_data);
// A data folder (<...>/b3port/native) that holds the player's data: pc_settings.ini, launcher.ini or a save
bool holds_data(const std::filesystem::path& data_dir);
// ... its settings: pc_settings.ini or launcher.ini
bool holds_settings(const std::filesystem::path& data_dir);

// the folder chosen on the launcher's Saves page, "saves_dir = <UTF-8 path>" in <data_dir>/launcher.ini
// (src/b3launcher/core.h Config). Empty when none is chosen (or no such file): the default, default_saves_root().
std::filesystem::path chosen_saves_root(const std::filesystem::path& data_dir);
// A path from launcher.ini's UTF-8 text (on Windows a std::string path would be the ANSI code page).
std::filesystem::path path_from_utf8(const std::string& s);

// True when `root` holds a save of the layout above: a profile-N.sav or a profile-N folder (N 1..5).
bool has_saves(const std::filesystem::path& root);
// the saves of `from` copied into `to` (made when missing), for a change of save folder: profile-N.sav and its
// .sav.bak, the profile-N folders, active-slot.txt and backups/.
int copy_saves(const std::filesystem::path& from, const std::filesystem::path& to, std::string* error = nullptr, int* kept = nullptr);

std::filesystem::path profile_file(const std::filesystem::path& root, int slot);
std::filesystem::path legacy_profile_folder(const std::filesystem::path& root, int slot);

enum class ProfileSource { kNone, kSav, kFolder };
struct LoadedProfile {
    Directories dirs;
    ProfileSource source = ProfileSource::kNone;
};
// Slot `slot`'s card contents: profile-N.sav, else the profile-N folder (`fixed_file_time` as load_profile_slot), else
// empty (a fresh card). nullopt (and *error) for a bad slot or an unreadable file / folder.
std::optional<LoadedProfile> load_profile(const std::filesystem::path& root, int slot, std::string* error = nullptr,
                                          std::optional<std::int64_t> fixed_file_time = std::nullopt);
// Writes slot `slot`'s profile-N.sav. fsrobust: `root` must be there (saves_root_ready): a save folder that has gone (a
// network folder or drive disconnected) is an error, never a new local folder in its place.
bool store_profile(const std::filesystem::path& root, int slot, const Directories& dirs, std::string* error = nullptr);
// true when `root` is a folder. When it is not: with `create` it is made (the default folder, or one named on the
// command line); without, false and *error says the folder is not there (a chosen folder: not made).
bool saves_root_ready(const std::filesystem::path& root, bool create, std::string* error = nullptr);
// before profile-N.sav is replaced, the old file is copied to <root>/backups/profile-N-<YYYYMMDD-HHMMSS>.sav (local
// time `now_unix`).
constexpr int kKeepBackups = 8;
constexpr int kKeepBackupDays = 3;
std::filesystem::path backup_profile(const std::filesystem::path& root, int slot, std::int64_t now_unix, int keep = kKeepBackups);
// why slot `slot`'s save cannot be played: its profile-N.sav (else its older folder) does not read
std::string profile_problem(const std::filesystem::path& root, int slot);
// the launcher's "Set aside and start fresh" (a save that profile_problem refuses): slot `slot`'s profile-N.sav (and an
// older profile-N folder) renamed in `root` to profile-N-set-aside-<YYYYMMDD-HHMMSS>.sav
std::filesystem::path set_aside_profile(const std::filesystem::path& root, int slot, std::int64_t now_unix, std::string* error = nullptr);
// the saves a game wrote beside slot `slot`'s file because profile-N.sav changed while it ran (or a save was imported
// in it): profile-N-unsaved-<stamp>.sav in `root`, newest first.
std::vector<std::filesystem::path> unsaved_saves(const std::filesystem::path& root, int slot);
// the launcher's "Use it": `from` (one of unsaved_saves) becomes slot `slot`'s profile-N.sav as an import does
// (import_profile: the current one kept as profile-N.sav.bak and in backups/; a damaged one refused).
bool use_unsaved(const std::filesystem::path& root, int slot, const std::filesystem::path& from, std::int64_t now_unix,
                 std::string* error = nullptr);
// an unreadable profile-N.sav kept aside as profile-N-unreadable-<stamp>.sav in `root` (a copy). Empty when there is no
// such file or no copy was made.
std::filesystem::path keep_unreadable(const std::filesystem::path& root, int slot, std::int64_t now_unix);
// the save folder's lock, game.lock: "pid host boot start slot since" of the game playing from it, so that a second
// game on the same folder on this computer is told (the two would save over each other).
inline constexpr int kLauncherMoveSlot = -1;
struct FolderLock {
    long pid = 0;
    std::string host, boot;
    std::uint64_t start = 0;
    int slot = 0;
    std::int64_t since = 0;
};
std::optional<FolderLock> read_folder_lock(const std::filesystem::path& root);
bool folder_lock_live(const FolderLock& lock);
// Who holds `root`'s lock ("another game on this computer (file N)"); empty: none that counts
std::string folder_lock_holder(const std::filesystem::path& root);
// written when no live lock is there (the game's own start); else false and *holder (folder_lock_holder's)
bool acquire_folder_lock(const std::filesystem::path& root, int slot, std::int64_t now_unix, std::string* holder = nullptr);
// removed when it is this process's
void release_folder_lock(const std::filesystem::path& root);

// active-slot.txt (replaced safely). fsrobust: `root` must be there, as store_profile.
bool write_active_slot(const std::filesystem::path& root, int slot, std::string* error = nullptr);

// The game's save from any importable file or folder (save_formats.h read_any), as the card directories to store: times
// missing from the format (.max) set to `now_unix`. nullopt (and *error) when there is no Burnout 3 save in it.
std::optional<Directories> import_game_save(const std::filesystem::path& from, std::int64_t now_unix,
                                            std::string* error = nullptr);
// Replaces slot `slot`'s .sav with the save in `from` (false, nothing changed, when it cannot be kept). `root` must be
// there, as store_profile.
bool import_profile(const std::filesystem::path& root, int slot, const std::filesystem::path& from, std::int64_t now_unix,
                    std::string* error = nullptr);

// The card the game sees, kept in its profile's .sav (the card in platform_dbc.cpp's slot): slot N's contents as a
// freshly formatted card (SaveCard, save_card.h)
class ProfileCard {
public:
    static constexpr std::uint64_t kSettleVBlanks = 60;

    explicit ProfileCard(std::filesystem::path root);
    ~ProfileCard();   // flushes a pending save

    // the unreadable profile-N.sav is kept aside (keep_unreadable), and the notice (status() beginning kNotSaved) comes
    // again at each save the game makes.
    bool attach(int slot, std::string* error = nullptr);
    SaveCard& device() { return card_; }
    const std::filesystem::path& root() const { return root_; }
    int slot() const { return slot_; }
    ProfileSource source() const { return source_; }
    bool persist() const { return persist_; }

    // The game's thread, once per VBlank: flushes a settled save, runs a queued request.
    void tick(std::uint64_t vblank);
    // Writes the card's current contents to profile-N.sav now (when the game wrote since the last flush).
    bool flush(std::string* error = nullptr);
    static constexpr const char* kSaveFailed = "SAVE FAILED";
    // a save written to profile-N.sav (the window's small "SAVED" bubble; not in the log, which has the "[save] profile
    // N saved to" line)
    static constexpr const char* kSaved = "SAVED";
    // In the last two the saves go to profile-N-unsaved-<stamp>.sav beside it.
    static constexpr const char* kNotSaved = "NOT SAVED";
    // another game holds the save folder's lock (acquire_folder_lock): a notice, nothing refused
    static constexpr const char* kSaveWarning = "SAVE WARNING";
    const std::filesystem::path& side_file() const { return side_; }
    // tries of a read of profile-N.sav before it counts as unknown (mark(): a failed or short read)
    static constexpr int kMarkTries = 4;
    // saveflow tests: a read of profile-N.sav that comes back short this many more times (a held file, simulated)
    mutable int fail_reads_for_test = 0;
    static constexpr std::uint64_t kRetryVBlanks = 10 * kSettleVBlanks;
    static constexpr int kRemindRetries = 3;
    // true while the game is writing the card: writes not yet on the disk, the newest less than kSettleVBlanks ago (a
    // save spans many VBlanks; native_play holds a quit until it settles)
    bool writing() const;
    // the end of the session. A settled card is flushed as flush(); a card the game is still writing is not written
    // over the last good profile-N.sav (its half-written save would replace a whole one)
    std::string flush_at_exit(const std::filesystem::path& rescue_dir, bool throwaway = false);

    enum class Request { kNone, kExport, kImport };
    // Any thread. The result arrives in status() (serial bumped) after the next tick().
    void post(Request r, std::filesystem::path path);
    struct Status {
        std::uint64_t serial = 0;
        bool ok = false;
        std::string text;
    };
    Status status() const;

private:
    void run(Request r, const std::filesystem::path& path);
    void set_status(bool ok, std::string text, bool log = true);
    void redirect(const std::string& why);
    struct DiskMark {                          // profile-N.sav as the game last saw it
        bool known = true;                     // false: it could not be read whole (held by another program?)
        bool exists = false;
        std::uintmax_t size = 0;
        std::uint64_t hash = 0;
    };
    // the file's mark; a failed or short read is tried again (kMarkTries, 75 ms apart: a scanner or a sync client
    // holding it for a moment, as b3io::commit_replace), then `known` is false
    DiskMark mark() const;
    bool unchanged(const DiskMark& now) const;

    std::filesystem::path root_;
    SaveCard card_;
    int slot_ = 1;
    ProfileSource source_ = ProfileSource::kNone;
    bool persist_ = true;
    bool failing_ = false;   // the last flush failed (the status said so; it says again when one succeeds)
    int failures_ = 0;       // failed flushes in the current run of them
    std::string blocked_;
    std::filesystem::path side_;   // where they go instead (empty: nowhere)
    DiskMark disk_;          // profile-N.sav when the game loaded it / last wrote it
    bool locked_ = false;    // this game holds the folder's lock
    bool throwaway_ = false;   // B3NATIVE_CARD_THROWAWAY=1 (a replay's card): no lock, no SAVED notice, no copies
    std::uint64_t seen_writes_ = 0, flushed_writes_ = 0, last_change_ = 0, now_ = 0, retry_at_ = 0;
    struct Shared;
    Shared* shared_;
};

}  // namespace b3native::save

#endif
