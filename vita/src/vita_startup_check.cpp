// PLAY's startup check (vita_startup_check.h). A player's install is the VPK, the system's shader compiler
// (ur0:data/external/libshacccg.suprx) and their own NTSC-U disc's files in ux0:data/burnout3/disc (or straight in
// ux0:data/burnout3); any of them missing would end in a black screen or a silent exit. Each is checked before anything
// starts and a failure is shown with its path and fix: a CPU-drawn framebuffer (one CDRAM memblock, no GXM), the 8x8 font of
// VitaSDK's samples (vita_font8x8.inc), a button press, sceKernelExitProcess.
#include "vita_startup_check.h"

#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/devctl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "b3port/game_program.h"
#include "b3live/boot_screen.h"   // the boot frame's file (B3VITA_SPLASH=2)

namespace b3vita {
namespace {

#include "vita_font8x8.inc"

constexpr const char* kShaderCompiler = "ur0:data/external/libshacccg.suprx";

bool is_file(const std::string& p) {
    SceIoStat st{};
    return sceIoGetstat(p.c_str(), &st) >= 0 && !SCE_S_ISDIR(st.st_mode);
}
std::string read_small(const std::string& p, std::size_t cap) {
    const SceUID fd = sceIoOpen(p.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return {};
    std::string s;
    char buf[1024];
    for (int n; s.size() < cap && (n = sceIoRead(fd, buf, sizeof buf)) > 0;) s.append(buf, std::size_t(n));
    sceIoClose(fd);
    return s.substr(0, cap);
}
std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
// the folder's entries (names only); dirs / files as asked
std::vector<std::string> list_dir(const std::string& dir, bool dirs) {
    std::vector<std::string> out;
    const SceUID d = sceIoDopen(dir.c_str());
    if (d < 0) return out;
    SceIoDirent e{};
    while (sceIoDread(d, &e) > 0 && out.size() < 256) {
        if (e.d_name[0] == '.') continue;
        if (bool(SCE_S_ISDIR(e.d_stat.st_mode)) == dirs) out.push_back(e.d_name);
        std::memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    return out;
}
// FNV-1a 64 of the whole file (as b3host::fnv1a64); false: not read in full
bool fnv_file(const std::string& p, std::uint64_t& h, long long& size) {
    h = 0xcbf29ce484222325ULL;   // the FNV-1a 64 offset basis (14695981039346656037)
    size = 0;
    const SceUID fd = sceIoOpen(p.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    static std::uint8_t buf[64 * 1024];
    for (int n; (n = sceIoRead(fd, buf, sizeof buf)) > 0;) {
        for (int i = 0; i < n; ++i) h = (h ^ buf[i]) * 1099511628211ULL;
        size += n;
    }
    sceIoClose(fd);
    return true;
}

// ---- the error screen ----
constexpr int kW = 960, kH = 544;
constexpr std::uint32_t kBg = 0xFF3A1E10u;      // A8B8G8R8: dark blue
constexpr std::uint32_t kText = 0xFFF0F0F0u;    // near white
constexpr std::uint32_t kTitle = 0xFF30C8FFu;   // orange
constexpr std::uint32_t kDim = 0xFFB0B0B0u;     // grey

struct Line { std::string text; std::uint32_t colour; };

void glyph(std::uint32_t* fb, int x, int y, char c, int scale, std::uint32_t colour) {
    const unsigned char u = static_cast<unsigned char>(c);
    const unsigned char* g = kFont8x8[(u >= 0x20 && u < 0x80 ? u : '?') - 0x20];
    for (int row = 0; row < 8; ++row)
        for (int col = 0; col < 8; ++col)
            if (g[row] & (0x80 >> col))
                for (int sy = 0; sy < scale; ++sy)
                    for (int sx = 0; sx < scale; ++sx) {
                        const int px = x + col * scale + sx, py = y + row * scale + sy;
                        if (px >= 0 && px < kW && py >= 0 && py < kH) fb[py * kW + px] = colour;
                    }
}
// `text` cut into lines of at most `cols` characters at the spaces (a longer word is cut where it must)
std::vector<std::string> wrap(const std::string& text, std::size_t cols) {
    std::vector<std::string> out;
    std::string cur;
    std::size_t a = 0;
    while (a <= text.size()) {
        std::size_t b = text.find(' ', a);
        if (b == std::string::npos) b = text.size();
        std::string word = text.substr(a, b - a);
        while (word.size() > cols) {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
            out.push_back(word.substr(0, cols));
            word = word.substr(cols);
        }
        if (!cur.empty() && cur.size() + 1 + word.size() > cols) { out.push_back(cur); cur.clear(); }
        if (!word.empty()) cur += (cur.empty() ? "" : " ") + word;
        a = b + 1;
    }
    if (!cur.empty() || out.empty()) out.push_back(cur);
    return out;
}

// The message on the screen until a button is pressed (a press after every button was let go: the launch's own press does
// not count). No framebuffer: the press (or 2 minutes) is still waited for, so the log says it all. With B3VITA_SPLASH_EARLY
// the error screen draws into the splash's framebuffer and the splash's dots stop.
SceUID g_splash_block = -1;
std::uint32_t* g_splash_fb = nullptr;

void show_and_wait(const std::vector<Line>& paragraphs) {
    void* base = nullptr;
    SceUID block = -1;
    if (g_splash_fb) {
        base = g_splash_fb;
        block = g_splash_block;
        g_splash_fb = nullptr;
        std::printf("[vita] RELEASE-1 error screen: drawn into the splash's framebuffer (BOOT-EARLY)\n");
    } else {
        block = sceKernelAllocMemBlock("b3_errscreen", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0x200000, nullptr);
        if (block < 0) block = sceKernelAllocMemBlock("b3_errscreen", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 0x200000, nullptr);
        if (block >= 0 && sceKernelGetMemBlockBase(block, &base) < 0) base = nullptr;
    }
    bool shown = false;
    if (base) {
        auto* fb = static_cast<std::uint32_t*>(base);
        // scale 2 (57 columns, 26 lines) when it fits, else scale 1 (114 columns, 49 lines)
        for (int scale = 2; scale >= 1; --scale) {
            const int margin = 24, lh = 9 * scale + 1;
            const std::size_t cols = std::size_t((kW - 2 * margin) / (8 * scale));
            std::vector<Line> lines;
            for (const Line& p : paragraphs) {
                if (p.text.empty()) { lines.push_back({"", p.colour}); continue; }
                for (const std::string& l : wrap(p.text, cols)) lines.push_back({l, p.colour});
            }
            if (scale == 2 && margin * 2 + int(lines.size()) * lh > kH) continue;
            for (int i = 0; i < kW * kH; ++i) fb[i] = kBg;
            int y = margin;
            for (const Line& l : lines) {
                if (y + 8 * scale > kH) break;
                for (std::size_t c = 0; c < l.text.size(); ++c) glyph(fb, margin + int(c) * 8 * scale, y, l.text[c], scale, l.colour);
                y += lh;
            }
            break;
        }
        SceDisplayFrameBuf f{};
        f.size = sizeof f;
        f.base = base;
        f.pitch = kW;
        f.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        f.width = kW;
        f.height = kH;
        const int r = sceDisplaySetFrameBuf(&f, SCE_DISPLAY_SETBUF_NEXTFRAME);
        shown = r >= 0;
        std::printf("[vita] RELEASE-1 error screen: %s (0x%08X)\n", shown ? "shown" : "NOT shown", unsigned(r));
    } else {
        std::printf("[vita] RELEASE-1 error screen: no framebuffer memory (0x%08X)\n", unsigned(block));
    }
    std::fflush(stdout);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    const unsigned kAny = SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE | SCE_CTRL_START | SCE_CTRL_SELECT |
                          SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
    bool released = false;
    for (unsigned frames = 0;; ++frames) {
        SceCtrlData c{};
        const unsigned held = sceCtrlPeekBufferPositive(0, &c, 1) >= 0 ? (c.buttons & kAny) : 0;
        if (!held) released = true;
        else if (released) break;
        if (!shown && frames > 60u * 120u) break;
        sceDisplayWaitVblankStart();
    }
    std::printf("[vita] RELEASE-1 error screen: button pressed, exiting\n");
    std::fflush(stdout);
    std::fflush(stderr);
}

// ---- the boot splash (vita_startup_check.h) ----
constexpr std::uint32_t kSplashBg = 0xFF141414u;     // A8B8G8R8: near black (the game's first frames are dark)
constexpr std::uint32_t kSplashText = 0xFFD8D8D8u;   // light grey
constexpr int kSplashScale = 3;                      // 24 x 24 pixels a character
constexpr char kSplashLine[] = "Burnout 3 - loading...";
constexpr int kSplashDots = 3;                       // the line's last three characters (animated)
int splash_x() { return (kW - int(sizeof kSplashLine - 1) * 8 * kSplashScale) / 2; }
int splash_y() { return (kH - 8 * kSplashScale) / 2; }
int g_splash_mode = 0;   // the mode shown (1 text, 2 the game's frame / black); 0 none

// the boot frame (live.cpp B3VITA_BOOT_FRAME: the game's own LOADING band, kept from an earlier start) read into `fb`
// (960 x 544, pitch 960). The file through a 256 KB heap buffer (not read straight into CDRAM), its header and FNV
// checked; any failure: false, `fb` black again. `why` says what happened.
bool splash_frame(std::uint32_t* fb, std::string& why) {
    namespace bs = b3live::boot_screen;
    const std::string path = std::string("ux0:data/burnout3/cache/") + bs::kFrameFile;
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) {
        why = "no boot frame yet (" + path + "; the first start with B3VITA_SPLASH 2 keeps one)";
        return false;
    }
    std::uint32_t hd[6] = {};
    bool ok = sceIoRead(fd, hd, sizeof hd) == int(sizeof hd) && hd[0] == bs::kFrameMagic && hd[1] == bs::kFrameVersion &&
              hd[2] == std::uint32_t(kW) && hd[3] == std::uint32_t(kH);
    why = ok ? "" : "the boot frame's header is not this build's 960x544 frame";
    std::uint64_t sum = 0xCBF29CE484222325ull;
    if (ok) {
        const std::size_t total = std::size_t(kW) * std::size_t(kH) * 4;
        std::vector<std::uint8_t> buf(256 * 1024);
        auto* dst = reinterpret_cast<std::uint8_t*>(fb);
        std::size_t done = 0;
        while (ok && done < total) {
            const std::size_t want = std::min(buf.size(), total - done);
            std::size_t got = 0;
            for (int n; got < want && (n = sceIoRead(fd, buf.data() + got, SceSize(want - got))) > 0;) got += std::size_t(n);
            if (got != want) {
                ok = false;
                why = "the boot frame is cut short";
                break;
            }
            sum = bs::frame_fnv(buf.data(), want, sum);
            std::memcpy(dst + done, buf.data(), want);
            done += want;
        }
        if (ok && (std::uint32_t(sum) != hd[4] || std::uint32_t(sum >> 32) != hd[5])) {
            ok = false;
            why = "the boot frame's check word differs";
        }
    }
    sceIoClose(fd);
    if (!ok)
        for (int i = 0; i < kW * kH; ++i) fb[i] = 0xFF000000u;
    return ok;
}

}  // namespace

bool splash_show(int mode) {
    if (g_splash_block >= 0) return g_splash_fb != nullptr;
    mode = mode == 2 ? 2 : 1;
    void* base = nullptr;
    g_splash_block = sceKernelAllocMemBlock("b3_splash", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0x200000, nullptr);
    if (g_splash_block < 0) {
        std::printf("[vita] BOOT-SPLASH: no CDRAM block (0x%08X): no splash\n", unsigned(g_splash_block));
        g_splash_block = -1;
        return false;
    }
    if (sceKernelGetMemBlockBase(g_splash_block, &base) < 0 || !base) {
        sceKernelFreeMemBlock(g_splash_block);
        g_splash_block = -1;
        std::printf("[vita] BOOT-SPLASH: the block has no base: no splash\n");
        return false;
    }
    auto* fb = static_cast<std::uint32_t*>(base);
    std::string frame_why;
    bool framed = false;
    if (mode == 2) {   // the game's own LOADING band (kept from an earlier start), else plain black (the band's own clear)
        const std::uint64_t t0 = std::uint64_t(sceKernelGetProcessTimeWide());
        for (int i = 0; i < kW * kH; ++i) fb[i] = 0xFF000000u;
        framed = splash_frame(fb, frame_why);
        if (framed) frame_why = "read";
        char ms[48];
        std::snprintf(ms, sizeof ms, " (%.0f ms)", double(std::uint64_t(sceKernelGetProcessTimeWide()) - t0) / 1000.0);
        frame_why += ms;
    } else {
        for (int i = 0; i < kW * kH; ++i) fb[i] = kSplashBg;
        const int x = splash_x(), y = splash_y();
        for (std::size_t c = 0; c + 1 < sizeof kSplashLine; ++c) glyph(fb, x + int(c) * 8 * kSplashScale, y, kSplashLine[c], kSplashScale, kSplashText);
    }
    SceDisplayFrameBuf f{};
    f.size = sizeof f;
    f.base = base;
    f.pitch = kW;
    f.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    f.width = kW;
    f.height = kH;
    const int r = sceDisplaySetFrameBuf(&f, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (r < 0) {   // never on the screen: nothing scans it, freed at once
        sceKernelFreeMemBlock(g_splash_block);
        g_splash_block = -1;
        std::printf("[vita] BOOT-SPLASH: the display refused the splash (0x%08X)\n", unsigned(r));
        return false;
    }
    g_splash_fb = fb;
    g_splash_mode = mode;
    if (mode == 2)
        std::printf("[vita] BOOT-SPLASH (B3VITA_SPLASH 2): %s on the screen (2 MB CDRAM until GXM's first flip; %s)\n",
                    framed ? "the game's LOADING band (the boot frame kept from an earlier start)" : "black", frame_why.c_str());
    else
        std::printf("[vita] BOOT-SPLASH (B3VITA_SPLASH 1): \"%s\" on the screen (2 MB CDRAM until GXM's first flip)\n", kSplashLine);
    return true;
}

void splash_dots(int n) {
    if (!g_splash_fb || g_splash_mode != 1) return;   // (mode 2's frame / black has no dots)
    n = std::clamp(n, 0, kSplashDots);
    const int cw = 8 * kSplashScale, n0 = int(sizeof kSplashLine - 1) - kSplashDots;
    const int x0 = splash_x() + n0 * cw, y0 = splash_y();
    for (int y = y0; y < y0 + cw && y < kH; ++y)
        for (int x = x0; x < x0 + kSplashDots * cw && x < kW; ++x) g_splash_fb[y * kW + x] = kSplashBg;
    for (int i = 0; i < n; ++i) glyph(g_splash_fb, x0 + i * cw, y0, '.', kSplashScale, kSplashText);
}

void splash_release() {
    if (g_splash_block < 0) return;
    g_splash_fb = nullptr;
    const int r = sceKernelFreeMemBlock(g_splash_block);
    g_splash_block = -1;
    std::printf("[vita] BOOT-SPLASH: the splash's block freed (0x%08X)\n", unsigned(r));
}

std::string find_disc_dir(const std::string& root) {
    const std::string cands[] = {root + "/disc", root};
    for (const std::string& d : cands)   // a folder with both files first
        if (is_file(d + "/SYSTEM.CNF") && is_file(d + "/SLUS_210.50")) return d;
    for (const std::string& d : cands)   // then one with SYSTEM.CNF (the check below names what is missing)
        if (is_file(d + "/SYSTEM.CNF")) return d;
    return {};
}

bool set_game_arg(std::vector<std::string>& args, const std::string& dir) {
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i] == "--game") {
            if (i + 1 < args.size()) {
                if (args[i + 1] == dir) return false;
                args[i + 1] = dir;
            } else {
                args.push_back(dir);
            }
            return true;
        }
    args.push_back("--game");
    args.push_back(dir);
    return true;
}

std::string play_startup_check(const std::string& root) {
    std::vector<Line> msg;   // the problems, each a title line, its detail and its fix
    auto problem = [&msg](const std::string& title, const std::vector<std::string>& detail) {
        msg.push_back({"", kText});
        msg.push_back({title, kTitle});
        for (const std::string& d : detail) msg.push_back({d, kText});
    };
    std::printf("[vita] RELEASE-1 startup check (PLAY): data folder %s\n", root.c_str());

    // 1. the shader compiler
    const bool shacc = is_file(kShaderCompiler);
    std::printf("[vita] RELEASE-1 shader compiler %s: %s\n", kShaderCompiler, shacc ? "present" : "MISSING");
    if (!shacc)
        problem("Shader compiler missing",
                {std::string("Not found: ") + kShaderCompiler,
                 "Fix: install ShaRKF00D (from VitaDB), run it once so it extracts libshacccg.suprx, then start Burnout 3 again."});

    // 2. the disc's files
    const std::string disc = find_disc_dir(root);
    std::printf("[vita] RELEASE-1 disc folder: %s\n",
                disc.empty() ? "NONE (no SYSTEM.CNF in <root>/disc or <root>)" : disc.c_str());
    const std::string copy_fix = "Fix: open your Burnout 3 ISO (USA, NTSC-U, SLUS-21050) on a PC with 7-Zip or similar and copy ALL of its "
                                 "files and folders (SYSTEM.CNF, SLUS_210.50, DATA, TRACKS, SOUND, ...) to " + root + "/disc/";
    if (disc.empty()) {
        std::vector<std::string> d = {"No SYSTEM.CNF in " + root + "/disc/ or in " + root + "/.", copy_fix};
        // hints: the files one folder too deep, or the image itself copied
        for (const std::string& base : {root + "/disc", root})
            for (const std::string& sub : list_dir(base, true))
                if (is_file(base + "/" + sub + "/SYSTEM.CNF")) {
                    d.push_back("Found SYSTEM.CNF in " + base + "/" + sub + "/ : move everything in that folder up into " + root + "/disc/");
                    std::printf("[vita] RELEASE-1 hint: SYSTEM.CNF one folder too deep: %s/%s\n", base.c_str(), sub.c_str());
                }
        for (const std::string& base : {root + "/disc", root})
            for (const std::string& f : list_dir(base, false)) {
                const std::string u = upper(f);
                if (u.size() > 4 && (u.compare(u.size() - 4, 4, ".ISO") == 0 || u.compare(u.size() - 4, 4, ".BIN") == 0 ||
                                     u.compare(u.size() - 4, 4, ".CHD") == 0)) {
                    d.push_back("Found the disc image " + base + "/" + f + " : the Vita needs its contents, not the image. Extract it on a PC "
                                "and copy the files.");
                    std::printf("[vita] RELEASE-1 hint: a disc image instead of its files: %s/%s\n", base.c_str(), f.c_str());
                }
            }
        problem("Game files not found", d);
    } else {
        // 3. the region: SYSTEM.CNF's boot line names the program
        const std::string cnf = read_small(disc + "/SYSTEM.CNF", 4096);
        std::string boot;
        {
            const std::size_t at = upper(cnf).find("BOOT2");
            if (at != std::string::npos) {
                const std::size_t e = cnf.find_first_of("\r\n", at);
                boot = cnf.substr(at, e == std::string::npos ? std::string::npos : e - at);
            }
        }
        const bool ntsc_u = upper(cnf).find("SLUS_210.50") != std::string::npos;
        std::printf("[vita] RELEASE-1 SYSTEM.CNF (%zu bytes): %s -> %s\n", cnf.size(), boot.empty() ? "(no BOOT2 line)" : boot.c_str(),
                    ntsc_u ? "SLUS_210.50 (NTSC-U)" : "NOT SLUS_210.50");
        if (!ntsc_u) {
            problem("Wrong disc (region)",
                    {disc + "/SYSTEM.CNF says: " + (boot.empty() ? std::string("(no BOOT2 line)") : boot),
                     "Only the USA disc of Burnout 3: Takedown (NTSC-U, SLUS-21050, program SLUS_210.50) is supported. PAL and "
                     "Japanese discs do not work.",
                     "Fix: copy the files of an NTSC-U disc to " + root + "/disc/ instead."});
        } else {
            // 4. the program: present and the retail one
            const std::string elf = disc + "/SLUS_210.50";
            if (!is_file(elf)) {
                std::printf("[vita] RELEASE-1 program %s: MISSING\n", elf.c_str());
                problem("Game files incomplete", {"Not found: " + elf, copy_fix});
            } else {
                std::uint64_t h = 0;
                long long n = 0;
                const bool read = fnv_file(elf, h, n);
                const b3port::KnownProgram* known = read ? b3port::known_program(std::uint64_t(n), h) : nullptr;
                std::printf("[vita] RELEASE-1 program %s: %lld bytes, FNV-1a 64 %016llx: %s\n", elf.c_str(), n,
                            static_cast<unsigned long long>(h), known ? known->name : "NOT a known program");
                if (!known)
                    problem("Game program not recognised",
                            {elf + " is " + std::to_string(n) + " bytes (the retail one: " + std::to_string(b3port::kRetailProgramSize) +
                                 " bytes) and is not the retail NTSC-U program.",
                             "The copy may be damaged, cut short or patched. Fix: copy SLUS_210.50 from your NTSC-U ISO again."});
                // the folders every race reads (the tracks, the vehicles); a copy that stopped before them failed
                // only at the first race's load (a black race) before
                for (const char* sub : {"TRACKS", "PVEH"}) {
                    const SceUID d = sceIoDopen((disc + "/" + sub).c_str());
                    if (d >= 0) {
                        sceIoDclose(d);
                        continue;
                    }
                    std::printf("[vita] RELEASE-1 folder %s/%s: MISSING\n", disc.c_str(), sub);
                    problem("Game files incomplete", {std::string("Not found: ") + disc + "/" + sub + "/", copy_fix});
                }
            }
        }
    }

    if (msg.empty()) {
        std::printf("[vita] RELEASE-1 startup check: OK (disc %s)\n", disc.c_str());
        std::fflush(stdout);
        return disc;
    }
    std::printf("[vita] RELEASE-1 startup check: FAILED; the error screen:\n");
    for (const Line& l : msg)
        if (!l.text.empty()) std::printf("[vita] RELEASE-1   %s\n", l.text.c_str());
    std::fflush(stdout);
    std::vector<Line> screen = {{"Burnout 3 cannot start", kTitle}};
    screen.insert(screen.end(), msg.begin(), msg.end());
    screen.push_back({"", kText});
    screen.push_back({"Log: " + root + "/logs/run_play.log", kDim});
    screen.push_back({"Press any button to exit.", kDim});
    show_and_wait(screen);
    sceKernelExitProcess(0);
    return {};
}

bool draw_shader_wait(int done, int total) {
    SceDisplayFrameBuf f{};
    f.size = sizeof f;
    if (sceDisplayGetFrameBuf(&f, SCE_DISPLAY_SETBUF_IMMEDIATE) < 0 || !f.base || f.width != unsigned(kW) ||
        f.height != unsigned(kH) || f.pitch != unsigned(kW) || f.pixelformat != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8)
        return false;
    std::uint32_t* fb = static_cast<std::uint32_t*>(f.base);
    const auto line = [&](const char* t, int y, int scale, std::uint32_t colour) {
        int x = (kW - int(std::strlen(t)) * 8 * scale) / 2;
        for (; *t; ++t, x += 8 * scale) glyph(fb, x, y, *t, scale, colour);
    };
    const auto box = [&](int x0, int y0, int x1, int y1, std::uint32_t colour) {
        for (int y = y0; y < y1; ++y) std::fill(fb + y * kW + x0, fb + y * kW + x1, colour);
    };
    static const void* drawn = nullptr;   // the buffer that has the whole screen (the count and the bar alone after it)
    if (drawn != f.base || done == 0) {
        box(0, 0, kW, kH, 0xFF000000u);
        line("BUILDING CACHE", 170, 4, kTitle);
        line("Preparing the graphics. This can take a few minutes.", 330, 2, kText);
        line("This is only needed once. Please keep the game open.", 360, 2, kText);
        drawn = f.base;
    }
    char n[32];
    std::snprintf(n, sizeof n, "%d%%", total > 0 ? 100 * std::clamp(done, 0, total) / total : 0);
    box(330, 225, 630, 249, 0xFF000000u);
    line(n, 225, 3, kText);
    const int w = total > 0 ? 600 * std::clamp(done, 0, total) / total : 0;
    box(180, 270, 780, 290, 0xFF404040u);
    box(180, 270, 180 + w, 290, kTitle);
    return true;
}

std::string free_space_notice(const std::string& root, int warn_mb) {
    SceIoDevInfo info{};
    const int r = sceIoDevctl("ux0:", 0x3001, nullptr, 0, &info, sizeof info);   // as routecache.h free_bytes
    if (r < 0) {
        std::printf("[vita] REL-POLISH free space: ux0: not known (sceIoDevctl 0x%08X); no check\n", unsigned(r));
        std::fflush(stdout);
        return {};
    }
    const long long free_mb = (long long)info.free_size >> 20;
    const bool low = warn_mb > 0 && free_mb < warn_mb;
    std::printf("[vita] REL-POLISH free space: ux0: %lld MB free of %lld MB (warning below %d MB%s): %s\n", free_mb,
                (long long)info.max_size >> 20, warn_mb, warn_mb > 0 ? "" : ": off", low ? "LOW" : "OK");
    std::fflush(stdout);
    if (!low) return {};
    std::printf("[vita] REL-POLISH free space: LOW: the track caches (15-27 MB each, in %s/cache) are not made below about "
                "256 MB free, so each first race on a track loads slowly; saves need room too. Free space on ux0: and start again.\n",
                root.c_str());
    std::fflush(stdout);
    return "LOW STORAGE - " + std::to_string(free_mb) + " MB FREE ON UX0 - TRACK CACHES NEED " + std::to_string(warn_mb) + " MB";
}

}  // namespace b3vita
