// vu0_audit.h -- the VU0 residue audit (native mode S1b): which VU0 register lanes and data-memory qwords each VU0
// launch leaves that later code reads, so a native kernel knows what it must produce.
//   b3asm::state()          -> audit_state(__FILE__, __LINE__): each translated asm statement calls it once
//   b3asm::vcallms(s, e)    -> audit_vcallms(s, e, __FILE__, __LINE__): the launch.
//   - An asm statement: its instructions are read from the source line's comments
//   - A launch (image from CGtVu0CodeManager's current pointer 0x004E2D58, entry)
#ifndef B3NATIVE_VU0_AUDIT_H
#define B3NATIVE_VU0_AUDIT_H

#include "b3host/eeasm.h"
#include "../../gen/native/vu0/vu0_residue_gen.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ios>
#include <locale>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace b3native::platform {
std::uint8_t* vu0_data_bytes();   // platform_vu0.h (the game's one VU0)
}

namespace b3native::vu0audit {

constexpr unsigned kBitVi = 128, kBitAcc = 144, kBitQ = 148, kBitI = 149, kBitR = 150, kBitP = 151, kBitMac = 152,
                   kBitStatus = 153, kBitClip = 154, kBits = 160;
constexpr unsigned kData = 1000;   // report index of data qword q: kData + q

struct Bits {
    std::uint32_t w[5] = {};
    void set(unsigned b) { w[b >> 5] |= 1u << (b & 31); }
    bool has(unsigned b) const { return (w[b >> 5] >> (b & 31)) & 1u; }
    bool any() const { return w[0] | w[1] | w[2] | w[3] | w[4]; }
};

inline std::string bit_name(unsigned b) {
    if (b >= kData) return "data[" + std::to_string(b - kData) + "]";
    if (b < 128) return "vf" + std::to_string(b / 4) + "." + "xyzw"[b % 4];
    if (b < kBitAcc) return "vi" + std::to_string(b - kBitVi);
    if (b < kBitQ) return std::string("acc.") + "xyzw"[b - kBitAcc];
    static const char* const n[] = {"Q", "I", "R", "P", "MAC", "STATUS", "CLIP"};
    return b - kBitQ < 7 ? n[b - kBitQ] : "bit" + std::to_string(b);
}
// "vf22.w" / "vi1" / "acc.x" / "Q" ... -> bit, or -1
inline int bit_from_name(const std::string& s) {
    for (unsigned b = 0; b < kBitClip + 1; ++b)
        if (bit_name(b) == s) return int(b);
    return -1;
}

// ---- one asm instruction's effect on the register file
struct Insn {
    Bits rd, wr;
    bool vcallms = false;
    bool unknown = false;   // VU operands in an instruction this parser does not know
    std::string text;
};

inline unsigned lanes_of(const std::string& dest) {   // ".xyz" -> lane mask (bit l = lane l)
    unsigned m = 0;
    for (char c : dest) {
        if (c == 'x') m |= 1;
        else if (c == 'y') m |= 2;
        else if (c == 'z') m |= 4;
        else if (c == 'w') m |= 8;
    }
    return m;
}
inline std::string trim(const std::string& s) {
    std::size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// an operand: kind 'f' ($vfN, lane = its broadcast suffix or -1), 'i' ($viN), 'a' ($ACC), 'q', 'I', 'r', 'l' (a C++
// local %N or a GPR / memory operand: not the VU0 register file)
struct Opnd { char kind = 'l'; int reg = 0; int lane = -1; };
inline Opnd opnd(const std::string& t0) {
    const std::string t = trim(t0);
    Opnd o;
    if (t.rfind("$vf", 0) == 0) {
        o.kind = 'f';
        std::size_t k = 3;
        while (k < t.size() && t[k] >= '0' && t[k] <= '9') o.reg = o.reg * 10 + (t[k++] - '0');
        if (k < t.size()) {
            const char c = t[k];
            o.lane = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1;
        }
    } else if (t.rfind("$vi", 0) == 0) {
        o.kind = 'i';
        o.reg = std::atoi(t.c_str() + 3);
    } else if (t.rfind("$ACC", 0) == 0) {
        o.kind = 'a';
    } else if (t == "$Q") {
        o.kind = 'q';
    } else if (t == "$I") {
        o.kind = 'I';
    } else if (t == "$R" || t == "R") {
        o.kind = 'r';
    }
    return o;
}

// the effect of one instruction (its comment text, e.g. "vmaddax.xyz $ACC, $vf1, $vf2x")
inline Insn parse_insn(const std::string& text) {
    Insn in;
    in.text = text;
    std::string mn = text, ops;
    if (std::size_t sp = text.find_first_of(" \t"); sp != std::string::npos) {
        mn = text.substr(0, sp);
        ops = text.substr(sp + 1);
    }
    std::vector<Opnd> o;
    {
        std::size_t a = 0;
        while (a <= ops.size() && !ops.empty()) {
            std::size_t c = ops.find(',', a);
            o.push_back(opnd(ops.substr(a, c == std::string::npos ? std::string::npos : c - a)));
            if (c == std::string::npos) break;
            a = c + 1;
        }
    }
    std::string base = mn, dest;
    if (std::size_t d = mn.find('.'); d != std::string::npos && d > 0) {
        base = mn.substr(0, d);
        dest = mn.substr(d + 1);
    }
    const auto rd_vf = [&](const Opnd& x, unsigned mask) {
        if (x.kind != 'f' || x.reg == 0) return;
        if (x.lane >= 0) { in.rd.set(unsigned(x.reg * 4 + x.lane)); return; }
        for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) in.rd.set(unsigned(x.reg * 4) + l);
    };
    const auto wr_vf = [&](const Opnd& x, unsigned mask) {
        if (x.kind == 'a') { for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) in.wr.set(kBitAcc + l); return; }
        if (x.kind != 'f' || x.reg == 0) return;
        for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) in.wr.set(unsigned(x.reg * 4) + l);
    };
    const auto ctl = [](int r) -> int {   // a control register number -> bit (VI1..15, R, I, Q) or -1
        if (r >= 1 && r <= 15) return int(kBitVi) + r;
        if (r == 20) return int(kBitR);
        if (r == 21) return int(kBitI);
        if (r == 22) return int(kBitQ);
        return -1;
    };
    if (mn == ".word") {   // retail bytes: VCALLMS is 0x4A000038 | imm << 6 (COP2 CO, funct 0x38)
        const unsigned long w = o.empty() ? 0 : std::strtoul(trim(ops).c_str(), nullptr, 16);
        in.vcallms = (w & 0xFE00003Fu) == 0x4A000038u;
        return in;
    }
    if (base == "vcallms" || base == "vcallmsr") { in.vcallms = true; return in; }
    if (base == "lqc2") { if (!o.empty()) wr_vf(o[0], 15); return in; }
    if (base == "sqc2") { if (!o.empty()) rd_vf(o[0], 15); return in; }
    if (base == "qmtc2") { if (o.size() > 1) wr_vf(o[1], 15); return in; }
    if (base == "qmfc2") { if (o.size() > 1) rd_vf(o[1], 15); return in; }
    if (base == "ctc2") { if (o.size() > 1 && o[1].kind == 'i') if (int b = ctl(o[1].reg); b >= 0) in.wr.set(unsigned(b)); return in; }
    if (base == "cfc2") { if (o.size() > 1 && o[1].kind == 'i') if (int b = ctl(o[1].reg); b >= 0) in.rd.set(unsigned(b)); return in; }
    if (base == "vwaitq" || base == "vnop") return in;
    if (base == "vdiv" || base == "vsqrt" || base == "vrsqrt") {
        for (std::size_t k = 1; k < o.size(); ++k) rd_vf(o[k], 15);
        in.wr.set(kBitQ);
        return in;
    }
    if (base == "vrinit" || base == "vrxor") {
        if (base == "vrxor") in.rd.set(kBitR);
        for (std::size_t k = 1; k < o.size(); ++k) rd_vf(o[k], 15);
        in.wr.set(kBitR);
        return in;
    }
    if (base == "vrnext" || base == "vrget") {
        in.rd.set(kBitR);
        if (base == "vrnext") in.wr.set(kBitR);
        if (!o.empty()) wr_vf(o[0], lanes_of(dest));
        return in;
    }
    if (base.size() > 1 && base[0] == 'v') {
        const unsigned mask = lanes_of(dest);
        static const char* const kArith[] = {"vadd", "vsub", "vmul", "vmadd", "vmsub", "vmax", "vmini", "vabs", "vmove", "vmr32",
                                             "vftoi", "vitof", "vopmula", "vopmsub", "vmfir", "vclip"};
        bool known = false;
        for (const char* k : kArith) if (base.rfind(k, 0) == 0) known = true;
        if (known && !o.empty()) {
            const bool acc_in = base.rfind("vmadd", 0) == 0 || base.rfind("vmsub", 0) == 0 || base.rfind("vopmsub", 0) == 0;
            if (acc_in) for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) in.rd.set(kBitAcc + l);
            const bool mr32 = base == "vmr32";
            for (std::size_t k = 1; k < o.size(); ++k) {
                if (o[k].kind == 'q') in.rd.set(kBitQ);
                else if (o[k].kind == 'I') in.rd.set(kBitI);
                else if (o[k].kind == 'a') { for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) in.rd.set(kBitAcc + l); }
                else if (mr32) { unsigned m = 0; for (unsigned l = 0; l < 4; ++l) if (mask & (1u << l)) m |= 1u << ((l + 1) & 3); rd_vf(o[k], m); }
                else if (base.rfind("vopm", 0) == 0) rd_vf(o[k], 7);
                else rd_vf(o[k], mask);
            }
            wr_vf(o[0], mask);
            return in;
        }
    }
    // anything else: an operand of the VU0 register file makes it unknown (read + write, counted); otherwise no effect
    for (const Opnd& x : o) {
        if (x.kind == 'l') continue;
        in.unknown = true;
        if (x.kind == 'f') { rd_vf(x, 15); wr_vf(x, 15); }
        else if (x.kind == 'i') { if (int b = ctl(x.reg); b >= 0) { in.rd.set(unsigned(b)); in.wr.set(unsigned(b)); } }
        else if (x.kind == 'a') { for (unsigned l = 0; l < 4; ++l) { in.rd.set(kBitAcc + l); in.wr.set(kBitAcc + l); } }
        else if (x.kind == 'q') { in.rd.set(kBitQ); in.wr.set(kBitQ); }
        else if (x.kind == 'I') { in.rd.set(kBitI); in.wr.set(kBitI); }
        else if (x.kind == 'r') { in.rd.set(kBitR); in.wr.set(kBitR); }
    }
    return in;
}

