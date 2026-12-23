// custom_music.cpp -- the custom soundtrack's host side (custom_music.h): tags, the folder, resampling, the player.
#include "custom_music.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // P1-c: the loudness worker's placement
#include "b3live/core_mask.h"        // (the meter's thread map)
#endif

namespace b3music {
namespace {

std::filesystem::path upath(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
std::string ustr(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

void put_utf8(std::string& o, std::uint32_t c) {
    if (c < 0x80) o.push_back(char(c));
    else if (c < 0x800) { o.push_back(char(0xC0 | (c >> 6))); o.push_back(char(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) { o.push_back(char(0xE0 | (c >> 12))); o.push_back(char(0x80 | ((c >> 6) & 0x3F))); o.push_back(char(0x80 | (c & 0x3F))); }
    else { o.push_back(char(0xF0 | (c >> 18))); o.push_back(char(0x80 | ((c >> 12) & 0x3F))); o.push_back(char(0x80 | ((c >> 6) & 0x3F))); o.push_back(char(0x80 | (c & 0x3F))); }
}

// trims spaces and NULs at both ends
std::string trim(std::string s) {
    auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\0' || c == '\r' || c == '\n'; };
    while (!s.empty() && sp(s.back())) s.pop_back();
    std::size_t k = 0;
    while (k < s.size() && sp(s[k])) ++k;
    return s.substr(k);
}

std::uint32_t be32(const std::uint8_t* p) { return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3]; }
std::uint32_t le32(const std::uint8_t* p) { return std::uint32_t(p[3]) << 24 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[1]) << 8 | p[0]; }
std::uint32_t syncsafe(const std::uint8_t* p) {
    return std::uint32_t(p[0] & 0x7F) << 21 | std::uint32_t(p[1] & 0x7F) << 14 | std::uint32_t(p[2] & 0x7F) << 7 | (p[3] & 0x7F);
}
std::vector<std::uint8_t> unsync(const std::uint8_t* d, std::size_t n) {   // FF 00 -> FF
    std::vector<std::uint8_t> o;
    o.reserve(n);
    for (std::size_t k = 0; k < n; ++k) {
        o.push_back(d[k]);
        if (d[k] == 0xFF && k + 1 < n && d[k + 1] == 0x00) ++k;
    }
    return o;
}

// An ID3v2 text frame's value (its encoding byte first): the first of its values, as UTF-8.
std::string id3_text(const std::uint8_t* d, std::size_t n) {
    if (n < 1) return {};
    const std::uint8_t enc = d[0];
    ++d, --n;
    std::string s;
    switch (enc) {
    case 0: {   // ISO-8859-1, NUL separated
        std::size_t e = 0;
        while (e < n && d[e]) ++e;
        s = latin1_to_utf8(d, e);
        break;
    }
    case 1:     // UTF-16 with a BOM (each value its own BOM in v2.4)
    case 2: {   // UTF-16BE
        bool be = enc == 2;
        if (enc == 1 && n >= 2) {
            if (d[0] == 0xFE && d[1] == 0xFF) { be = true; d += 2; n -= 2; }
            else if (d[0] == 0xFF && d[1] == 0xFE) { be = false; d += 2; n -= 2; }
        }
        std::size_t e = 0;
        while (e + 1 < n && (d[e] || d[e + 1])) e += 2;
        s = utf16_to_utf8(d, e, be);
        break;
    }
    case 3: {   // UTF-8
        std::size_t e = 0;
        while (e < n && d[e]) ++e;
        s.assign(reinterpret_cast<const char*>(d), e);
        break;
    }
    default:
        return {};
    }
    return trim(s);
}

bool iequal(const std::string& a, const char* b) {
    const std::size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (std::size_t k = 0; k < n; ++k)
        if (std::toupper(static_cast<unsigned char>(a[k])) != std::toupper(static_cast<unsigned char>(b[k]))) return false;
    return true;
}

std::vector<std::uint8_t> read_bytes(std::FILE* f, std::size_t n) {
    std::vector<std::uint8_t> v(n);
    v.resize(std::fread(v.data(), 1, n, f));
    return v;
}

// the Tags field an ID3v2 text frame fills (null: a frame not read)
std::string* id3_field(const std::string& id, Tags& t) {
    if (id == "TIT2" || id == "TT2") return &t.title;
    if (id == "TPE1" || id == "TP1") return &t.artist;
    if (id == "TALB" || id == "TAL") return &t.album;
    return nullptr;
}

// One ID3v2 frame's value (after its header) into `t`: parse_id3v2's steps for a frame (its flags, then the text),
// shared with P1-e's walk. `flags`: the tag header's.
void id3_frame(unsigned ver, std::uint8_t flags, const std::string& id, std::uint16_t ff, const std::uint8_t* v, std::size_t vn, Tags& t) {
    std::vector<std::uint8_t> un;
    if (ver == 3) {
        if (ff & 0x00C0) return;                       // compressed / encrypted
        if (ff & 0x0020) { if (vn < 1) return; ++v; --vn; }   // grouping id
    } else if (ver == 4) {
        if (ff & 0x000C) return;                       // compressed / encrypted
        if (ff & 0x0040) { if (vn < 1) return; ++v; --vn; }   // grouping id
        if (ff & 0x0001) { if (vn < 4) return; v += 4; vn -= 4; }   // data length indicator
        if ((ff & 0x0002) || (flags & 0x80)) { un = unsync(v, vn); v = un.data(); vn = un.size(); }
    }
    std::string* to = id3_field(id, t);
    if (to && to->empty()) *to = id3_text(v, vn);
}

// P1-e: an ID3v2 tag walked frame by frame in the file (positioned just after the tag's 10-byte header `h`): the title
// / artist / album frames read, every other frame (cover art) skipped with a seek.
bool walk_id3v2(std::FILE* f, const std::uint8_t* h, Tags& t) {
    if (std::memcmp(h, "ID3", 3) != 0 || h[3] < 2 || h[3] > 4 || ((h[6] | h[7] | h[8] | h[9]) & 0x80)) return true;   // parse_id3v2's refusal
    const unsigned ver = h[3];
    const std::uint8_t flags = h[5];
    if (ver < 4 && (flags & 0x80)) return false;
    const std::size_t avail = std::min<std::size_t>(syncsafe(h + 6), (4u << 20) - 10);   // the whole-tag read's cap
    std::size_t p = 0;
    if (ver >= 3 && (flags & 0x40) && avail >= 4) {   // the extended header
        std::uint8_t e[4];
        if (std::fread(e, 1, 4, f) != 4) return true;
        const std::size_t ext = ver == 3 ? std::size_t(be32(e)) + 4 : std::size_t(syncsafe(e));
        p = std::min(ext, avail);
    }
    const std::size_t head = ver == 2 ? 6 : 10;
    std::vector<std::uint8_t> v;
    while (p + head <= avail) {
        if (std::fseek(f, long(10 + p), SEEK_SET) != 0) break;
        std::uint8_t fh[10];
        if (std::fread(fh, 1, head, f) != head) break;   // the file ends (the whole read: a shorter tag, the same end)
        if (fh[0] == 0) break;   // padding
        const std::string id(reinterpret_cast<const char*>(fh), ver == 2 ? 3 : 4);
        const std::size_t len = ver == 2 ? (std::size_t(fh[3]) << 16 | std::size_t(fh[4]) << 8 | fh[5])
                                         : ver == 3 ? std::size_t(be32(fh + 4)) : std::size_t(syncsafe(fh + 4));
        const std::uint16_t ff = ver == 2 ? 0 : std::uint16_t(fh[8] << 8 | fh[9]);
        p += head;
        if (len > avail - p) break;
        p += len;
        std::string* to = id3_field(id, t);
        if (!to || !to->empty()) continue;   // a frame not read (cover art, a field already set): skipped unread
        v.resize(len);
        if (len && std::fread(v.data(), 1, len, f) != len) break;   // the file ends inside it (the whole read: the same break)
        id3_frame(ver, flags, id, ff, v.data(), len, t);
    }
    return true;
}

}  // namespace

std::string latin1_to_utf8(const std::uint8_t* d, std::size_t n) {
    std::string o;
    for (std::size_t k = 0; k < n; ++k) put_utf8(o, d[k]);
    return o;
}

std::string utf16_to_utf8(const std::uint8_t* d, std::size_t n, bool big_endian) {
    std::string o;
    for (std::size_t k = 0; k + 1 < n; k += 2) {
        std::uint32_t c = big_endian ? (std::uint32_t(d[k]) << 8 | d[k + 1]) : (std::uint32_t(d[k + 1]) << 8 | d[k]);
        if (c >= 0xD800 && c < 0xDC00 && k + 3 < n) {
            const std::uint32_t lo = big_endian ? (std::uint32_t(d[k + 2]) << 8 | d[k + 3]) : (std::uint32_t(d[k + 3]) << 8 | d[k + 2]);
            if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); k += 2; }
        }
        put_utf8(o, c);
    }
    return o;
}

bool parse_id3v2(const std::uint8_t* d, std::size_t n, Tags& t, std::size_t* tag_bytes) {
    if (n < 10 || std::memcmp(d, "ID3", 3) != 0 || d[3] < 2 || d[3] > 4 || (d[6] | d[7] | d[8] | d[9]) & 0x80) return false;
    const unsigned ver = d[3];
    const std::uint8_t flags = d[5];
    const std::size_t size = syncsafe(d + 6);
    if (tag_bytes) *tag_bytes = 10 + size + ((ver == 4 && (flags & 0x10)) ? 10 : 0);
    std::vector<std::uint8_t> body(d + 10, d + 10 + std::min(size, n - 10));
    if (ver < 4 && (flags & 0x80)) body = unsync(body.data(), body.size());   // v2.2 / 2.3: the whole tag
    std::size_t p = 0;
    if (ver >= 3 && (flags & 0x40) && body.size() >= 4) {   // the extended header
        const std::size_t ext = ver == 3 ? be32(body.data()) + 4 : syncsafe(body.data());
        p = std::min(ext, body.size());
    }
    const std::size_t head = ver == 2 ? 6 : 10;
    while (p + head <= body.size()) {
        const std::uint8_t* f = body.data() + p;
        if (f[0] == 0) break;   // padding
        std::string id(reinterpret_cast<const char*>(f), ver == 2 ? 3 : 4);
        std::size_t len = ver == 2 ? (std::size_t(f[3]) << 16 | std::size_t(f[4]) << 8 | f[5]) : ver == 3 ? be32(f + 4) : syncsafe(f + 4);
        const std::uint16_t ff = ver == 2 ? 0 : std::uint16_t(f[8] << 8 | f[9]);
        p += head;
        if (len > body.size() - p) break;
        const std::uint8_t* v = body.data() + p;
        p += len;
        id3_frame(ver, flags, id, ff, v, len, t);   // (P1-e: the per-frame steps shared with walk_id3v2)
    }
    return true;
}

bool parse_id3v1(const std::uint8_t* d, std::size_t n, Tags& t) {
    if (n < 128 || std::memcmp(d, "TAG", 3) != 0) return false;
    auto field = [&](std::size_t at, std::size_t len) {
        std::size_t e = 0;
        while (e < len && d[at + e]) ++e;
        return trim(latin1_to_utf8(d + at, e));
    };
    if (t.title.empty()) t.title = field(3, 30);
    if (t.artist.empty()) t.artist = field(33, 30);
    if (t.album.empty()) t.album = field(63, 30);
    return true;
}

void apply_comment(const std::string& entry, Tags& t) {
    const std::size_t eq = entry.find('=');
    if (eq == std::string::npos) return;
    const std::string key = entry.substr(0, eq), val = trim(entry.substr(eq + 1));
    if (val.empty()) return;
    if (iequal(key, "TITLE") && t.title.empty()) t.title = val;
    else if (iequal(key, "ARTIST") && t.artist.empty()) t.artist = val;
    else if (iequal(key, "ALBUMARTIST") && t.artist.empty()) t.artist = val;
    else if (iequal(key, "ALBUM") && t.album.empty()) t.album = val;
}

bool parse_vorbis_comment(const std::uint8_t* d, std::size_t n, Tags& t) {
    if (n < 8) return false;
    std::size_t p = 0;
    const std::uint32_t vendor = le32(d);
    if (vendor > n - 8) return false;
    p = 4 + vendor;
    const std::uint32_t count = le32(d + p);
    p += 4;
    // an ARTIST seen after an ALBUMARTIST wins: two passes, ARTIST first
    std::vector<std::string> entries;
    for (std::uint32_t k = 0; k < count && p + 4 <= n; ++k) {
        const std::uint32_t len = le32(d + p);
        p += 4;
        if (len > n - p) return false;
        entries.emplace_back(reinterpret_cast<const char*>(d + p), len);
        p += len;
    }
    for (const auto& e : entries)
        if (e.size() < 12 || !iequal(e.substr(0, 12), "ALBUMARTIST=")) apply_comment(e, t);
    for (const auto& e : entries) apply_comment(e, t);
    return true;
}

bool parse_flac_tags(const std::uint8_t* d, std::size_t n, Tags& t) {
    if (n < 4 || std::memcmp(d, "fLaC", 4) != 0) return false;
    std::size_t p = 4;
    while (p + 4 <= n) {
        const bool last = (d[p] & 0x80) != 0;
        const unsigned type = d[p] & 0x7F;
        const std::size_t len = std::size_t(d[p + 1]) << 16 | std::size_t(d[p + 2]) << 8 | d[p + 3];
        p += 4;
        if (len > n - p) return false;
        if (type == 4) return parse_vorbis_comment(d + p, len, t);
        p += len;
        if (last) break;
    }
    return false;
}

void tags_from_filename(const std::string& path, Tags& t) {
    std::string name = ustr(upath(path).stem());
    // a leading track number ("07 ", "07. ", "07 - ", "1-07 ")
    std::size_t k = 0;
    while (k < name.size() && (std::isdigit(static_cast<unsigned char>(name[k])) || name[k] == '-') && k < 6) ++k;
    if (k > 0 && k < name.size() && std::isdigit(static_cast<unsigned char>(name[0]))) {
        std::size_t j = k;
        while (j < name.size() && (name[j] == ' ' || name[j] == '.' || name[j] == '_' || name[j] == '-')) ++j;
        if (j > k || name[k] == ' ') name = name.substr(j);
    }
    name = trim(name);
    const std::size_t dash = name.find(" - ");
    if (dash != std::string::npos) {
        if (t.artist.empty()) t.artist = trim(name.substr(0, dash));
        if (t.title.empty()) t.title = trim(name.substr(dash + 3));
    } else if (t.title.empty()) {
        t.title = name;
    }
}

std::u16string popup_text(const std::string& s, std::size_t max_units) {
    std::u16string o;
    for (std::size_t k = 0; k < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[k]);
        std::uint32_t c = b;
        std::size_t len = 1;
        if (b >= 0xF0 && k + 3 < s.size()) { c = (b & 0x07u) << 18 | (s[k + 1] & 0x3Fu) << 12 | (s[k + 2] & 0x3Fu) << 6 | (s[k + 3] & 0x3Fu); len = 4; }
        else if (b >= 0xE0 && k + 2 < s.size()) { c = (b & 0x0Fu) << 12 | (s[k + 1] & 0x3Fu) << 6 | (s[k + 2] & 0x3Fu); len = 3; }
        else if (b >= 0xC0 && k + 1 < s.size()) { c = (b & 0x1Fu) << 6 | (s[k + 1] & 0x3Fu); len = 2; }
        else if (b >= 0x80) c = '?';
        k += len;
        switch (c) {   // typographic marks the fonts lack [G]
        case 0x2018: case 0x2019: case 0x201B: case 0x2032: c = '\''; break;
        case 0x201C: case 0x201D: case 0x201F: case 0x2033: c = '"'; break;
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015: case 0x2212: c = '-'; break;
        case 0x2026: o += u"..."; continue;
        case 0x00A0: case 0x2002: case 0x2003: case 0x2009: c = ' '; break;
        default: break;
        }
        if (c < 0x20 || c > 0xFF) c = c == '\t' ? ' ' : '?';
        o.push_back(char16_t(c));
    }
    if (max_units >= 4 && o.size() > max_units) {
        o.resize(max_units - 3);
        while (!o.empty() && o.back() == u' ') o.pop_back();
        o += u"...";
    }
    return o;
}

