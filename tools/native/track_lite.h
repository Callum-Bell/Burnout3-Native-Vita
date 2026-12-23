// track_lite.h -- vita2: B3NATIVE_TRACK_LITE=26AF50[,26B1C0]: the track renderer's per-mesh packet append
// CB3TrackRenderer::RenderMesh (func_0026AF50) and its scratchpad cache's CB3TrackRendererSPRCache::Flush
//   - the frustum test (fl != 1): box rows vf1 = e+0x30, vf6 = +0x20, vf7 = +0x00, vf8 = +0x10
//   - self+0x9B = 1: EndMaterial's test (ReallySetMaterial + Flush: guest calls, _rwDMAOpenVIFPkt, the cursor). Kept.
//   - self+0x98 = fl: the next RenderMesh's c = n | (fl & ~old) (whether its 2-quad header goes in). Kept.
//   - the mesh cache (_gpMeshCache 0x4E2A10 -> scratchpad 0x70002C00): +0x0 = 0 and the write pointer +0x4 (base
//     0x70002D50, set by func_0026AE30) advanced by the exact quad count 2 + max(n, 0) + (c > 0 ? 2 : 0) + 1. Kept: Flush
// Flush(this): n = (+0x4 - +0x8) / 16; _rwDMAOpenVIFPkt(0, n) (a guest call through dispatch, its cost charged as the
// original's); farFogPlane (0x4E27C0) += n quads; +0x4 = +0x8. Dropped: the n-quad copy into the packet buffer.
//     turns +0x4 - +0x8 into _rwDMAOpenVIFPkt(0, n) and the cursor advance (half-buffer swaps, virtual time).
//   - the return value (both RenderBeforeVehicles sites ignore it). Kept (free).
//   - the quads in [old +0x4, new +0x4)
// 0x8FFF80-0x8FFFD0 (one 5-quad RenderMesh packet each, RAM dumps at VBlanks 20820 / 22230: everything else outside the
// mask equal), outside the mask the RenderInstances skip needed (packet_skip.h). So the hashes that compare runs with
// and without this hook ignore 800000-840000,8D0000-900000,900000-940000,9D0000-A00000 (vita/src/vita_plan.cpp).
//   1 (default): exact by construction -- the same register loads and vcallms 323 as the original
//   lean: vi1 alone, from the guest bytes
#ifndef B3NATIVE_TRACK_LITE_H
#define B3NATIVE_TRACK_LITE_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "b3host/call.h"
#include "b3host/eeasm.h"
#include "hook_table.h"
#include "vu0_unit.h"   // frustum323_lean

namespace b3native {

class TrackLite {
public:
    static constexpr b3host::gaddr kRenderMesh = 0x0026AF50u;
    static constexpr b3host::gaddr kFlush = 0x0026B1C0u;

    // The addresses of B3NATIVE_TRACK_LITE (empty: off); only the two above are accepted
    static std::vector<b3host::gaddr> requested() {
        std::vector<b3host::gaddr> out;
        const char* e = std::getenv("B3NATIVE_TRACK_LITE");
        for (const char* q = e; q && *q;) {
            char* end = nullptr;
            const unsigned long a = std::strtoul(q, &end, 16);
            if (end == q) break;
            out.push_back(static_cast<b3host::gaddr>(a));
            q = *end == ',' ? end + 1 : end;
        }
        return out;
    }

