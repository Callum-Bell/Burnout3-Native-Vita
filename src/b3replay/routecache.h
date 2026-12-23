// the decoded route models kept on disk (B3NATIVE_ROUTE_CACHE=<dir>; the Vita's default ux0:data/burnout3/cache,
// elsewhere off; 0 off).
#ifndef B3REPLAY_ROUTECACHE_H
#define B3REPLAY_ROUTECACHE_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>   // std::bad_alloc
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "b3asset/discfs.h"   // STREAMED.DAT's sampled ranges read off the file
#include "b3asset/model.h"
#include "b3gfx/b3gfx.h"
#include "b3report/version.h"

#if defined(__vita__)
#include <psp2/io/devctl.h>
#endif

namespace b3replay {
namespace routecache {

constexpr std::uint32_t kMagic = 0x43523342u;   // "B3RC"
constexpr std::uint32_t kFormat = 2;   // 2: FLAGUV

inline const std::string& dir() {
    static const std::string d = [] {
        const char* e = std::getenv("B3NATIVE_ROUTE_CACHE");
        if (e && *e) return std::string(std::strcmp(e, "0") == 0 ? "" : e);
#if defined(__vita__)
        return std::string("ux0:data/burnout3/cache");
#else
        return std::string();
#endif
    }();
    return d;
}

// B3NATIVE_ROUTE_CACHE_CLEAR=1 (a cold-cache test): the cache's route files removed once, at the run's first route
inline void clear_once() {
    static const bool done = [] {
        const char* e = std::getenv("B3NATIVE_ROUTE_CACHE_CLEAR");
        if (!(e && *e == '1') || dir().empty()) return true;
        std::error_code ec;
        int n = 0;
        for (std::filesystem::directory_iterator it(dir(), ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            std::error_code e2;
            if (name.rfind("route_", 0) == 0 && std::filesystem::remove(it->path(), e2)) ++n;
        }
        std::printf("[b3live] route cache (B3NATIVE_ROUTE_CACHE_CLEAR=1): %d files removed from %s\n", n, dir().c_str());
        return true;
    }();
    (void)done;
}

// B3NATIVE_ROUTECACHE_NOBUF (0 off, 1 one read, 2 pieces of 2 MB)
inline int nobuf_mode() {
    static const int m = [] { const char* e = std::getenv("B3NATIVE_ROUTECACHE_NOBUF"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    return m;
}
// B3NATIVE_ROUTE_KEY_FILE=1
inline bool key_file_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_KEY_FILE"); return e && *e == '1'; }();
    return on;
}
// B3NATIVE_ROUTE_IO_CHECK=1 (both reads, both keys, compared)
inline bool io_check() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_IO_CHECK"); return e && *e == '1'; }();
    return on;
}
// B3NATIVE_BIG_CHUNKS=1 (default 0; with track.cpp's decode in pieces): the cache file written straight from the two
// models
inline bool stream_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_BIG_CHUNKS"); return e && *e && *e != '0'; }();
    return on;
}
// B3NATIVE_ROUTE_KEY_LOG=1 (the key printed)
inline bool key_log_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_KEY_LOG"); return e && *e == '1'; }();
    return on;
}

// the route folder's last two parts ("US_C2_V1")
inline std::string file_for(const std::string& route) {
    clear_once();
    std::vector<std::string> parts;
    std::string cur;
    for (char c : route) {
        if (c == '/' || c == '\\') { if (!cur.empty()) parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
    std::string tail;
    for (std::size_t i = parts.size() > 2 ? parts.size() - 2 : 0; i < parts.size(); ++i) tail += (tail.empty() ? "" : "_") + parts[i];
    return dir().empty() || tail.empty() ? std::string() : dir() + "/route_" + tail + ".bin";
}

// B3NATIVE_ROUTE_KEY, default 1 = cheap; 0 = full: the key from the build's version, the two files' sizes and, of each
// file, its first and last 64 KB and 16 pieces of 4 KB spread evenly between.
constexpr std::size_t kKeyEnd = 64u << 10, kKeyPiece = 4u << 10, kKeyPieces = 16;   // (key_sampled and key_sampled_file)
inline std::uint64_t key_sampled(std::uint64_t h, const std::vector<std::uint8_t>& f) {
    constexpr std::size_t kEnd = kKeyEnd, kPiece = kKeyPiece, kPieces = kKeyPieces;
    const std::size_t n = f.size();
    h = b3gfx::digest_fold_u64(h, n);
    if (n <= 2 * kEnd + kPieces * kPiece) return b3gfx::digest_fold(h, f.data(), n);
    h = b3gfx::digest_fold(h, f.data(), kEnd);
    const std::size_t span = n - 2 * kEnd - kPiece;
    for (std::size_t k = 0; k < kPieces; ++k) h = b3gfx::digest_fold(h, f.data() + kEnd + span * k / (kPieces - 1), kPiece);
    return b3gfx::digest_fold(h, f.data() + n - kEnd, kEnd);
}
// key_sampled of the file at `path` (a host file, a file in a disc image or a mod's: disc::File, as read_file reads it)
// without reading it whole: the same ranges folded by the same calls in the same order.
inline bool key_sampled_file(std::uint64_t& h, const std::filesystem::path& path, std::uint64_t* size = nullptr) {
    constexpr std::size_t kEnd = kKeyEnd, kPiece = kKeyPiece, kPieces = kKeyPieces;
    ::b3asset::disc::File f;
    if (!f.open(path)) return false;
    const std::uint64_t n64 = f.size();
    if (n64 > std::uint64_t(std::size_t(-1))) return false;
    const std::size_t n = std::size_t(n64);
    std::vector<std::uint8_t> buf;
    bool ok = true;
    auto fold = [&f, &buf, &ok](std::uint64_t g, std::size_t at, std::size_t k) {
        if (!ok) return g;
        buf.resize(k);
        if (k && f.read_at(at, buf.data(), k) != std::int64_t(k)) { ok = false; return g; }
        return b3gfx::digest_fold(g, buf.data(), k);
    };
    std::uint64_t g = b3gfx::digest_fold_u64(h, n);
    if (n <= 2 * kEnd + kPieces * kPiece) g = fold(g, 0, n);
    else {
        g = fold(g, 0, kEnd);
        const std::size_t span = n - 2 * kEnd - kPiece;
        for (std::size_t k = 0; k < kPieces; ++k) g = fold(g, kEnd + span * k / (kPieces - 1), kPiece);
        g = fold(g, n - kEnd, kEnd);
    }
    if (!ok) return false;
    h = g;
    if (size) *size = n64;
    return true;
}
// B3NATIVE_ROUTE_KEY=2; `code`: the build's hash of the decoder's sources, vita/CMakeLists.txt B3_ROUTE_CODE_HASH, ""
// none
inline int key_mode() {
    static const int mode = [] { const char* e = std::getenv("B3NATIVE_ROUTE_KEY"); return e && *e ? std::atoi(e) : 1; }();
    return mode;
}
// (the key's start, shared by key and key_file)
inline std::uint64_t key_begin(int mode, const char* code) {
    const bool by_code = mode == 2 && code && *code;
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = b3gfx::digest_fold_u64(h, kFormat);
    const std::string v = by_code ? std::string("code ") + code : std::string(b3port::version()) + " " + b3port::build_date();
    return b3gfx::digest_fold(h, v.data(), v.size());
}
inline bool& key_logged() { static bool logged = false; return logged; }
inline void key_log(int mode, const char* code, std::chrono::steady_clock::time_point t0, std::size_t st_n, std::uint64_t sm_n, const char* extra) {
    const bool cheap = mode != 0;
    const bool by_code = mode == 2 && code && *code;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[b3live] PL-1 route cache key (B3NATIVE_ROUTE_KEY %d%s%s%s): %.1f ms for %.1f + %.1f MB\n", cheap ? (by_code ? 2 : 1) : 0,
                by_code ? ", the decoder's code " : "", by_code ? code : "", extra, ms, double(st_n) / 1048576.0, double(sm_n) / 1048576.0);
}
inline std::uint64_t key(const std::vector<std::uint8_t>& st, const std::vector<std::uint8_t>& sm, const char* code = "") {
    const int mode = key_mode();
    const bool cheap = mode != 0;
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t h = key_begin(mode, code);
    if (cheap) {
        h = b3gfx::digest_fold_u64(h, 0x43394B4559ull);   // "C9KEY": the cheap key's own space
        h = key_sampled(h, st);
        h = key_sampled(h, sm);
    } else {
        h = b3gfx::digest_fold_u64(h, st.size());
        h = b3gfx::digest_fold(h, st.data(), st.size());
        h = b3gfx::digest_fold_u64(h, sm.size());
        h = b3gfx::digest_fold(h, sm.data(), sm.size());
    }
    if (!key_logged()) {
        key_logged() = true;
        key_log(mode, code, t0, st.size(), sm.size(), "");
    }
    return h;
}
// B3NATIVE_ROUTE_KEY_FILE 1: key(st, <STREAMED.DAT>, code) with STREAMED.DAT's part from its sampled ranges read off
// the file at `sm_path` (key_sampled_file): the same value without the file read whole.
inline bool key_file(const std::vector<std::uint8_t>& st, const std::filesystem::path& sm_path, const char* code, std::uint64_t& out) {
    const int mode = key_mode();
    if (mode == 0) return false;
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t h = key_begin(mode, code);
    h = b3gfx::digest_fold_u64(h, 0x43394B4559ull);   // "C9KEY" (key's cheap branch, the same folds)
    h = key_sampled(h, st);
    std::uint64_t sm_n = 0;
    if (!key_sampled_file(h, sm_path, &sm_n)) return false;
    if (!key_logged()) {
        key_logged() = true;
        key_log(mode, code, t0, st.size(), sm_n, "; STREAMED.DAT's samples off the file, B3NATIVE_ROUTE_KEY_FILE 1");
    }
    out = h;
    return true;
}

// ---- the bytes ----
struct Out {
    std::vector<std::uint8_t> b;
    void raw(const void* p, std::size_t n) { const auto* c = static_cast<const std::uint8_t*>(p); b.insert(b.end(), c, c + n); }
    template <class T> void pod(const T& v) { raw(&v, sizeof v); }
    void u64(std::uint64_t v) { pod(v); }
    void str(const std::string& s) { u64(s.size()); raw(s.data(), s.size()); }
    template <class T> void vec(const std::vector<T>& v) { u64(v.size()); if (!v.empty()) raw(v.data(), v.size() * sizeof(T)); }
};
// Out's calls counted only (the file's size before it is written)
struct OutCount {
    std::uint64_t n = 0;
    void raw(const void*, std::size_t k) { n += k; }
    template <class T> void pod(const T& v) { raw(&v, sizeof v); }
    void u64(std::uint64_t v) { pod(v); }
    void str(const std::string& s) { u64(s.size()); raw(s.data(), s.size()); }
    template <class T> void vec(const std::vector<T>& v) { u64(v.size()); if (!v.empty()) raw(v.data(), v.size() * sizeof(T)); }
};
// Out's calls into an unbuffered FILE through a 256 KB buffer (pieces of 256 KB or more written straight)
struct OutFile {
    std::FILE* f = nullptr;
    std::vector<std::uint8_t> b;
    std::size_t used = 0;
    bool ok = true;
    explicit OutFile(std::FILE* fh) : f(fh), b(std::size_t(256) << 10) {}
    void flush() {
        if (ok && used) ok = std::fwrite(b.data(), 1, used, f) == used;
        used = 0;
    }
    void raw(const void* p, std::size_t k) {
        if (!ok || !k) return;
        if (used + k > b.size()) flush();
        if (k >= b.size()) { ok = ok && std::fwrite(p, 1, k, f) == k; return; }
        std::memcpy(b.data() + used, p, k);
        used += k;
    }
    template <class T> void pod(const T& v) { raw(&v, sizeof v); }
    void u64(std::uint64_t v) { pod(v); }
    void str(const std::string& s) { u64(s.size()); raw(s.data(), s.size()); }
    template <class T> void vec(const std::vector<T>& v) { u64(v.size()); if (!v.empty()) raw(v.data(), v.size() * sizeof(T)); }
};
// In's calls on `n` bytes of an unbuffered FILE through a 256 KB buffer (pieces of 64 KB or more read straight)
struct InFile {
    std::FILE* f = nullptr;
    std::size_t n = 0, at = 0;
    bool ok = true;
    std::vector<std::uint8_t> b;
    std::size_t pos = 0, len = 0;   // b's unread bytes [pos, len)
    InFile(std::FILE* fh, std::size_t total) : f(fh), n(total), b(std::size_t(256) << 10) {}
    bool raw(void* d, std::size_t k) {
        if (!ok || k > n - at) { ok = false; return false; }
        auto* o = static_cast<std::uint8_t*>(d);
        at += k;
        const std::size_t have = std::min(k, len - pos);
        if (have) { std::memcpy(o, b.data() + pos, have); pos += have; o += have; k -= have; }
        if (!k) return true;
        if (k >= (std::size_t(64) << 10)) {
            if (std::fread(o, 1, k, f) != k) ok = false;
            return ok;
        }
        const std::size_t left = n - at + k;   // the file's bytes not in b yet (k of them wanted now)
        len = std::min(b.size(), left);
        pos = 0;
        if (std::fread(b.data(), 1, len, f) != len) { ok = false; len = 0; return false; }
        std::memcpy(o, b.data(), k);
        pos = k;
        return true;
    }
    template <class T> void pod(T& v) { raw(&v, sizeof v); }
    std::uint64_t u64() { std::uint64_t v = 0; pod(v); return v; }
    std::size_t count(std::size_t each) {
        const std::uint64_t c = u64();
        if (!ok || (each && c > (n - at) / each) || c > (std::uint64_t(1) << 31)) { ok = false; return 0; }
        return std::size_t(c);
    }
    void str(std::string& s) { const std::size_t k = count(1); s.resize(k); if (k) raw(&s[0], k); }
    template <class T> void vec(std::vector<T>& v) { const std::size_t k = count(sizeof(T)); v.resize(k); if (k) raw(v.data(), k * sizeof(T)); }
};
struct In {
    const std::uint8_t* p = nullptr;
    std::size_t n = 0, at = 0;
    bool ok = true;
    bool raw(void* d, std::size_t k) {
        if (!ok || k > n - at) { ok = false; return false; }
        if (k) std::memcpy(d, p + at, k);
        at += k;
        return true;
    }
    template <class T> void pod(T& v) { raw(&v, sizeof v); }
    std::uint64_t u64() { std::uint64_t v = 0; pod(v); return v; }
    std::size_t count(std::size_t each) {
        const std::uint64_t c = u64();
        if (!ok || (each && c > (n - at) / each) || c > (std::uint64_t(1) << 31)) { ok = false; return 0; }
        return std::size_t(c);
    }
    void str(std::string& s) { const std::size_t k = count(1); s.resize(k); if (k) raw(&s[0], k); }
    template <class T> void vec(std::vector<T>& v) { const std::size_t k = count(sizeof(T)); v.resize(k); if (k) raw(v.data(), k * sizeof(T)); }
};

template <class O> inline void put(O& o, const b3asset::Model& m) {
    o.vec(m.vertices);
    o.vec(m.indices);
    o.u64(m.draws.size());
    for (const auto& d : m.draws) {
        o.pod(d.first_index); o.pod(d.index_count); o.pod(d.texture); o.pod(d.material); o.pod(d.colour);
        o.str(d.part);
        o.pod(d.blend); o.pod(d.tint); o.pod(d.alpha_ref); o.pod(d.transform); o.pod(d.param[0]); o.pod(d.param[1]);
        o.pod(d.entry); o.pod(d.glass_entry); o.pod(d.anim);
    }
    o.u64(m.textures.size());
    for (const auto& t : m.textures) {
        o.str(t.name);
        o.pod(t.translucent);
        o.u64(t.levels.size());
        for (const auto& l : t.levels) { o.pod(l.w); o.pod(l.h); o.vec(l.rgba); }
    }
    o.vec(m.transforms);
    o.vec(m.transform_tints);
    o.u64(m.prop_transforms.size());
    for (const auto& [a, b] : m.prop_transforms) { o.pod(a); o.pod(b); }
    o.u64(m.track_anims.size());
    for (const auto& a : m.track_anims) {
        o.pod(a.material); o.pod(a.flags); o.vec(a.frames); o.vec(a.number); o.pod(a.p12); o.pod(a.p13); o.pod(a.f14); o.pod(a.f18);
    }
    o.pod(m.colour_scale);
    o.vec(m.waypoints);
    o.raw(m.bmin, sizeof m.bmin);
    o.raw(m.bmax, sizeof m.bmax);
    o.u64(m.stats.size());
    for (const auto& [k, v] : m.stats) { o.str(k); o.u64(v); }
    o.u64(m.notes.size());
    for (const auto& s : m.notes) o.str(s);
}
template <class I> inline void get(I& in, b3asset::Model& m) {
    m = b3asset::Model{};
    in.vec(m.vertices);
    in.vec(m.indices);
    m.draws.resize(in.count(24));
    for (auto& d : m.draws) {
        in.pod(d.first_index); in.pod(d.index_count); in.pod(d.texture); in.pod(d.material); in.pod(d.colour);
        in.str(d.part);
        in.pod(d.blend); in.pod(d.tint); in.pod(d.alpha_ref); in.pod(d.transform); in.pod(d.param[0]); in.pod(d.param[1]);
        in.pod(d.entry); in.pod(d.glass_entry); in.pod(d.anim);
    }
    m.textures.resize(in.count(16));
    for (auto& t : m.textures) {
        in.str(t.name);
        in.pod(t.translucent);
        t.levels.resize(in.count(16));
        for (auto& l : t.levels) { in.pod(l.w); in.pod(l.h); in.vec(l.rgba); }
    }
    in.vec(m.transforms);
    in.vec(m.transform_tints);
    m.prop_transforms.resize(in.count(8));
    for (auto& pt : m.prop_transforms) { in.pod(pt.first); in.pod(pt.second); }
    m.track_anims.resize(in.count(16));
    for (auto& a : m.track_anims) {
        in.pod(a.material); in.pod(a.flags); in.vec(a.frames); in.vec(a.number); in.pod(a.p12); in.pod(a.p13); in.pod(a.f14); in.pod(a.f18);
    }
    in.pod(m.colour_scale);
    in.vec(m.waypoints);
    in.raw(m.bmin, sizeof m.bmin);
    in.raw(m.bmax, sizeof m.bmax);
    const std::size_t ns = in.count(16);
    for (std::size_t i = 0; i < ns && in.ok; ++i) {
        std::string k;
        in.str(k);
        m.stats[k] = in.u64();
    }
    m.notes.resize(in.count(8));
    for (auto& s : m.notes) in.str(s);
}

// what the cache holds of a route's decode
struct Core {
    b3asset::Model mh, ml;
    std::vector<std::size_t> rasters;
    std::vector<std::array<float, 3>> water_units;
};
// the file's bytes into `o` (Out, OutCount, OutFile): the 24-byte head (`len`: the length after it), then the payload
template <class O> inline void put_file(O& o, std::uint64_t k, std::uint64_t len, const b3asset::Model& mh, const b3asset::Model& ml,
                                        const std::vector<std::size_t>& rasters, const std::vector<std::array<float, 3>>& water_units) {
    o.pod(kMagic);
    o.pod(kFormat);
    o.u64(k);
    o.u64(len);
    o.u64(rasters.size());
    for (std::size_t r : rasters) o.u64(r);
    o.vec(water_units);
    put(o, mh);
    put(o, ml);
}
inline std::vector<std::uint8_t> bytes_of(std::uint64_t k, const b3asset::Model& mh, const b3asset::Model& ml, const std::vector<std::size_t>& rasters,
                                          const std::vector<std::array<float, 3>>& water_units) {
    Out o;
    put_file(o, k, 0, mh, ml, rasters, water_units);   // (the length after the header, set below)
    const std::uint64_t len = o.b.size() - 24;
    std::memcpy(o.b.data() + 16, &len, 8);
    return std::move(o.b);
}
// `nobuf` 1 / 2: the FILE unbuffered since its open: one fread (1 without LOAD-1's chunk), else the pieces (LOAD-1's
// chunk if set, else 2 MB). The same bytes in every case.
inline bool read_body(std::FILE* f, std::vector<std::uint8_t>& b, int nobuf, std::size_t chunk) {
    if (chunk == 0 && nobuf <= 1) return std::fread(b.data(), 1, b.size(), f) == b.size();
    if (nobuf == 0) std::setvbuf(f, nullptr, _IONBF, 0);
    const std::size_t piece = chunk ? chunk : std::size_t(2) << 20;
    bool ok = true;
    for (std::size_t at = 0; ok && at < b.size(); at += piece) {
        const std::size_t n = std::min(piece, b.size() - at);
        ok = std::fread(b.data() + at, 1, n, f) == n;
    }
    return ok;
}
// B3NATIVE_ROUTE_IO_CHECK 1: the file at `path` read again the other way (buffered when `nobuf`, else unbuffered), its
// head and payload compared with `head` / `b`. false: they differ (the file then not used).
inline bool check_body(const std::string& path, const std::vector<std::uint8_t>& b, int nobuf, const std::uint8_t* head) {
    const char* how = nobuf ? "unbuffered (B3NATIVE_ROUTECACHE_NOBUF) against buffered" : "buffered against unbuffered";
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        std::printf("[b3live] L1 route cache read check (B3NATIVE_ROUTE_IO_CHECK 1, %s): not opened again, not compared\n", how);
        std::fflush(stdout);
        return true;
    }
    if (!nobuf) std::setvbuf(f, nullptr, _IONBF, 0);
    bool same = false, read = false;
    try {
        std::vector<std::uint8_t> c(b.size());
        std::uint8_t h2[24];
        read = std::fread(h2, 1, 24, f) == 24 && std::fread(c.data(), 1, c.size(), f) == c.size();
        same = read && std::memcmp(h2, head, 24) == 0 && c == b;
    } catch (const std::bad_alloc&) {
        read = false;
    }
    std::fclose(f);
    if (!read) {
        std::printf("[b3live] L1 route cache read check (B3NATIVE_ROUTE_IO_CHECK 1, %s): %zu bytes, the second read failed, not compared\n", how, b.size());
        std::fflush(stdout);
        return true;
    }
    std::printf("[b3live] L1 route cache read check (B3NATIVE_ROUTE_IO_CHECK 1, %s): %zu bytes %s\n", how, b.size(),
                same ? "equal" : "DIFFER (the file not used: the route decoded)");
    std::fflush(stdout);
    return same;
}
inline bool load(const std::string& path, std::uint64_t k, Core& c, double* ms = nullptr) {
    auto t = std::chrono::steady_clock::now();
    auto lap = [&t, ms](int i) {
        const auto n = std::chrono::steady_clock::now();
        if (ms) ms[i] = std::chrono::duration<double, std::milli>(n - t).count();
        t = n;
    };
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    const bool streamed = stream_on() && !io_check();
    const int nobuf = nobuf_mode();
    if (nobuf || streamed) std::setvbuf(f, nullptr, _IONBF, 0);   // before any read (the head's too)
    std::vector<std::uint8_t> b;
    std::uint8_t head[24];
    bool ok = std::fread(head, 1, 24, f) == 24;
    std::uint32_t magic = 0, format = 0;
    std::uint64_t fk = 0, len = 0;
    if (ok) {
        std::memcpy(&magic, head, 4);
        std::memcpy(&format, head + 4, 4);
        std::memcpy(&fk, head + 8, 8);
        std::memcpy(&len, head + 16, 8);
        ok = magic == kMagic && format == kFormat && fk == k && len < (std::uint64_t(1) << 31);
    }
    lap(0);
    if (ok && streamed) {   // straight into the models (a bad_alloc: not read, the route decoded)
        bool good = false;
        try {
            InFile in(f, std::size_t(len));
            c.rasters.resize(in.count(8));
            for (auto& r : c.rasters) r = std::size_t(in.u64());
            in.vec(c.water_units);
            get(in, c.mh);
            get(in, c.ml);
            good = in.ok && in.at == in.n;
        } catch (const std::bad_alloc&) {
            good = false;
        }
        std::fclose(f);
        if (!good) c = Core{};
        lap(1);
        lap(2);
        return good;
    }
    if (ok) {
        try {   // a payload the heap cannot hold is a miss, not a failed route
            b.resize(std::size_t(len));
        } catch (const std::bad_alloc&) {
            std::fclose(f);
            return false;
        }
        // B3NATIVE_LOAD_CHUNK_KB, discfs.cpp read_file: in pieces, the game's reads between them (the same bytes)
        static const std::size_t chunk = [] { const char* e = std::getenv("B3NATIVE_LOAD_CHUNK_KB"); return e && *e ? std::size_t(std::max(0, std::atoi(e))) << 10 : std::size_t(0); }();
        ok = read_body(f, b, nobuf, chunk);
    }
    std::fclose(f);
    if (ok && io_check()) ok = check_body(path, b, nobuf, head);   // the payload read the other way too
    lap(1);
    if (!ok) return false;
    In in{b.data(), b.size(), 0, true};
    try {   // the models' copies out of heap are a miss
        c.rasters.resize(in.count(8));
        for (auto& r : c.rasters) r = std::size_t(in.u64());
        in.vec(c.water_units);
        get(in, c.mh);
        get(in, c.ml);
    } catch (const std::bad_alloc&) {
        c = Core{};
        return false;
    }
    lap(2);
    return in.ok && in.at == in.n;
}

// the card's free bytes (-1: not known)
inline long long free_bytes(const std::string& d) {
#if defined(__vita__)
    (void)d;
    SceIoDevInfo info{};
    if (sceIoDevctl("ux0:", 0x3001, nullptr, 0, &info, sizeof info) < 0) return -1;
    return (long long)info.free_size;
#else
    std::error_code ec;
    const auto s = std::filesystem::space(d, ec);
    return ec ? -1 : (long long)s.available;
#endif
}

// the room for a file of `size` bytes at `path` (write's tests: the cache's size, the oldest files removed, the card's
// floor); false: not written (why)
inline bool make_room(const std::string& path, long long size, std::string* why) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(path);
    fs::create_directories(p.parent_path(), ec);
    const long long cap = (long long)std::max(0, std::atoi(std::getenv("B3NATIVE_ROUTE_CACHE_MB") ? std::getenv("B3NATIVE_ROUTE_CACHE_MB") : "768")) << 20;
    const long long floor = (long long)std::max(0, std::atoi(std::getenv("B3NATIVE_ROUTE_CACHE_FREE_MB") ? std::getenv("B3NATIVE_ROUTE_CACHE_FREE_MB") : "256")) << 20;
    if (size > cap) { if (why) *why = "over the cache's size"; return false; }
    // the other files, oldest first
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    long long total = 0;
    for (fs::directory_iterator it(p.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const auto& e = *it;
        const std::string n = e.path().filename().string();
        if (n.rfind("route_", 0) != 0 || e.path() == p) continue;
        std::error_code e2;
        const auto sz = fs::file_size(e.path(), e2);
        if (e2) continue;
        total += (long long)sz;
        files.emplace_back(fs::last_write_time(e.path(), e2), e.path());
    }
    std::sort(files.begin(), files.end());
    for (std::size_t i = 0; i < files.size() && total + size > cap; ++i) {
        std::error_code e2;
        const auto sz = fs::file_size(files[i].second, e2);
        if (fs::remove(files[i].second, e2)) total -= (long long)sz;
    }
    std::error_code e3;
    fs::remove(p, e3);   // (its old version: not counted against the free space)
    const long long fr = free_bytes(p.parent_path().string());
    if (fr >= 0 && fr - size < floor) { if (why) *why = "the card's free space"; return false; }
    return true;
}
// `b` written to `path` (a temporary first, renamed); the oldest other cache files removed while the cache would pass
// its size; nothing written when the card would keep less free than the floor. The reason in `why` when not written.
inline bool write(const std::string& path, const std::vector<std::uint8_t>& b, std::string* why) {
    namespace fs = std::filesystem;
    std::error_code e3;
    const fs::path p(path);
    if (!make_room(path, (long long)b.size(), why)) return false;
    const std::string tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) { if (why) *why = "cannot open " + tmp; return false; }
    if (nobuf_mode()) std::setvbuf(f, nullptr, _IONBF, 0);   // the one fwrite straight through
    const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    if (std::fclose(f) != 0 || !ok) {
        fs::remove(tmp, e3);
        if (why) *why = "write failed";
        return false;
    }
    fs::rename(tmp, p, e3);
    if (e3) { fs::remove(tmp, e3); if (why) *why = "rename failed"; return false; }
    return true;
}
// the file bytes_of would give, written straight from the models (no image of the whole file); `bytes`: the file's size
inline bool write_models(const std::string& path, std::uint64_t k, const b3asset::Model& mh, const b3asset::Model& ml,
                         const std::vector<std::size_t>& rasters, const std::vector<std::array<float, 3>>& water_units, std::string* why,
                         std::uint64_t* bytes) {
    namespace fs = std::filesystem;
    OutCount c;
    put_file(c, k, 0, mh, ml, rasters, water_units);
    if (bytes) *bytes = c.n;
    if (!make_room(path, (long long)c.n, why)) return false;
    const std::string tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) { if (why) *why = "cannot open " + tmp; return false; }
    std::setvbuf(f, nullptr, _IONBF, 0);
    bool ok = false;
    {
        OutFile o(f);
        put_file(o, k, c.n - 24, mh, ml, rasters, water_units);
        o.flush();
        ok = o.ok;
    }
    std::error_code e3;
    if (std::fclose(f) != 0 || !ok) {
        fs::remove(tmp, e3);
        if (why) *why = "write failed";
        return false;
    }
    fs::rename(tmp, fs::path(path), e3);
    if (e3) { fs::remove(tmp, e3); if (why) *why = "rename failed"; return false; }
    return true;
}

}  // namespace routecache
}  // namespace b3replay

#endif