bool is_audio_file(const std::string& path) {
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string e = path.substr(dot);
    for (char& c : e) c = char(std::tolower(static_cast<unsigned char>(c)));
    return e == ".mp3" || e == ".flac" || e == ".ogg" || e == ".oga" || e == ".wav";
}

Tags read_tags(const std::string& path) { return read_tags(path, nullptr, false); }

Tags read_tags(const std::string& path, Decoder* opened, bool fast) {
    Tags t;
    std::string e = path.substr(std::min(path.size(), path.find_last_of('.')));
    for (char& c : e) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (e == ".ogg" || e == ".oga") {
        if (!(fast && opened && opened->comments(t))) read_ogg_comments(path, t);   // P1-e: the scan's decoder's comments
    } else if (std::FILE* f = open_file(path)) {
        std::vector<std::uint8_t> head = read_bytes(f, 10);
        const bool id3 = head.size() == 10 && std::memcmp(head.data(), "ID3", 3) == 0;
        if (fast && id3 && walk_id3v2(f, head.data(), t)) {
            // P1-e: walked (the title / artist / album frames read, the rest skipped)
        } else if (id3) {   // ID3v2 (MP3, also seen before FLAC / WAV data)
            if (fast) std::fseek(f, 10, SEEK_SET);   // (a tag the walk does not take: the whole read, from just after the header)
            std::size_t whole = 10 + syncsafe(head.data() + 6);
            whole = std::min<std::size_t>(whole, 4u << 20);   // cover art can be large; the text frames come first
            std::vector<std::uint8_t> tag = head;
            const std::vector<std::uint8_t> rest = read_bytes(f, whole - 10);
            tag.insert(tag.end(), rest.begin(), rest.end());
            parse_id3v2(tag.data(), tag.size(), t);
        } else if (head.size() >= 4 && std::memcmp(head.data(), "fLaC", 4) == 0) {
            std::fseek(f, 0, SEEK_SET);
            const std::vector<std::uint8_t> meta = read_bytes(f, 1u << 20);
            parse_flac_tags(meta.data(), meta.size(), t);
        }
        if ((t.title.empty() || t.artist.empty()) && e == ".mp3" && std::fseek(f, -128, SEEK_END) == 0) {
            const std::vector<std::uint8_t> v1 = read_bytes(f, 128);
            parse_id3v1(v1.data(), v1.size(), t);
        }
        std::fclose(f);
    }
    tags_from_filename(path, t);
    if (t.album.empty()) t.album = ustr(upath(path).parent_path().filename());
    return t;
}

