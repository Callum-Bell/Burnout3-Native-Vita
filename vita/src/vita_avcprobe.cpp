// B3VITA_AVC_PROBE (default 0; vita_main.cpp): the Vita H.264 hardware decoder (SceVideodec / sceAvcdec) asked what it takes:
//   1 the AVCDEC system module (IsLoaded / LoadModule rc; AVPLAYER loaded and InitLibrary retried only if the first
//     InitLibrary fails after a failed load: LoadModule can fail with a working library);
//   2 sceVideodecInitLibrary / TermLibrary at 640x352, 960x544, 1280x720, 1920x1088 (refs 2, one stream): rc, ms, the free
//     memory the library holds; numOfStreams 2;
//   3 the library at 960x544 refs 4 (refs 2 if refused); sceAvcdecQueryDecoderMemSize at 640x352 refs 1..4 and 960x544 refs 2;
//   4 sceAvcdecCreateDecoder (640x352 refs 2) with frameBuf in USER_MAIN_PHYCONT_NC_RW, a second decoder beside it, frameBuf
//     in USER_RW, USER_CDRAM_RW and USER_MAIN_PHYCONT_RW: rc, Create / Delete ms;
//   5 one sceAvcdecDecode of an access unit holding only an access unit delimiter (00 00 00 01 09 F0; no picture, no game
//     data): rc, numOfOutput, ms; then Delete, and Create + Delete again on the same block (the recreate cost);
//   6 teardown: everything freed, modules this probe loaded unloaded; free memory against the start ("memory back: yes").
// Each step's line is flushed before the step; every allocation first checks the pool keeps the block + 8 MB free. Nothing
// is drawn, no file is touched, no guest state. Built only with -DB3VITA_AVC_PROBE_BUILD=ON (links SceVideodec_stub);
// otherwise this unit returns "not built".
#include "vita_avcprobe.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

#if defined(B3VITA_AVC_PROBE_BUILD) && B3VITA_AVC_PROBE_BUILD
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>
#endif

