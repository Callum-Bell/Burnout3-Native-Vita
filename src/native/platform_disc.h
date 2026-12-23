// platform_disc.h -- the game's disc as the platform reads it (S4 of the SIF lane).
//   - the game's file system (platform_gtfs.cpp: CGtFileSystemPS2DVD / CGtFilePS2DVD answered at their own functions)
//   - RW Audio's IOP side (platform_rwa.cpp: RWA.IRX's remote file reads), through the handles below.
#ifndef B3NATIVE_PLATFORM_DISC_H
#define B3NATIVE_PLATFORM_DISC_H

#include "b3asset/discfs.h"
#include "b3mod/mods.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace b3native::platform::disc {

// The disc's root: a folder or a disc image. Fatal (naming it) when it is neither, at the first lookup.
const std::string& root();

// A path as the game names a file on the disc -> the host path (a file under root()), or "" when there is no such file.
std::string resolve(const std::string& guest_path);

// The mod kit's data overlay (include/b3mod/mods.h, docs/modding/DESIGN.md): while set, resolve() first asks it, so the
// first active mod that has a path supplies that file (its size and bytes) to both readers below
void set_overlay(const b3mod::Overlay* overlay);
// trafficcars (tools/native/traffic_cars.h): a disc path alias, asked first by resolve() with the path as the game
// names it (device, version and leading separators taken off)
void set_alias(std::string (*alias)(const std::string& disc_path));
// b3asset/language.h: the game's DATA/GLOBALUS.BIN and DATA/HEADUS.BIN from `disc` (the player's European disc, a
// folder or an image) as DATA/GLOBAL<code>.BIN / HEAD<code>.BIN. An empty code or disc: the game's own text.
bool set_language(const std::string& disc, const std::string& code);
// the code of the language whose GLOBAL table the game reads (set_language, and no mod's GLOBALUS.BIN over it); empty:
// the disc's own (or a mod's) text
std::string language_text();
// b3asset/language.h dj_*: the DJ's voice in `code`'s language (FR / GE / IT / SP), from `dj_root` (that language's
// imported banks, the disc's layout: <preferences>/languages/DJ/<code>).
bool set_dj_voice(const std::string& dj_root, const std::string& code);
std::string dj_voice();   // the DJ's language set ("GE"), "" for the English DJ
// the imported languages' folder (<preferences>/languages). The race training's localized pictures
void set_languages_root(const std::string& root);
// Replays: the run's DJ banks, decided at once ("<count>:<FNV-1a 64 of the redirected English banks' keys>"; empty: the
// English DJ)
std::string dj_banks(const std::string& disc);   // `disc`: the game folder or image (UTF-8)
void use_training_pictures(bool imported);
bool training_pictures(const std::string& code);
// B3_DJ_LOG=1 (checks): each DJ bank opened (English or a language's) and OVID/MOVIE.RWS (the training narration) is
// traced

// One disc file open for reads at any offset.
struct File {
    b3asset::disc::File file;
    std::string host_path;
    std::uint64_t size = 0;

    // false: not on the disc (or larger than 4 GB: no PS2 file is)
    bool open(const std::string& guest_path);
    bool open_host(const std::string& host_path);   // a host path already resolved
    void close() { *this = File{}; }
    bool is_open() const { return file.is_open(); }
    // `n` bytes at `offset`, all inside the file. A short read is retried (a host file system under load returns them:
    // the 9P mount of /mnt/c); fatal, with what came back, when the bytes never come.
    void read(std::uint64_t offset, void* dst, std::size_t n) const;
};

// RW Audio's IOP file reads: handles >= 0 (-1: not on the disc); seek whence 0 start / 1 current / 2 end, the new
// position or -1; read from the position, the bytes read (0 at the end) or -1 for a bad handle.
int open(const std::string& guest_path);
std::int64_t size(int handle);
std::int64_t seek(int handle, std::int64_t offset, int whence);
std::int64_t read(int handle, void* dst, std::uint32_t bytes);
void close(int handle);

}  // namespace b3native::platform::disc

#endif