// a source line -> its instructions (the comments eeasm.py writes; decomp2host's own comments skipped)
struct Stmt {
    std::vector<Insn> insns;
    bool opaque = false;   // no instruction comment: hand-written code (or the file was not found)
    std::string where;     // "file:line"
};
inline Stmt parse_line(const std::string& line, std::string where) {
    Stmt s;
    s.where = std::move(where);
    for (std::size_t a = line.find("/*"); a != std::string::npos; a = line.find("/*", a + 2)) {
        const std::size_t b = line.find("*/", a + 2);
        if (b == std::string::npos) break;
        const std::string t = trim(line.substr(a + 2, b - a - 2));
        if (t.empty() || t.rfind("decomp2host", 0) == 0 || t.find("asm translated") != std::string::npos) continue;
        s.insns.push_back(parse_insn(t));
    }
    s.opaque = s.insns.empty();
    return s;
}

// ---- the shadow
struct Audit {
    std::mutex mu;
    std::thread::id owner{};
    bool have_owner = false;
    std::uint16_t tag[kBits][2] = {};    // writer ids (0: EE / nothing)
    std::uint16_t dtag[256][2] = {};
    std::vector<std::string> writers{"EE"};
    std::unordered_map<std::string, std::uint16_t> writer_ids;
    std::map<std::string, std::uint64_t> launches;                    // "image:entry" -> launches
    // (writer entry "image:entry", bit) -> reader -> count
    std::map<std::pair<std::string, unsigned>, std::map<std::string, std::uint64_t>> reads;
    std::map<std::string, std::uint64_t> opaque, unknown;             // lines
    std::uint64_t other_threads = 0, statements = 0, no_sets = 0;
    std::map<std::string, std::uint64_t> missing_sets;
    std::unordered_map<std::string, std::vector<std::string>> files;   // source lines by path
    std::unordered_map<const char*, std::unordered_map<unsigned, Stmt>> stmts;
    const Stmt* cur = nullptr;   // the statement whose state() call came last
    std::size_t cur_next = 0;    // the first instruction of cur not yet applied
    // image name provider (tests replace it): CGtVu0CodeManager::gmpCurrentVu0Code
    std::string (*image_name)() = [] {
        char b[16];
        std::snprintf(b, sizeof b, "%08X", b3host::guest_global<std::uint32_t>(0x004E2D58u) & 0x01FFFFFFu);
        return std::string(b);
    };
    std::uint8_t* (*data_bytes)() = [] { return b3native::platform::vu0_data_bytes(); };
    // recording
    std::FILE* rec = nullptr;
    std::map<std::string, std::uint64_t> rec_seen, rec_n;
    std::uint64_t rec_every = 37, rec_max = 20000;
    std::vector<std::string> rec_entries;
    bool init_done = false;