std::vector<std::string> list_audio_files(const std::string& dir, std::string* why) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::string> files;
    std::size_t seen = 0;
    for (fs::recursive_directory_iterator it(upath(dir), fs::directory_options::skip_permission_denied | fs::directory_options::follow_directory_symlink, ec), end;
         !ec && it != end && seen < 200000; it.increment(ec), ++seen) {
        if (!it->is_regular_file(ec)) continue;
        const std::string p = ustr(it->path());
        if (is_audio_file(p)) files.push_back(p);
    }
    if (ec && why) *why = ec.message();
    std::sort(files.begin(), files.end());
    return files;
}

std::vector<Track> scan_folder(const std::string& dir, std::string* why) {
    const std::vector<std::string> files = list_audio_files(dir, why);
    std::vector<Track> out;
    out.reserve(files.size());
    for (const std::string& p : files) out.push_back(Track{p, read_tags(p)});
    return out;
}

// ---- the custom songs' EA TRAX modes ----

std::uint8_t mode_from_word(const std::string& w) {
    if (w == "races") return kModeRaces;
    if (w == "menus") return kModeMenus;
    if (w == "off") return kModeOff;
    return kModeBoth;
}

const char* mode_word(std::uint8_t m) {
    switch (m & 7u) {
    case kModeBoth: return "both";
    case kModeRaces: return "races";
    case kModeMenus: return "menus";
    default: return "off";
    }
}