    bool install(HookTable& hooks, const std::vector<b3host::gaddr>& addrs) {
        const char* vu = std::getenv("B3NATIVE_TRACK_LITE_VU");
        const std::string mode = vu ? vu : "";
        if (!mode.empty() && mode != "1" && mode != "lean") {
            std::fprintf(stderr, "track_lite: B3NATIVE_TRACK_LITE_VU=%s: not 1 or lean: nothing hooked\n", vu);
            return false;
        }
        // native mode: render-lite (src/native/native_render.cpp, B3NM_RENDER's default) already returns from
        // RenderMesh at once and pass 2 replaces its caller RenderBeforeVehicles: nothing left for this hook to save
        if (hooks.hooked(kRenderMesh)) {
            std::printf("track_lite: 0x%08X already replaced (native mode's render-lite): not needed, nothing hooked\n", unsigned(kRenderMesh));
            return false;
        }
        std::vector<Hook> set;
        for (b3host::gaddr a : addrs) {
            HookEntry fn = a == kRenderMesh ? &render_mesh : a == kFlush ? &flush : nullptr;
            if (!fn) {
                std::fprintf(stderr, "track_lite: 0x%08X is not a track-lite function: nothing hooked\n", unsigned(a));
                return false;
            }
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "track_lite: 0x%08X has no native row: nothing hooked\n", unsigned(a));
                return false;
            }
            set.push_back({a, HookLayer::kPort, fn, nullptr});
        }
        std::string error;
        if (set.empty() || !hooks.install("port:track_lite", set, &error)) {
            std::fprintf(stderr, "track_lite: %s: nothing hooked\n", set.empty() ? "no address" : error.c_str());
            return false;
        }
        lean_ = mode == "lean";
        addrs_ = addrs;
        std::printf("track_lite: %zu functions keep their state, no packets (B3NATIVE_TRACK_LITE, VU %s):", addrs.size(), lean_ ? "lean" : "1");
        for (b3host::gaddr a : addrs) std::printf(" 0x%08X", unsigned(a));
        std::printf("\n");
        return true;
    }
    ~TrackLite() {
        for (b3host::gaddr a : addrs_)
            std::printf("track_lite: 0x%08X replaced %llu calls\n", unsigned(a), (unsigned long long)(a == kRenderMesh ? mesh_calls_ : flush_calls_));
    }

private:
    // the game thread's only (RenderMesh / Flush run there): plain counters, read at the end
    static inline std::uint64_t mesh_calls_ = 0, flush_calls_ = 0;
    static inline bool lean_ = false;

    static std::uint32_t w(const b3host::CallArgs& a, unsigned i) { return a.gpr[i].w[0]; }
    // `n` guest bytes at `g` (a window pointer; a copy into `buf` where the range is not in one window)
    static const unsigned char* bytes(b3host::gaddr g, std::uint32_t n, unsigned char* buf) {
        if (const void* p = b3host::host_pointer(g, n)) [[likely]] return static_cast<const unsigned char*>(p);
        b3host::copy_from_guest(buf, g, n);
        return buf;
    }

#ifdef B3NATIVE_TRACK_LITE_RECORD
    // a dev build's recorder (-DB3NATIVE_TRACK_LITE_RECORD='"path"', VU 1): runs of 256 consecutive launches every
    // B3NATIVE_TRACK_LITE_RECORD_EVERY (default 160,000: 8-9 runs over the full race; ~16,000 for the K2 race)
    static void record(const unsigned char* box, const unsigned char* frq, int r) {
        static std::FILE* f = std::fopen(B3NATIVE_TRACK_LITE_RECORD, "wb");
        static std::uint64_t k = 0;
#ifndef B3NATIVE_TRACK_LITE_RECORD_EVERY
#define B3NATIVE_TRACK_LITE_RECORD_EVERY 160000
#endif
        if (f && k++ % B3NATIVE_TRACK_LITE_RECORD_EVERY < 256) {
            const std::int32_t r32 = r;
            std::fwrite(box, 1, 64, f);
            std::fwrite(frq, 1, 96, f);
            std::fwrite(&r32, 4, 1, f);
            std::fflush(f);
        }
    }