    std::uint16_t writer_id(const std::string& name) {
        auto it = writer_ids.find(name);
        if (it != writer_ids.end()) return it->second;
        writers.push_back(name);
        return writer_ids[name] = std::uint16_t(writers.size() - 1);
    }
    void read_bit(unsigned b, const std::string& reader) {
        const std::uint16_t* t = b >= kData ? dtag[b - kData] : tag[b];
        for (int k = 0; k < 2; ++k)
            if (t[k]) ++reads[{writers[t[k]], b}][reader];
    }
    void apply(const Insn& in, const std::string& where) {
        if (in.unknown) ++unknown[where + " " + in.text];
        const std::string reader = "EE " + where + " " + in.text;
        for (unsigned b = 0; b < kBits; ++b) if (in.rd.has(b)) read_bit(b, reader);
        for (unsigned b = 0; b < kBits; ++b) if (in.wr.has(b)) tag[b][0] = tag[b][1] = 0;
    }
    const std::vector<std::string>& file_lines(const char* file) {
        auto it = files.find(file);
        if (it != files.end()) return it->second;
        std::vector<std::string> v;
        std::string root;
        if (const char* r = std::getenv("B3_VU0_AUDIT_ROOT"); r && *r) root = std::string(r) + "/";
        std::ifstream f(root + file);
        for (std::string l; std::getline(f, l);) v.push_back(l);
        return files[file] = std::move(v);
    }
    const Stmt& stmt(const char* file, unsigned line) {
        auto& by_line = stmts[file];
        auto it = by_line.find(line);
        if (it != by_line.end()) return it->second;
        const auto& L = file_lines(file);
        std::string where = std::string(file) + ":" + std::to_string(line);
        return by_line[line] = parse_line(line >= 1 && line <= L.size() ? L[line - 1] : std::string(), where);
    }
    // the game thread: the first one to launch (statements before any launch change no tag that matters)
    bool mine(bool launching = false) {
        const auto id = std::this_thread::get_id();
        if (!have_owner) {
            if (!launching) return true;
            owner = id;
            have_owner = true;
        }
        if (id != owner) { ++other_threads; return false; }
        return true;
    }
    void init();
    void finish_cur() {   // the rest of the previous statement (no launch came): apply it now
        if (!cur) return;
        for (; cur_next < cur->insns.size(); ++cur_next)
            if (!cur->insns[cur_next].vcallms) apply(cur->insns[cur_next], cur->where);
        cur = nullptr;
    }
    void on_stmt(const char* file, unsigned line) {
        std::lock_guard<std::mutex> lk(mu);
        init();
        if (!mine()) return;
        finish_cur();
        ++statements;
        const Stmt& s = stmt(file, line);
        if (s.opaque) {
            ++opaque[s.where];
            const std::string reader = "opaque " + s.where;
            for (unsigned b = 0; b < kBits; ++b) read_bit(b, reader);
            return;
        }
        cur = &s;
        cur_next = 0;
        for (; cur_next < s.insns.size() && !s.insns[cur_next].vcallms; ++cur_next) apply(s.insns[cur_next], s.where);
        if (cur_next >= s.insns.size()) cur = nullptr;
    }
    void launch(b3asm::State& st, std::uint32_t entry, const char* file, unsigned line);
    void report();
    // forget every tag, count and writer (the providers and parsed statements stay)
    void reset() {
        std::lock_guard<std::mutex> lk(mu);
        std::memset(tag, 0, sizeof tag);
        std::memset(dtag, 0, sizeof dtag);
        writers.assign(1, "EE");
        writer_ids.clear();
        launches.clear();
        reads.clear();
        opaque.clear();
        unknown.clear();
        missing_sets.clear();
        other_threads = statements = no_sets = 0;
        cur = nullptr;
        have_owner = false;
    }
    // whether (writer entry, bit) has a reader whose name starts with reader_prefix
    bool was_read(const std::string& writer, unsigned bit, const std::string& reader_prefix = "") {
        auto it = reads.find({writer, bit});
        if (it == reads.end()) return false;
        for (const auto& [r, n] : it->second)
            if (n && r.rfind(reader_prefix, 0) == 0) return true;
        return false;
    }
};