std::string relative_key(const std::string& folder, const std::string& path) {
    std::string k = path;
    if (k.size() > folder.size() && k.compare(0, folder.size(), folder) == 0) k = k.substr(folder.size());
    for (char& c : k)
        if (c == '\\') c = '/';
    std::size_t lead = 0;
    while (lead < k.size() && k[lead] == '/') ++lead;
    return k.substr(lead);
}

std::uint8_t ModeStore::get(const std::string& folder, const std::string& key) const {
    for (const auto& [f, songs] : modes_)
        if (f == folder)
            for (const auto& [k, m] : songs)
                if (k == key) return m;
    return kModeBoth;
}

void ModeStore::set(const std::string& folder, const std::string& key, std::uint8_t mode) {
    mode = mode_from_word(mode_word(mode));   // one of the four
    for (auto& [f, songs] : modes_)
        if (f == folder) {
            for (auto& [k, m] : songs)
                if (k == key) { m = mode; return; }
            songs.emplace_back(key, mode);
            return;
        }
    modes_.push_back({folder, {{key, mode}}});
}

bool ModeStore::parse(const std::string& text) {
    modes_.clear();
    std::size_t at = 0;
    std::string folder;
    bool have_folder = false;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "folder") {
            folder = value;
            have_folder = true;
        } else if (have_folder && !value.empty() && (key == "both" || key == "races" || key == "menus" || key == "off")) {
            set(folder, value, mode_from_word(key));
        }
    }
    return true;
}

std::string ModeStore::text() const {
    std::string o = "# Burnout 3 native: the EA TRAX modes of the songs in your music folders (both, races, menus or off)\n";
    for (const auto& [f, songs] : modes_) {
        o += "folder=" + f + "\n";
        for (const auto& [k, m] : songs) o += std::string(mode_word(m)) + "=" + k + "\n";
    }
    return o;
}

bool ModeStore::load(const std::string& file) {
    file_ = file;
    modes_.clear();
    std::FILE* f = file.empty() ? nullptr : open_file(file);
    if (!f) return false;
    std::string text;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    return parse(text);
}