namespace b3vita {

#if !(defined(B3VITA_AVC_PROBE_BUILD) && B3VITA_AVC_PROBE_BUILD)

std::string avc_probe(const char* volatile* step) {
    if (step) *step = "not built";
    return "[vita] avcprobe summary: not built (B3VITA_AVC_PROBE_BUILD OFF: this eboot has no SceVideodec import)";
}

#else

namespace {

const char* volatile* g_step = nullptr;

void at(const char* s) {
    if (g_step) *g_step = s;
    std::printf("[vita] avcprobe step %s\n", s);
    std::fflush(stdout);
}

void line(const char* fmt, ...) {
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    std::printf("[vita] avcprobe %s\n", text);
    std::fflush(stdout);
}

struct Summary {
    std::string s;
    void add(const char* fmt, ...) {
        char text[256];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(text, sizeof text, fmt, ap);
        va_end(ap);
        if (!s.empty()) s += "; ";
        s += text;
    }
};

struct Mem {
    int user = -1, cdram = -1, phycont = -1;
    bool ok = false;
};
Mem mem() {
    SceKernelFreeMemorySizeInfo fm{};
    fm.size = sizeof fm;
    Mem m;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) {
        m.user = fm.size_user;
        m.cdram = fm.size_cdram;
        m.phycont = fm.size_phycont;
        m.ok = true;
    }
    return m;
}

double ms_since(std::uint64_t t0) { return double(sceKernelGetProcessTimeWide() - t0) / 1000.0; }
unsigned hx(int rc) { return unsigned(rc); }

constexpr int kMargin = 8 << 20;   // every allocation leaves this much of its pool free (the memory-margin hangs)
constexpr int kBlocks = 8;

struct Block {
    SceUID uid = -1;
    void* base = nullptr;
    unsigned size = 0;
};
Block g_blocks[kBlocks];

// a block of `type` (rounded up to `align`), or uid < 0: refused (rc logged) or skipped (its pool below size + kMargin)
Block alloc(const char* name, int type, unsigned size, unsigned align) {
    Block b;
    size = (size + align - 1) & ~(align - 1);
    const Mem m = mem();
    const bool phy = type == int(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW) || type == int(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW);
    const bool cd = type == int(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW);
    const int avail = !m.ok ? -1 : phy ? m.phycont : cd ? m.cdram : m.user;
    if (avail < 0 || (long long)avail < (long long)size + kMargin) {
        line("alloc %s %u KB: skipped (memory: %d KB free in its pool, needs %u KB + 8 MB)", name, size >> 10, avail < 0 ? -1 : avail >> 10,
             size >> 10);
        b.uid = -2;
        return b;
    }
    b.uid = sceKernelAllocMemBlock(name, SceKernelMemBlockType(type), size, nullptr);
    if (b.uid < 0) {
        line("alloc %s %u KB: refused %08X", name, size >> 10, hx(b.uid));
        return b;
    }
    if (sceKernelGetMemBlockBase(b.uid, &b.base) < 0 || !b.base) {
        sceKernelFreeMemBlock(b.uid);
        line("alloc %s %u KB: no base", name, size >> 10);
        b.uid = -3;
        return b;
    }
    b.size = size;
    for (Block& s : g_blocks)
        if (s.uid < 0) {
            s = b;
            break;
        }
    return b;
}

void release(Block& b) {
    const SceUID uid = b.uid;   // (b may be one of g_blocks itself)
    if (uid < 0) return;
    for (Block& s : g_blocks)
        if (s.uid == uid) s = Block{};
    sceKernelFreeMemBlock(uid);
    b = Block{};
}

constexpr SceVideodecType kAvc = SCE_VIDEODEC_TYPE_HW_AVCDEC;

int init_lib(unsigned w, unsigned h, unsigned refs, unsigned streams) {
    SceVideodecQueryInitInfoHwAvcdec ii{};
    ii.size = sizeof ii;
    ii.horizontal = w;
    ii.vertical = h;
    ii.numOfRefFrames = refs;
    ii.numOfStreams = streams;
    return sceVideodecInitLibrary(kAvc, &ii);
}

// Create with frameBuf in a block of `type`; on success the decoder is left alive in `c` (the caller deletes it)
int create_in(const char* name, int type, unsigned align, unsigned frame_mem, const SceAvcdecQueryDecoderInfo& q, Block& b,
              SceAvcdecCtrl& c, double& create_ms) {
    b = alloc(name, type, frame_mem, align);
    if (b.uid < 0) return b.uid == -2 ? 1 : b.uid;   // 1: skipped (memory)
    c = SceAvcdecCtrl{};
    c.frameBuf.pBuf = b.base;
    c.frameBuf.size = frame_mem;
    const std::uint64_t t0 = sceKernelGetProcessTimeWide();
    const int rc = sceAvcdecCreateDecoder(kAvc, &c, &q);
    create_ms = ms_since(t0);
    return rc;
}

}  // namespace