inline Audit& audit() {
    static Audit* a = new Audit;   // never destroyed: the report runs at exit
    return *a;
}

inline const EntrySets* entry_sets(const std::string& image, unsigned entry) {
    for (const EntrySets& e : kEntrySets)
        if (e.entry == entry && image == e.image) return &e;
    return nullptr;
}

// the launch's register-file bits as values (for "changed")
inline std::uint32_t bit_value(const b3asm::State& s, unsigned b) {
    if (b < 128) return s.vf[b / 4].w[b % 4];
    if (b < kBitAcc) return s.vi[b - kBitVi];
    if (b < kBitQ) return s.acc.w[b - kBitAcc];
    if (b == kBitQ) return s.q;
    if (b == kBitI) return s.i;
    if (b == kBitR) return s.r;
    return 0;   // P / MAC / STATUS / CLIP: not in the State (Vu0Unit's settled core): "changed" unknown
}

// the record of one launch's inputs (B3_VU0_AUDIT_RECORD): the State's VU0 part (the N4 entries read no data memory, no
// MAC / STATUS / CLIP / P from before the launch: vu0_residue_gen.h)
struct Record {
    char image[8];
    std::uint32_t entry;
    std::uint32_t vf[32][4];
    std::uint16_t vi[16];
    std::uint32_t acc[4], i, q, r;
};

