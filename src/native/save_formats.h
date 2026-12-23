// save_formats.h -- the port's own save file (.sav) and the PS2 / PCSX2 save formats it imports (remaster-features "PS2
// save import")
//   +0  "B3PSAVE1" magic (8 bytes) +8 u32 version (1) +12 u32 payload size
//   +16 payload: u32 directory count, then per directory name (u8 length + bytes), u16 mode, created (8), modified (8)
//   end u32 CRC-32 (IEEE 802.3, as zlib's crc32) of everything before it
#ifndef B3NATIVE_SAVE_FORMATS_H
#define B3NATIVE_SAVE_FORMATS_H

#include "save_card.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace b3native::save {

// The game's save directory (CMemoryCardFileBase::mgpacDirName, "BASLUS-21050" at 0x4CEB30) [C ELF / func_003FDF90].
inline constexpr const char* kGameSaveDirectory = "BASLUS-21050";

using Bytes = std::vector<std::uint8_t>;
using Directories = std::vector<CardSaveDirectory>;

std::uint32_t crc32(const std::uint8_t* data, std::size_t size, std::uint32_t crc = 0);

// ---- .sav ----
Bytes write_sav(const Directories& dirs);
std::optional<Directories> read_sav(const Bytes& bytes, std::string* error = nullptr);
std::optional<Directories> read_sav_file(const std::filesystem::path& p, std::string* error = nullptr);
// Written beside as "<p>.tmp", then renamed over p (a crash leaves the old file).
bool write_sav_file(const std::filesystem::path& p, const Directories& dirs, std::string* error = nullptr);

// ---- a PS2 memory card's filesystem ----
// Every save directory of the root (files only; a directory inside a save is skipped).
std::optional<Directories> read_card_image(const std::uint8_t* bytes, std::size_t size, std::string* error = nullptr);

// ---- single-save exports ----
std::optional<CardSaveDirectory> read_psu(const Bytes& bytes, std::string* error = nullptr);
Bytes write_psu(const CardSaveDirectory& dir);
std::optional<CardSaveDirectory> read_max(const Bytes& bytes, std::string* error = nullptr);
// read_max's second half: the directory `name`'s `count` files from the unpacked stream ({u32 size, name (32), bytes,
// padded so the next record + 8 is 16-aligned} each). nullopt (and *error) when the stream ends before them.
std::optional<CardSaveDirectory> read_max_files(const Bytes& unpacked, std::uint32_t count, const std::string& name,
                                                std::string* error = nullptr);
// Okumura's LZARI as AR MAX uses it (N 4096, F 60, threshold 2): `out_size` bytes from `in`; nullopt when `in` ends too
// early (more than a few zero bits past its end would be needed).
std::optional<Bytes> lzari_decode(const std::uint8_t* in, std::size_t size, std::size_t out_size);

// ---- import ----
// The save directories a file or folder holds: .sav, .psu, .max, a card image (.ps2 / .mcd / .bin, any name: by its
// superblock), a PCSX2 folder memory card (a folder with _pcsx2_superblock or save folders), or one save folder
std::optional<Directories> read_any(const std::filesystem::path& p, std::string* error = nullptr);
// The game's save (kGameSaveDirectory) among them, alone; nullopt (and *error) when there is none.
std::optional<Directories> game_save(const Directories& dirs, std::string* error = nullptr);
// the game's own load check on its save file [C func_00421700; the layout in save_stats.h]: the kGameSaveDirectory file
// is 61,772 bytes, version 0x10, and its checksum (the 32-bit sum of the words before +0xF148) matches.
bool game_save_intact(const Directories& game, std::string* why = nullptr);

}  // namespace b3native::save

#endif