std::string avc_probe(const char* volatile* step) {
    g_step = step;
    Summary sum;
    const Mem m0 = mem();
    line("start: free user %d KB, CDRAM %d KB, phycont %d KB", m0.user >> 10, m0.cdram >> 10, m0.phycont >> 10);

    // ---- 1: the module ----
    at("1 module");
    const int was_avc = sceSysmoduleIsLoaded(SCE_SYSMODULE_AVCDEC);   // 0: loaded (SCE_SYSMODULE_LOADED)
    const int load_avc = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    const bool unload_avc = was_avc != 0 && load_avc >= 0;
    bool unload_avp = false;
    line("1 module: AVCDEC was loaded %s (%08X), LoadModule %08X", was_avc == 0 ? "yes" : "no", hx(was_avc), hx(load_avc));
    sum.add("module was %d load %08X", was_avc == 0 ? 1 : 0, hx(load_avc));

    // ---- 2: the library by size ----
    struct Sz {
        unsigned w, h;
    };
    static const Sz kSizes[] = {{640, 352}, {960, 544}, {1280, 720}, {1920, 1088}};
    bool lib_ok = false;
    for (const Sz& s : kSizes) {
        at("2 init size");
        const Mem a = mem();
        std::uint64_t t0 = sceKernelGetProcessTimeWide();
        int rc = init_lib(s.w, s.h, 2, 1);
        double init_ms = ms_since(t0);
        if (rc < 0 && !lib_ok && load_avc < 0 && !unload_avp && &s == &kSizes[0]) {   // SHO's fallback: AVPLAYER, then again
            const int was_avp = sceSysmoduleIsLoaded(SCE_SYSMODULE_AVPLAYER);
            const int load_avp = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
            unload_avp = was_avp != 0 && load_avp >= 0;
            line("2 init %ux%u: %08X; AVPLAYER was loaded %s, LoadModule %08X; InitLibrary again", s.w, s.h, hx(rc), was_avp == 0 ? "yes" : "no",
                 hx(load_avp));
            sum.add("avplayer load %08X", hx(load_avp));
            t0 = sceKernelGetProcessTimeWide();
            rc = init_lib(s.w, s.h, 2, 1);
            init_ms = ms_since(t0);
        }
        const Mem b = mem();
        int trc = 0;
        double term_ms = 0;
        if (rc >= 0) {
            lib_ok = true;
            t0 = sceKernelGetProcessTimeWide();
            trc = sceVideodecTermLibrary(kAvc);
            term_ms = ms_since(t0);
        }
        line("2 init %ux%u refs 2: %08X (%.2f ms), held user %d KB / CDRAM %d KB / phycont %d KB; term %08X (%.2f ms)", s.w, s.h, hx(rc), init_ms,
             (a.user - b.user) >> 10, (a.cdram - b.cdram) >> 10, (a.phycont - b.phycont) >> 10, hx(trc), term_ms);
        sum.add("init %ux%u %08X %.1fms phy %dK", s.w, s.h, hx(rc), init_ms, (a.phycont - b.phycont) >> 10);
    }
    {
        at("2 init streams 2");
        const int rc = init_lib(640, 352, 2, 2);
        const int trc = rc >= 0 ? sceVideodecTermLibrary(kAvc) : 0;
        line("2 init 640x352 streams 2: %08X (SHO: 80620802 refused); term %08X", hx(rc), hx(trc));
        sum.add("streams2 %08X", hx(rc));
    }

    // ---- 3: the library for the decoders; frame memory by size / refs ----
    at("3 init 960x544");
    unsigned lib_refs = 4;
    int lib = init_lib(960, 544, 4, 1);
    if (lib < 0) {
        line("3 init 960x544 refs 4: %08X; refs 2", hx(lib));
        lib_refs = 2;
        lib = init_lib(960, 544, 2, 1);
    }
    line("3 init 960x544 refs %u: %08X", lib_refs, hx(lib));
    sum.add("lib 960x544 refs %u %08X", lib_refs, hx(lib));
    unsigned frame_mem = 0;   // 640x352 refs 2
    if (lib >= 0) {
        struct Qy {
            unsigned w, h, refs;
        };
        static const Qy kQ[] = {{640, 352, 1}, {640, 352, 2}, {640, 352, 3}, {640, 352, 4}, {960, 544, 2}};
        for (const Qy& q : kQ) {
            at("3 query");
            SceAvcdecQueryDecoderInfo qi{};
            qi.horizontal = q.w;
            qi.vertical = q.h;
            qi.numOfRefFrames = q.refs;
            SceAvcdecDecoderInfo di{};
            const int rc = sceAvcdecQueryDecoderMemSize(kAvc, &qi, &di);
            line("3 query %ux%u refs %u: %08X, frameMemSize %u KB", q.w, q.h, q.refs, hx(rc), unsigned(di.frameMemSize >> 10));
            sum.add("mem %ux%u r%u %uK", q.w, q.h, q.refs, rc >= 0 ? unsigned(di.frameMemSize >> 10) : 0u);
            if (rc >= 0 && q.w == 640 && q.refs == 2) frame_mem = di.frameMemSize;
        }
    }

    // ---- 4: Create by memory type ----
    SceAvcdecQueryDecoderInfo q{};
    q.horizontal = 640;
    q.vertical = 352;
    q.numOfRefFrames = 2;
    SceAvcdecCtrl dec{};
    Block dec_block;
    bool dec_live = false;
    if (lib >= 0 && frame_mem > 0) {
        double cms = 0;
        at("4 create phycont nc");
        int rc = create_in("B3NAvcProbeNC", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1u << 20, frame_mem, q, dec_block, dec, cms);
        dec_live = rc == 0 && dec_block.uid >= 0;
        line("4 create 640x352 refs 2, frameBuf phycont NC (%u KB): %08X (%.2f ms)", frame_mem >> 10, hx(rc), cms);
        sum.add("create nc %08X %.1fms", hx(rc), cms);
        if (!dec_live) release(dec_block);

        struct Ty {
            const char* step;
            const char* what;
            const char* name;
            int type;
            unsigned align;
        };
        static const Ty kTy[] = {
            {"4 create second", "a second decoder beside the first, phycont NC", "B3NAvcProbeNC2", int(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW), 1u << 20},
            {"4 create user rw", "frameBuf USER_RW (expected 80620007)", "B3NAvcProbeU", int(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW), 4096u},
            {"4 create cdram", "frameBuf USER_CDRAM_RW", "B3NAvcProbeCD", int(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW), 256u << 10},
            {"4 create phycont cached", "frameBuf USER_MAIN_PHYCONT_RW (cached)", "B3NAvcProbeP", int(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW), 1u << 20},
        };
        for (const Ty& t : kTy) {
            if (t.type != int(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW) && dec_live) {
                // one decoder at a time from here (a second one's refusal would hide the memory type's answer)
                at("4 delete first");
                const std::uint64_t t0 = sceKernelGetProcessTimeWide();
                const int drc = sceAvcdecDeleteDecoder(&dec);
                line("4 delete the first (for the memory types): %08X (%.2f ms)", hx(drc), ms_since(t0));
                dec_live = false;
                // the block stays for step 5's Create again
            }
            at(t.step);
            Block b;
            SceAvcdecCtrl c{};
            rc = create_in(t.name, t.type, t.align, frame_mem, q, b, c, cms);
            double dms = 0;
            int drc = 0;
            if (rc == 0 && b.uid >= 0) {
                const std::uint64_t t0 = sceKernelGetProcessTimeWide();
                drc = sceAvcdecDeleteDecoder(&c);
                dms = ms_since(t0);
            }
            release(b);
            line("4 create %s: %08X (%.2f ms); delete %08X (%.2f ms)", t.what, hx(rc), cms, hx(drc), dms);
            sum.add("create %s %08X", t.name + 11, hx(rc));   // NC2 / U / CD / P
        }
    } else {
        line("4 create: skipped (library %08X, frameMemSize %u)", hx(lib), frame_mem);
        sum.add("create skipped");
    }

    // ---- 5: one AU of a delimiter only; Delete; Create + Delete again ----
    if (dec_block.uid >= 0) {
        at("5 create again");
        std::uint64_t t0 = sceKernelGetProcessTimeWide();
        dec = SceAvcdecCtrl{};
        dec.frameBuf.pBuf = dec_block.base;
        dec.frameBuf.size = frame_mem;
        int rc = sceAvcdecCreateDecoder(kAvc, &dec, &q);
        const double cms = ms_since(t0);
        dec_live = rc == 0;
        line("5 create on the first block: %08X (%.2f ms)", hx(rc), cms);
        Block io = dec_live ? alloc("B3NAvcProbeIO", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1u << 20, 1u << 20) : Block{};
        if (dec_live && io.uid >= 0) {
            at("5 decode delimiter");
            unsigned char* p = static_cast<unsigned char*>(io.base);
            static const unsigned char kAud[6] = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};   // access unit delimiter, primary_pic_type 7
            for (unsigned i = 0; i < sizeof kAud; ++i) p[i] = kAud[i];
            constexpr unsigned kPic = 64u << 10;   // the output after the AU (640 x 352 x 1.5 = 330 KB fits the 1 MB block)
            SceAvcdecPicture pic{};
            pic.size = sizeof pic;
            pic.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER;
            pic.frame.framePitch = 640;
            pic.frame.frameWidth = 640;
            pic.frame.frameHeight = 352;
            pic.frame.pPicture[0] = p + kPic;
            pic.frame.pPicture[1] = p + kPic + 640 * 352;
            SceAvcdecPicture* list[1] = {&pic};
            SceAvcdecArrayPicture ap{};
            ap.numOfOutput = 0;
            ap.numOfElm = 1;
            ap.pPicture = list;
            SceAvcdecAu au{};
            au.pts.upper = au.pts.lower = 0xFFFFFFFFu;
            au.dts.upper = au.dts.lower = 0xFFFFFFFFu;
            au.es.pBuf = p;
            au.es.size = sizeof kAud;
            t0 = sceKernelGetProcessTimeWide();
            rc = sceAvcdecDecode(&dec, &au, &ap);
            const double dms = ms_since(t0);
            line("5 decode of a delimiter-only AU (6 bytes): %08X, numOfOutput %u (%.2f ms)", hx(rc), unsigned(ap.numOfOutput), dms);
            sum.add("aud decode %08X out %u %.2fms", hx(rc), unsigned(ap.numOfOutput), dms);
        }
        release(io);
        if (dec_live) {
            at("5 delete");
            t0 = sceKernelGetProcessTimeWide();
            const int drc = sceAvcdecDeleteDecoder(&dec);
            const double dms = ms_since(t0);
            dec_live = false;
            at("5 recreate");
            t0 = sceKernelGetProcessTimeWide();
            dec = SceAvcdecCtrl{};
            dec.frameBuf.pBuf = dec_block.base;
            dec.frameBuf.size = frame_mem;
            const int crc = sceAvcdecCreateDecoder(kAvc, &dec, &q);
            int drc2 = 0;
            if (crc == 0) drc2 = sceAvcdecDeleteDecoder(&dec);
            const double rms = ms_since(t0);
            line("5 delete %08X (%.2f ms); create + delete again %08X / %08X (%.2f ms: the movie-loop recreate)", hx(drc), dms, hx(crc), hx(drc2), rms);
            sum.add("delete %.1fms recreate %.1fms", dms, rms);
        }
    }

    // ---- 6: teardown ----
    at("6 teardown");
    if (dec_live) sceAvcdecDeleteDecoder(&dec);
    release(dec_block);
    for (Block& b : g_blocks) release(b);
    const int trc = lib >= 0 ? sceVideodecTermLibrary(kAvc) : 0;
    const int uavc = unload_avc ? sceSysmoduleUnloadModule(SCE_SYSMODULE_AVCDEC) : 0;
    const int uavp = unload_avp ? sceSysmoduleUnloadModule(SCE_SYSMODULE_AVPLAYER) : 0;
    const Mem m1 = mem();
    const bool back = m0.ok && m1.ok && m0.user == m1.user && m0.cdram == m1.cdram && m0.phycont == m1.phycont;
    line("6 teardown: term %08X, unload AVCDEC %08X%s, AVPLAYER %08X%s; free user %d KB, CDRAM %d KB, phycont %d KB (start %d / %d / %d): memory back %s",
         hx(trc), hx(uavc), unload_avc ? "" : " (not loaded here)", hx(uavp), unload_avp ? "" : " (not loaded here)", m1.user >> 10, m1.cdram >> 10,
         m1.phycont >> 10, m0.user >> 10, m0.cdram >> 10, m0.phycont >> 10, back ? "yes" : "NO");
    sum.add("memory back %s (user %+d K, cdram %+d K, phy %+d K)", back ? "yes" : "NO", (m1.user - m0.user) / 1024, (m1.cdram - m0.cdram) / 1024,
            (m1.phycont - m0.phycont) / 1024);
    at("done");
    g_step = nullptr;
    return "[vita] avcprobe summary: " + sum.s;
}

#endif

}  // namespace b3vita