inline void Audit::init() {
    if (init_done) return;
    init_done = true;
    std::atexit([] { audit().report(); });
    if (const char* p = std::getenv("B3_VU0_AUDIT_RECORD"); p && *p) {
        rec = std::fopen(p, "ab");
        if (!rec) std::fprintf(stderr, "vu0 audit: cannot open %s\n", p);
        if (const char* e = std::getenv("B3_VU0_AUDIT_RECORD_EVERY"); e && *e) rec_every = std::strtoull(e, nullptr, 10);
        if (const char* e = std::getenv("B3_VU0_AUDIT_RECORD_MAX"); e && *e) rec_max = std::strtoull(e, nullptr, 10);
        std::string list = "004787D0:0,004787D0:5,004787D0:12,004787D0:113,004787D0:114,004787D0:123,004787D0:124,004787D0:170,"
                           "004787D0:179,004787D0:323,004787D0:330";
        if (const char* e = std::getenv("B3_VU0_AUDIT_RECORD_ENTRIES"); e && *e) list = e;
        for (std::size_t a = 0; a < list.size();) {
            std::size_t c = list.find(',', a);
            rec_entries.push_back(list.substr(a, c == std::string::npos ? std::string::npos : c - a));
            a = c == std::string::npos ? list.size() : c + 1;
        }
    }
}