namespace {
// The whole of `text` to `file` through `file`.tmp and a rename
bool write_atomic(const std::string& file, const std::string& text, std::string* why) {
    namespace fs = std::filesystem;
    const fs::path to = upath(file), tmp = upath(file + ".tmp");
    std::error_code ec;
    if (to.has_parent_path()) fs::create_directories(to.parent_path(), ec);
#if defined(_WIN32)
    std::FILE* f = _wfopen(tmp.c_str(), L"wb");
#else
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
#endif
    if (!f) {
        if (why) *why = "cannot write " + file + ".tmp";
        return false;
    }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (std::fclose(f) != 0 || !ok) {
        if (why) *why = "cannot write " + file + ".tmp";
        fs::remove(tmp, ec);
        return false;
    }
#if defined(__vita__)
    // P1-a (audio plan): the Vita's rename (sceIoRename) does not replace a file: the old one goes first (else every
    // save after the first one failed and the file kept its first contents)
    fs::remove(to, ec);
    ec.clear();
#endif
    fs::rename(tmp, to, ec);
    if (ec) {
        if (why) *why = ec.message();
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}
}  // namespace

bool ModeStore::save(std::string* why) const {
    if (file_.empty()) {
        if (why) *why = "no file";
        return false;
    }
    return write_atomic(file_, text(), why);   // (P1-a: the Vita's replace with it)
}

// ---- the resampler ----

void Resampler::reset(std::uint64_t base) {
    win_.clear();
    win_start_ = 0;
    end_ = 0;
    t_ = 0.0;
    base_ = base;
    ended_ = false;
}

bool Resampler::rebase(std::uint64_t at) {
    const std::int64_t rel = std::int64_t(at) - std::int64_t(base_);   // `at` against the old base
    const std::int64_t have = std::int64_t(win_.size() / 2);
    if (rel < win_start_ || rel > win_start_ + have) return false;   // (at the window's end: the decoder is there)
    win_start_ -= rel;
    end_ -= rel;
    base_ = at;
    t_ = 0.0;
    return true;
}

float Resampler::at(std::int64_t k, int c) const {
    const std::int64_t i = k - win_start_;
    if (i < 0 || std::size_t(i) * 2 >= win_.size()) return 0.0f;
    return win_[std::size_t(i) * 2 + std::size_t(c)];
}

std::size_t Resampler::run(Decoder& src, double ratio, float* out, std::size_t frames) {
    std::size_t n = 0;
    float chunk[2 * 1024];
    while (n < frames) {
        if (ended_ && t_ >= double(end_)) break;
        const std::int64_t i = std::int64_t(std::floor(t_));
        while (!ended_ && win_start_ + std::int64_t(win_.size() / 2) <= i + 2) {   // x[i-1] .. x[i+2]
            const std::size_t got = src.read(chunk, 1024);
            if (got == 0) { ended_ = true; end_ = win_start_ + std::int64_t(win_.size() / 2); break; }
            win_.insert(win_.end(), chunk, chunk + 2 * got);
        }
        if (ended_ && t_ >= double(end_)) break;
        const float f = float(t_ - double(i));
        for (int c = 0; c < 2; ++c) {   // Catmull-Rom
            const float xm = at(i - 1, c), x0 = at(i, c), x1 = at(i + 1, c), x2 = at(i + 2, c);
            const float a = -0.5f * xm + 1.5f * x0 - 1.5f * x1 + 0.5f * x2;
            const float b = xm - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
            const float cc = -0.5f * xm + 0.5f * x1;
            out[2 * n + std::size_t(c)] = ((a * f + b) * f + cc) * f + x0;
        }
        ++n;
        t_ += ratio;
        // drop what lies before x[i-1]
        const std::int64_t keep = std::int64_t(std::floor(t_)) - 1;
        if (keep - win_start_ > 4096) {
            const std::size_t drop = std::size_t(keep - win_start_);
            win_.erase(win_.begin(), win_.begin() + std::ptrdiff_t(std::min(drop * 2, win_.size())));
            win_start_ += std::int64_t(drop);
        }
    }
    return n;
}

// ---- the player ----

bool Player::start(const Track& t, std::uint64_t at_frame, std::string* why) {
    close();
    dec_ = Decoder::open(t.path, why);
    if (!dec_) return false;
    if (at_frame && !dec_->seek(at_frame)) at_frame = 0, dec_->seek(0);
    rs_.reset(at_frame);
    track_ = t;
    finished_ = false;
    playing_ = paused_ = loop_ = false;
    gain_ = -1.0f;
    lim_.reset();
    return true;
}

void Player::park(Parked& p) {
    p.dec = std::move(dec_);
    p.rs = std::move(rs_);
    p.track = track_;
    rs_.reset(0);
    close();
}

bool Player::unpark(Parked& p, std::uint64_t at) {
    close();
    if (!p.dec || !p.rs.rebase(at)) {
        p.clear();
        return false;
    }
    dec_ = std::move(p.dec);
    rs_ = std::move(p.rs);
    track_ = std::move(p.track);
    p.clear();
    finished_ = false;   // as start() leaves it
    playing_ = paused_ = loop_ = false;
    gain_ = -1.0f;
    lim_.reset();
    return true;
}

void Player::close() {
    dec_.reset();
    playing_ = paused_ = false;
    finished_ = false;
    lim_.reset();
}

std::uint64_t Player::source_frame() const {
    const double p = rs_.source_position();
    return p > 0.0 ? std::uint64_t(p) : 0u;
}

std::uint32_t Player::position_ms() const {
    if (!dec_ || dec_->rate() == 0) return 0;
    return std::uint32_t(rs_.source_position() * 1000.0 / double(dec_->rate()));
}

void Player::mix(std::int16_t* lr, std::size_t frames) {
    if (!dec_ || !playing_ || paused_ || finished_ || frames == 0) return;
    tmp_.resize(frames * 2);
    const double ratio = double(dec_->rate()) / double(kOutputRate) * double(pitch_);
    std::size_t got = rs_.run(*dec_, ratio, tmp_.data(), frames);
    if (got < frames && loop_) {   // the game's looped segment (play mode "repeat")
        dec_->seek(0);
        rs_.reset(0);
        got += rs_.run(*dec_, ratio, tmp_.data() + 2 * got, frames - got);
    }
    if (got < frames && !loop_ && rs_.ended()) finished_ = true;
    // the gain moves to its target over this block (no zipper steps when the game fades or ducks the music)
    const float g0 = gain_ < 0.0f ? gain_target_ : gain_, g1 = gain_target_;
    for (std::size_t k = 0; k < got; ++k) {
        const float g = g0 + (g1 - g0) * (float(k + 1) / float(got));
        // a float file's NaN / Inf samples are silence (a NaN passed the limiter unseen and came out at full scale; an
        // Inf held its gain at 0 for the whole window)
        for (int c = 0; c < 2; ++c) {
            float& x = tmp_[2 * k + std::size_t(c)];
            x = std::isfinite(x) ? x * g : 0.0f;
        }
    }
    // the song's end: silence after it pushes the limiter's last frames out (as far as this block has room)
    std::size_t out = got;
    if (finished_) {
        const std::size_t tail = std::min(frames - got, Limiter::kLookahead - 1);
        std::fill(tmp_.begin() + std::ptrdiff_t(2 * got), tmp_.begin() + std::ptrdiff_t(2 * (got + tail)), 0.0f);
        out += tail;
    }
    lim_.run(tmp_.data(), out);
    for (std::size_t k = 0; k < 2 * out; ++k) {
        const float v = tmp_[k] * 32767.0f;
        const long add = std::lround(std::max(-65536.0f, std::min(65536.0f, v)));
        peak_ = std::max<std::uint64_t>(peak_, std::uint64_t(add < 0 ? -add : add));
        const long s = long(lr[k]) + add;
        lr[k] = std::int16_t(s < -32768 ? -32768 : (s > 32767 ? 32767 : s));
    }
    gain_ = g1;
    mixed_ += got;
}

// ---- the limiter ----

void Limiter::reset() {
    std::fill(std::begin(x_), std::end(x_), 0.0f);
    std::fill(std::begin(need_), std::end(need_), 1.0f);
    std::fill(std::begin(env_), std::end(env_), 1.0f);
    at_ = 0;
    env_now_ = 1.0f;
}

void Limiter::run(float* lr, std::size_t frames) {
    for (std::size_t k = 0; k < frames; ++k) {
        const float l = lr[2 * k], r = lr[2 * k + 1];
        const float peak = std::max(std::fabs(l), std::fabs(r));
        x_[2 * at_] = l;
        x_[2 * at_ + 1] = r;
        need_[at_] = peak > kCeiling ? kCeiling / peak : 1.0f;
        // the need held over the window (every frame still in the delay), released slowly towards 1
        float hold = 1.0f;
        for (float n : need_) hold = std::min(hold, n);
        env_now_ = std::min(hold, env_now_ + (1.0f - env_now_) * kRelease);
        env_[at_] = env_now_;
        // the gain: the envelope averaged over the window; each value in it is at most the need of the frame leaving
        // the delay now (every hold window covers that frame), so that frame comes out at or under the ceiling
        float sum = 0.0f;
        for (float e : env_) sum += e;
        const float g = sum * (1.0f / float(kLookahead));
        at_ = (at_ + 1) % kLookahead;   // the oldest frame: the one that leaves now
        lr[2 * k] = x_[2 * at_] * g;
        lr[2 * k + 1] = x_[2 * at_ + 1] * g;
        if (g < 1.0f) {
            ++limited_;
            min_gain_ = std::min(min_gain_, g);
        }
    }
}

// ---- loudness (musicloud) ----

double LoudnessMeter::Biquad::run(double x, int c) {   // transposed direct form II
    const double y = b0 * x + z1[c];
    z1[c] = b1 * x - a1 * y + z2[c];
    z2[c] = b2 * x - a2 * y;
    return y;
}

LoudnessMeter::LoudnessMeter(unsigned rate) {
    const double fs = rate ? double(rate) : 48000.0, pi = 3.14159265358979323846;
    {   // stage 1: the head's high shelf (+4 dB above ~1.7 kHz)
        const double f0 = 1681.974450955533, g = 3.999843853973347, q = 0.7071752369554196;
        const double k = std::tan(pi * f0 / fs), vh = std::pow(10.0, g / 20.0), vb = std::pow(vh, 0.4996667741545416);
        const double a0 = 1.0 + k / q + k * k;
        shelf_.b0 = (vh + vb * k / q + k * k) / a0;
        shelf_.b1 = 2.0 * (k * k - vh) / a0;
        shelf_.b2 = (vh - vb * k / q + k * k) / a0;
        shelf_.a1 = 2.0 * (k * k - 1.0) / a0;
        shelf_.a2 = (1.0 - k / q + k * k) / a0;
    }
    {   // stage 2: the RLB high pass (~38 Hz)
        const double f0 = 38.13547087602444, q = 0.5003270373238773;
        const double k = std::tan(pi * f0 / fs), a0 = 1.0 + k / q + k * k;
        pass_.b0 = 1.0;
        pass_.b1 = -2.0;
        pass_.b2 = 1.0;
        pass_.a1 = 2.0 * (k * k - 1.0) / a0;
        pass_.a2 = (1.0 - k / q + k * k) / a0;
    }
    sub_len_ = std::size_t(std::lround(fs / 10.0));
}

void LoudnessMeter::add(const float* lr, std::size_t frames) {
    for (std::size_t i = 0; i < frames; ++i) {
        for (int c = 0; c < 2; ++c) {
            const double x = std::isfinite(lr[2 * i + std::size_t(c)]) ? double(lr[2 * i + std::size_t(c)]) : 0.0;
            peak_ = std::max(peak_, std::fabs(x));
            const double y = pass_.run(shelf_.run(x, c), c);
            sub_sum_ += y * y;
        }
        if (++sub_at_ == sub_len_) {   // a 100 ms step: the 400 ms block ending here
            sub_[subs_ % 4] = sub_sum_;
            ++subs_;
            sub_sum_ = 0.0;
            sub_at_ = 0;
            if (subs_ >= 4) blocks_.push_back((sub_[0] + sub_[1] + sub_[2] + sub_[3]) / double(4 * sub_len_));
        }
    }
}

double LoudnessMeter::integrated() const {
    const auto lufs = [](double ms) { return -0.691 + 10.0 * std::log10(ms); };
    const double abs_gate = std::pow(10.0, (-70.0 + 0.691) / 10.0);
    double sum = 0.0;
    std::size_t n = 0;
    for (double b : blocks_)
        if (b > abs_gate) sum += b, ++n;
    if (n == 0) return -HUGE_VAL;
    const double rel_gate = std::pow(10.0, (lufs(sum / double(n)) - 10.0 + 0.691) / 10.0);
    sum = 0.0;
    n = 0;
    for (double b : blocks_)
        if (b > abs_gate && b > rel_gate) sum += b, ++n;
    return n ? lufs(sum / double(n)) : -HUGE_VAL;
}

bool measure_loudness(const std::string& path, double& lufs, double& peak, std::string* why, const std::atomic<bool>* stop,
                      bool* stopped) {
    if (stopped) *stopped = false;
    std::unique_ptr<Decoder> d = Decoder::open(path, why);
    if (!d) return false;
    LoudnessMeter m(d->rate());
    std::vector<float> buf(2 * 4096);
    for (std::size_t got; (got = d->read(buf.data(), 4096)) > 0;) {
        if (stop && stop->load(std::memory_order_relaxed)) {
            if (stopped) *stopped = true;
            if (why) *why = "stopped";
            return false;
        }
        m.add(buf.data(), got);
    }
    lufs = m.integrated();
    peak = m.peak();
    return true;
}

float loudness_gain(double lufs, double peak) {
    if (!std::isfinite(lufs)) return 1.0f;
    double db = std::clamp(kLoudnessTarget - lufs, -kMaxCut, kMaxBoost);
    if (db > 0.0 && peak > 0.0) {   // the boost: as far as the peaks go over the Limiter's ceiling by kLimitAllowance
        const double room = 20.0 * std::log10(double(Limiter::kCeiling) / peak) + kLimitAllowance;
        db = std::min(db, std::max(0.0, room));
    }
    return float(std::pow(10.0, db / 20.0));
}

double LoudnessCache::quantize(double v, int decimals) {
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", decimals, v);
    return std::strtod(b, nullptr);
}

bool LoudnessCache::stat(const std::string& path, std::uint64_t& size, std::int64_t& time) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p = upath(path);
    const std::uintmax_t sz = fs::file_size(p, ec);
    if (ec) return false;
    const fs::file_time_type t = fs::last_write_time(p, ec);
    if (ec) return false;
    size = std::uint64_t(sz);
    time = std::int64_t(t.time_since_epoch().count());   // the system's own file time (a key, compared only)
    return true;
}