#endif

    // a0 self, a1 the mesh's box (4 quads), a2 fl, a3 k (unused before the packet)
    static void render_mesh(const b3host::CallArgs& a, b3host::CallResult& res) {
        using b3host::load;
        using b3host::store;
        ++mesh_calls_;
        const b3host::gaddr self = w(a, 0), e = w(a, 1);
        std::int32_t fl = static_cast<std::int32_t>(w(a, 2));
        if (fl != 1) {
            const std::int32_t ix = load<std::int8_t>(self + 0x99);
            const b3host::gaddr fr = 0x01E327D0u + static_cast<std::uint32_t>(ix * 0x60);
            unsigned char bbuf[64], fbuf[96];
            const unsigned char* box = bytes(e, 64, bbuf);
            const unsigned char* frq = bytes(fr, 96, fbuf);
            int r;
            if (lean_) {
                r = frustum323_lean(box, frq);
            } else {
                b3asm::State& S = b3asm::state();
                S.vf[1] = b3asm::ldq(box + 0x30);
                S.vf[6] = b3asm::ldq(box + 0x20);
                S.vf[7] = b3asm::ldq(box + 0x00);
                S.vf[8] = b3asm::ldq(box + 0x10);
                for (unsigned k = 0; k < 4; ++k) S.vf[9 + k] = b3asm::ldq(frq + 0x20 + 16 * k);
                S.vf[13] = b3asm::ldq(frq + 0x00);
                S.vf[14] = b3asm::ldq(frq + 0x10);
                b3asm::vcallms(S, 323u);   // vcallms 0xA18
                r = static_cast<int>(b3asm::cfc2_vi(S, 1) & 0xFFFFu);
            }
#ifdef B3NATIVE_TRACK_LITE_RECORD
            record(box, frq, r);
#endif
            if (r == 0) {   // culled: nothing written
                b3host::detail::store_result(res, 0);
                return;
            }
            if (r == 2) fl = 1;   // inside every plane
        }
        const b3host::gaddr mc = load<std::uint32_t>(0x004E2A10u);   // _gpMeshCache
        const std::int32_t n = load<std::int32_t>(mc + 0);
        store<std::uint8_t>(self + 0x9B, 1);
        std::uint32_t p = load<std::uint32_t>(mc + 4) + 2 * 16;   // the DMA call tag, self+0x00
        if (n > 0) p += static_cast<std::uint32_t>(n) * 16;          // the cached quads
        store<std::int32_t>(mc + 0, 0);
        const std::int32_t c = n | (fl & ~static_cast<std::int32_t>(load<std::int8_t>(self + 0x98)));
        store<std::int8_t>(self + 0x98, static_cast<std::int8_t>(fl));
        if (c > 0) p += 2 * 16;                                     // self+0x10, the clip-mode quad
        p += 16;                                                    // chain 2's MSCNT / self+0x20
        store<std::uint32_t>(mc + 4, p);
        b3host::detail::store_result(res, 1);
    }

    // CB3TrackRendererSPRCache::Flush(this)
    static void flush(const b3host::CallArgs& a, b3host::CallResult&) {
        using b3host::load;
        using b3host::store;
        ++flush_calls_;
        const b3host::detail::IncomingScope incoming(*b3host::host_thread(), a);   // as native_entry: the callee's pass-through registers
        const b3host::gaddr self = w(a, 0);
        const std::int32_t n = (static_cast<std::int32_t>(load<std::uint32_t>(self + 4)) - static_cast<std::int32_t>(load<std::uint32_t>(self + 8))) / 16;
        b3host::call_guest<void>(0x001F3080u, int(0), int(n));   // _rwDMAOpenVIFPkt
        std::uint32_t dst = load<std::uint32_t>(0x004E27C0u);      // farFogPlane.field_0 (after the call: it may swap)
        if (n > 0) dst += static_cast<std::uint32_t>(n) * 16u;
        store<std::uint32_t>(0x004E27C0u, dst);
        store<std::uint32_t>(self + 4, load<std::uint32_t>(self + 8));
    }

    std::vector<b3host::gaddr> addrs_;
};

}  // namespace b3native

#endif