inline void Audit::launch(b3asm::State& st, std::uint32_t entry, const char* file, unsigned line) {
    std::unique_lock<std::mutex> lk(mu);
    init();
    const bool own = mine(true);
    const std::string img = image_name();
    const std::string key = img + ":" + std::to_string(entry & 511u);
    const std::string site = std::string(file) + ":" + std::to_string(line);
    const EntrySets* es = own ? entry_sets(img, entry & 511u) : nullptr;
    if (own) {
        ++launches[key];
        if (!es) { ++no_sets; ++missing_sets[key]; }
        // the entry's reads of the state before the launch
        const std::string reader = "launch " + key + " @" + site;
        if (es) {
            for (unsigned b = 0; b < kBits; ++b)
                if ((es->may_read[b >> 5] >> (b & 31)) & 1u) read_bit(b, reader);
            for (unsigned q = 0; q < 256; ++q)
                if ((es->data_read[q >> 5] >> (q & 31)) & 1u) read_bit(kData + q, reader);
            if (es->data_read_any)
                for (unsigned q = 0; q < 256; ++q) read_bit(kData + q, "launch* " + key + " @" + site);
        } else {
            for (unsigned b = 0; b < kBits; ++b) read_bit(b, reader + " (no sets)");
        }
        // recording
        if (rec) {
            bool sel = false;
            for (const auto& r : rec_entries) if (r == key) sel = true;
            if (sel && (rec_seen[key]++ % rec_every) == 0 && rec_n[key] < rec_max) {
                ++rec_n[key];
                Record r{};
                std::memcpy(r.image, img.c_str(), 8);
                r.entry = entry & 511u;
                for (unsigned k = 0; k < 32; ++k) std::memcpy(r.vf[k], st.vf[k].w, 16);
                std::memcpy(r.vi, st.vi, sizeof r.vi);
                std::memcpy(r.acc, st.acc.w, 16);
                r.i = st.i; r.q = st.q; r.r = st.r;
                std::fwrite(&r, sizeof r, 1, rec);
            }
        }
    }
    // the values before, for "changed"
    std::uint32_t before[kBits];
    static std::uint32_t dbefore[256 * 4];
    if (own) {
        for (unsigned b = 0; b < kBits; ++b) before[b] = bit_value(st, b);
        std::memcpy(dbefore, data_bytes(), sizeof dbefore);
    }
    const Stmt* post = cur;
    std::size_t post_from = cur_next;
    cur = nullptr;
    lk.unlock();   // the launch itself (its hook may run other code: no lock held)
    b3asm::vcallms(st, entry);
    lk.lock();
    if (!own) return;
    const std::uint16_t me = writer_id(key);
    if (es) {
        for (unsigned b = 0; b < kBits; ++b) {
            if (!((es->may_write[b >> 5] >> (b & 31)) & 1u)) continue;
            const bool must = (es->must_write[b >> 5] >> (b & 31)) & 1u;
            const bool changed = b < kBitP && before[b] != bit_value(st, b);
            if (must || changed) { tag[b][0] = me; tag[b][1] = 0; }
            else if (tag[b][0] != me) { tag[b][1] = tag[b][0]; tag[b][0] = me; }
        }
    } else {
        for (unsigned b = 0; b < kBits; ++b) if (b >= kBitP || before[b] != bit_value(st, b)) { tag[b][0] = me; tag[b][1] = 0; }
    }
    const std::uint8_t* d = data_bytes();
    // data memory: the qwords that changed (a store of the value already there keeps the old writer's tag)
    for (unsigned q = 0; q < 256; ++q)
        if (std::memcmp(d + 16 * q, dbefore + 4 * q, 16) != 0) { dtag[q][0] = me; dtag[q][1] = 0; }
    // the rest of the launching statement (cfc2 / sqc2 after the vcallms on the same line)
    if (post) {
        for (std::size_t k = post_from; k < post->insns.size(); ++k)
            if (!post->insns[k].vcallms) apply(post->insns[k], post->where);
    }
}