void LoudnessCache::set_file(const std::string& file) {
    std::lock_guard<std::mutex> l(m_);
    file_ = file;
}

bool LoudnessCache::load(const std::string& file) {
    set_file(file);
    std::FILE* f = file.empty() ? nullptr : open_file(file);
    if (!f) return false;
    std::string text;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    const bool ok = parse(text);
    std::lock_guard<std::mutex> l(m_);   // the songs no longer there dropped (saved with the next change)
    for (auto it = recs_.begin(); it != recs_.end();) {
        std::error_code ec;
        if (!std::filesystem::exists(upath(it->first), ec) && !ec) it = recs_.erase(it), dirty_ = true;
        else ++it;
    }
    return ok;
}

bool LoudnessCache::parse(const std::string& text) {
    std::lock_guard<std::mutex> l(m_);
    std::size_t at = 0;
    bool ok = true;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::size_t tabs[4], from = 0;
        bool good = true;
        for (std::size_t& t : tabs) {
            t = line.find('\t', from);
            if (t == std::string::npos) { good = false; break; }
            from = t + 1;
        }
        if (!good || from >= line.size()) { ok = false; continue; }
        Rec r;
        r.e.lufs = std::strtod(line.c_str(), nullptr);
        r.e.peak = std::strtod(line.c_str() + tabs[0] + 1, nullptr);
        r.size = std::strtoull(line.c_str() + tabs[1] + 1, nullptr, 10);
        r.time = std::strtoll(line.c_str() + tabs[2] + 1, nullptr, 10);
        if (line.compare(0, 4, "-inf") == 0) r.e.lufs = -HUGE_VAL;
        recs_[line.substr(tabs[3] + 1)] = r;
    }
    return ok;
}

std::string LoudnessCache::text() const {
    std::lock_guard<std::mutex> l(m_);
    std::string t = "# Burnout 3 port: CUSTOM MUSIC LOUDNESS, the songs measured (EBU R128 LUFS, sample peak, size, time, path)\n";
    char b[96];
    for (const auto& [path, r] : recs_) {
        if (std::isfinite(r.e.lufs)) std::snprintf(b, sizeof b, "%.2f\t%.5f\t%llu\t%lld\t", r.e.lufs, r.e.peak,
                                                   static_cast<unsigned long long>(r.size), static_cast<long long>(r.time));
        else std::snprintf(b, sizeof b, "-inf\t%.5f\t%llu\t%lld\t", r.e.peak, static_cast<unsigned long long>(r.size), static_cast<long long>(r.time));
        t += b;
        t += path;
        t += '\n';
    }
    return t;
}

bool LoudnessCache::get(const std::string& path, Entry& e) const {
    std::uint64_t size = 0;
    std::int64_t time = 0;
    if (!stat(path, size, time)) return false;
    std::lock_guard<std::mutex> l(m_);
    const auto it = recs_.find(path);
    if (it == recs_.end() || it->second.size != size || it->second.time != time) return false;
    e = it->second.e;
    return true;
}

void LoudnessCache::put(const std::string& path, double lufs, double peak) {
    Rec r;
    if (!stat(path, r.size, r.time)) return;
    r.e.lufs = std::isfinite(lufs) ? quantize(lufs, 2) : -HUGE_VAL;   // the file's precision (the class comment)
    r.e.peak = quantize(peak, 5);
    std::lock_guard<std::mutex> l(m_);
    recs_[path] = r;
    dirty_ = true;
}

bool LoudnessCache::save(std::string* why) {
    std::lock_guard<std::mutex> one(save_m_);
    std::string file;
    {
        std::lock_guard<std::mutex> l(m_);
        if (!dirty_) return true;
        if (file_.empty()) {
            if (why) *why = "no file";
            return false;
        }
        file = file_;
        dirty_ = false;
    }
    return write_atomic(file, text(), why);
}

void LoudnessService::set_cache_file(const std::string& file) {
    std::lock_guard<std::mutex> l(m_);
    if (file == cache_file_) return;
    cache_file_ = file;
    cache_.load(file);
}

void LoudnessService::start(const std::vector<std::string>& paths) {
    stop();
    std::lock_guard<std::mutex> l(m_);
    todo_ = paths;
    stop_ = false;
    running_ = true;
    worker_ = std::thread([this] { run(); });
}

void LoudnessService::stop() {
    stop_ = true;
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> l(m_);
    running_ = false;
    first_.clear();
}

void LoudnessService::finish() {
    if (worker_.joinable()) worker_.join();
}

void LoudnessService::run() {
    unsigned mask = 0;   // P1-c: the placement taken (0: as created)
#if defined(__vita__)
    if (place_mask) {   // as asked; refused with core 3 in it: cores 1 + 3
        mask = place_mask;
        if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            mask = 0;
            if (place_mask & 0x80000u) {
                const unsigned both = place_mask | 0x20000u, one = (place_mask & ~0x80000u) | 0x20000u;
                if (both != place_mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(both)) >= 0) mask = both;
                else if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(one)) >= 0) mask = one;
            }
        }
    }
    if (place_prio >= 64 && place_prio <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, place_prio);
    if (place_mask || place_prio) b3live::thread_label("musicloud");