inline void Audit::report() {
    std::lock_guard<std::mutex> lk(mu);
    finish_cur();
    std::FILE* out = stderr;
    bool close = false;
    if (const char* p = std::getenv("B3_VU0_AUDIT_OUT"); p && *p) {
        if (std::FILE* f = std::fopen(p, "w")) { out = f; close = true; }
    }
    std::fprintf(out, "vu0 audit: %llu asm statements, %llu launches without sets, %llu events from other threads\n",
                 (unsigned long long)statements, (unsigned long long)no_sets, (unsigned long long)other_threads);
    for (const auto& [k, n] : missing_sets) std::fprintf(out, "vu0 audit: no sets for %s (%llu launches)\n", k.c_str(), (unsigned long long)n);
    for (const auto& [key, n] : launches) {
        std::fprintf(out, "== %s: %llu launches\n", key.c_str(), (unsigned long long)n);
        const std::size_t c = key.find(':');
        const EntrySets* es = entry_sets(key.substr(0, c), unsigned(std::strtoul(key.c_str() + c + 1, nullptr, 10)));
        std::string never;
        for (unsigned b = 0; b < kBits; ++b) {
            auto it = reads.find({key, b});
            const bool written = es && ((es->may_write[b >> 5] >> (b & 31)) & 1u);
            if (it == reads.end()) {
                if (written) never += " " + bit_name(b);
                continue;
            }
            std::fprintf(out, "  %-8s read by:", bit_name(b).c_str());
            for (const auto& [r, cnt] : it->second) std::fprintf(out, " [%s] %llu;", r.c_str(), (unsigned long long)cnt);
            std::fprintf(out, "\n");
        }
        for (unsigned q = 0; q < 256; ++q) {
            auto it = reads.find({key, kData + q});
            if (it == reads.end()) continue;
            std::fprintf(out, "  %-8s read by:", bit_name(kData + q).c_str());
            for (const auto& [r, cnt] : it->second) std::fprintf(out, " [%s] %llu;", r.c_str(), (unsigned long long)cnt);
            std::fprintf(out, "\n");
        }
        std::fprintf(out, "  never read:%s\n", never.empty() ? " -" : never.c_str());
    }
    for (const auto& [w, n] : opaque) std::fprintf(out, "vu0 audit: opaque line %s: %llu\n", w.c_str(), (unsigned long long)n);
    for (const auto& [w, n] : unknown) std::fprintf(out, "vu0 audit: unknown instruction %s: %llu\n", w.c_str(), (unsigned long long)n);
    if (const char* e = std::getenv("B3_VU0_AUDIT_EXPECT"); e && *e) {
        bool ok = true;
        std::string list = e;
        for (std::size_t a = 0; a < list.size();) {
            std::size_t c = list.find(',', a);
            const std::string item = list.substr(a, c == std::string::npos ? std::string::npos : c - a);
            a = c == std::string::npos ? list.size() : c + 1;
            const std::size_t p = item.rfind(':');
            const int b = p == std::string::npos ? -1 : bit_from_name(item.substr(p + 1));
            const bool hit = b >= 0 && reads.count({item.substr(0, p), unsigned(b)});
            std::fprintf(out, "vu0 audit: expect %s: %s\n", item.c_str(), hit ? "read (PASS)" : "NOT read (FAIL)");
            ok = ok && hit;
        }
        std::fprintf(out, "vu0 audit: expect %s\n", ok ? "PASS" : "FAIL");
    }
    if (rec) std::fclose(rec), rec = nullptr;
    if (close) std::fclose(out);
}

}  // namespace b3native::vu0audit

#if defined(B3_VU0_AUDIT) && B3_VU0_AUDIT
namespace b3asm {
inline State& audit_state(const char* file, unsigned line) {
    b3native::vu0audit::audit().on_stmt(file, line);
    return state();
}
inline void audit_vcallms(State& s, std::uint32_t entry, const char* file, unsigned line) {
    b3native::vu0audit::audit().launch(s, entry, file, line);
}
}  // namespace b3asm
// the two entry points, in the units this header is force-included into (after eeasm.h's own definitions)
#define state() audit_state(__FILE__, __LINE__)
#define vcallms(s, e) audit_vcallms((s), (e), __FILE__, __LINE__)
#endif

#endif