#endif
    if (verbose) {
        std::size_t n = 0;
        {
            std::lock_guard<std::mutex> l(m_);
            n = todo_.size();
        }
#if defined(__vita__)
        const int prio = sceKernelGetThreadCurrentPriority();
#else
        const int prio = 0;
#endif
        std::printf("custom_music: loudness worker (P1-c): %zu songs listed, affinity 0x%X, priority %d\n", n, mask, prio);
    }
    std::size_t next = 0, since_save = 0;
    for (;;) {
        std::string p;
        {
            std::lock_guard<std::mutex> l(m_);
            if (stop_) {
                running_ = false;
                break;
            }
            if (!first_.empty()) p.swap(first_);
            else if (next < todo_.size()) p = todo_[next++];
            else {
                running_ = false;   // (under m_: a need() after this starts a new worker)
                break;
            }
        }
        LoudnessCache::Entry e;
        if (cache_.get(p, e)) continue;
        double lufs = 0.0, peak = 0.0;
        bool stopped = false;
        if (!measure_loudness(p, lufs, peak, nullptr, &stop_, &stopped)) {
            if (stopped) continue;
            lufs = -HUGE_VAL;   // unreadable: kept as such (gain 1) until the file changes
            peak = 0.0;
        }
        cache_.put(p, lufs, peak);
        ++measured_;
        if (++since_save >= 8) {   // the cache saved as it goes (a quit loses at most a few songs' work)
            cache_.save();
            since_save = 0;
        }
    }
    std::string why;
    const bool saved = cache_.save(&why);
    if (verbose)
        std::printf("custom_music: loudness worker (P1-c) done: %zu songs measured in this run%s%s%s\n", measured_.load(),
                    stop_ ? " (stopped)" : "", saved ? "" : ", the cache not saved: ", saved ? "" : why.c_str());
}

bool LoudnessService::lookup(const std::string& path, float& gain) {
    LoudnessCache::Entry e;
    if (!cache_.get(path, e)) return false;
    gain = loudness_gain(e.lufs, e.peak);
    return true;
}

bool LoudnessService::need(const std::string& path, float& gain) {
    gain = 1.0f;
    if (lookup(path, gain)) return true;
    std::uint64_t size = 0;
    std::int64_t time = 0;
    if (!LoudnessCache::stat(path, size, time)) return true;   // gone: as the file is
    std::string ext = path.substr(path.find_last_of('.') == std::string::npos ? path.size() : path.find_last_of('.'));
    for (char& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    const std::uint64_t limit = (ext == ".flac" || ext == ".wav") ? 5 * now_bytes : now_bytes;
    if (size > limit) {   // big: the worker's next (a new worker when it is done with its list)
        bool idle = false;
        {
            std::lock_guard<std::mutex> l(m_);
            if (running_) first_ = path;
            else idle = true;
        }
        if (idle) start({path});
        return false;
    }
    double lufs = 0.0, peak = 0.0;
    if (!measure_loudness(path, lufs, peak)) lufs = -HUGE_VAL, peak = 0.0;
    cache_.put(path, lufs, peak);
    ++measured_;
    cache_.save();
    if (!lookup(path, gain)) gain = 1.0f;
    return true;
}

// ---- P1-e: the scan cache ----

namespace {
std::string scan_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (const char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\t') o += "\\t";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else o.push_back(c);
    }
    return o;
}
std::string scan_unesc(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '\\' || k + 1 >= s.size()) { o.push_back(s[k]); continue; }
        const char n = s[++k];
        o.push_back(n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n);
    }
    return o;
}
}  // namespace

bool ScanCache::load(const std::string& file) {
    file_ = file;
    recs_.clear();
    dirty_ = false;
    std::FILE* f = file.empty() ? nullptr : open_file(file);
    if (!f) return false;
    std::string text;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    return parse(text);
}

bool ScanCache::parse(const std::string& text) {
    std::size_t at = 0;
    bool ok = true;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::string field[7];
        std::size_t from = 0, k = 0;
        for (; k < 6; ++k) {   // six tab-ended fields, then the path
            const std::size_t tab = line.find('\t', from);
            if (tab == std::string::npos) break;
            field[k] = line.substr(from, tab - from);
            from = tab + 1;
        }
        if (k < 6 || from >= line.size()) { ok = false; continue; }
        field[6] = line.substr(from);
        Rec r;
        r.ok = field[0] == "1";
        r.size = std::strtoull(field[1].c_str(), nullptr, 10);
        r.time = std::strtoll(field[2].c_str(), nullptr, 10);
        r.tags.title = scan_unesc(field[3]);
        r.tags.artist = scan_unesc(field[4]);
        r.tags.album = scan_unesc(field[5]);
        recs_[scan_unesc(field[6])] = r;
    }
    return ok;
}

std::string ScanCache::text() const {
    std::string t = "# Burnout 3 port: the music folder's scan (ok, size, time, title, artist, album, path)\n";
    char b[80];
    for (const auto& [path, r] : recs_) {
        std::snprintf(b, sizeof b, "%d\t%llu\t%lld\t", r.ok ? 1 : 0, static_cast<unsigned long long>(r.size), static_cast<long long>(r.time));
        t += b;
        t += scan_esc(r.tags.title) + "\t" + scan_esc(r.tags.artist) + "\t" + scan_esc(r.tags.album) + "\t" + scan_esc(path) + "\n";
    }
    return t;
}

bool ScanCache::get(const std::string& path, std::uint64_t size, std::int64_t time, bool& ok, Tags& t) const {
    const auto it = recs_.find(path);
    if (it == recs_.end() || it->second.size != size || it->second.time != time) return false;
    ok = it->second.ok;
    t = it->second.tags;
    return true;
}

void ScanCache::put(const std::string& path, std::uint64_t size, std::int64_t time, bool ok, const Tags& t) {
    Rec r;
    r.size = size;
    r.time = time;
    r.ok = ok;
    if (ok) r.tags = t;
    recs_[path] = r;
    dirty_ = true;
}

bool ScanCache::save(std::string* why) {
    if (!dirty_) return true;
    if (file_.empty()) {
        if (why) *why = "no file";
        return false;
    }
    if (!write_atomic(file_, text(), why)) return false;
    dirty_ = false;
    return true;
}

}  // namespace b3music
