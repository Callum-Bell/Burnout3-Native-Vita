// packet_lite.h -- vita2: B3NATIVE_PACKET_LITE=<hex address>[,<hex address>]: the vehicle renderer's per-object packet
// builders
// 0x70002000: +0x34C, +0x390.w2, +0x3C, +0x34, +0x38, +0x390.w0), and per mesh whose mask bit is set the
// _rwDMAOpenVIFPkt(0, d.3C + 12) call through dispatch (guest call, cost charged as the original's), the cursor advance
// by the packet's exact size (d.3C + 12 qwords), the d.3C reset and the +0x3A0.w1 write.
//   1 (default): exact by construction -- every launch with its register loads
//   251: entry 251 kept as above (with its +0x40 stores), every 362 launch and its read-backs dropped.
//   last: 251 and the last drawn mesh's 362
//   0: no launch (the first version; not exact).
#ifndef B3NATIVE_PACKET_LITE_H
#define B3NATIVE_PACKET_LITE_H

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "b3host/call.h"
#include "b3host/eeasm.h"
#include "hook_table.h"

namespace b3native {

class PacketLite {
public:
    static constexpr b3host::gaddr kRenderObject = 0x0021FBB0u;
    static constexpr b3host::gaddr kRenderDeformedObject = 0x0021F790u;

    // The addresses of B3NATIVE_PACKET_LITE (empty: off); only the two above are accepted
    static std::vector<b3host::gaddr> requested() {
        std::vector<b3host::gaddr> out;
        const char* e = std::getenv("B3NATIVE_PACKET_LITE");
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
        std::vector<Hook> set;
        for (b3host::gaddr a : addrs) {
            HookEntry fn = a == kRenderObject ? &render_object : a == kRenderDeformedObject ? &render_deformed : nullptr;
            if (!fn) {
                std::fprintf(stderr, "packet_lite: 0x%08X is not a packet-lite function: nothing hooked\n", unsigned(a));
                return false;
            }
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "packet_lite: 0x%08X has no native row: nothing hooked\n", unsigned(a));
                return false;
            }
            set.push_back({a, HookLayer::kPort, fn, nullptr});
        }
        std::string error;
        if (set.empty() || !hooks.install("port:packet_lite", set, &error)) {
            std::fprintf(stderr, "packet_lite: %s: nothing hooked\n", set.empty() ? "no address" : error.c_str());
            return false;
        }
        addrs_ = addrs;
        std::printf("packet_lite: %zu functions keep their state, no packets (B3NATIVE_PACKET_LITE):", addrs.size());
        for (b3host::gaddr a : addrs) std::printf(" 0x%08X", unsigned(a));
        std::printf("\n");
        return true;
    }
    ~PacketLite() { report(); }
    void report() const {
        for (b3host::gaddr a : addrs_) {
            const unsigned i = a == kRenderObject ? 0 : 1;
            std::printf("packet_lite: 0x%08X replaced %llu calls (%llu packets)\n", unsigned(a),
                        (unsigned long long)counts()[i].load(), (unsigned long long)packets()[i].load());
        }
    }

private:
    static std::atomic<std::uint64_t>* counts() { static std::atomic<std::uint64_t> c[2]; return c; }
    static std::atomic<std::uint64_t>* packets() { static std::atomic<std::uint64_t> c[2]; return c; }

    static std::uint32_t w(const b3host::CallArgs& a, unsigned i) { return a.gpr[i].w[0]; }

    // Both functions' common part. a0 self, a1 leType, a3 obj, t0 mask, t1 p5, f12 f; `n` deformation matrices (0:
    // RenderObject)
    static unsigned char* hp(b3host::gaddr g) { return static_cast<unsigned char*>(b3host::host_pointer(g, 16)); }

    // `vu`: the original's VU0 work kept exactly (register loads, vcallms 251 / 362, the read-backs and every
    // scratchpad store); only the qwords written to the DMA packet (farFogPlane's buffer) are left out
    static void body(const b3host::CallArgs& a, std::uint32_t n, unsigned which, int mode) {
        const bool vu = mode != kDrop;
        using b3host::load;
        using b3host::store;
        const b3host::detail::IncomingScope incoming(*b3host::host_thread(), a);   // as native_entry: the callee's pass-through registers
        const b3host::gaddr self = w(a, 0), obj = w(a, 3), mat = w(a, 2);
        const b3host::gaddr d = load<std::uint32_t>(self + 0x100);
        store<std::uint32_t>(d + 0x34C, load<std::uint32_t>(obj + 8));
        b3asm::State& S = b3asm::state();
        if (vu) {
            // RenderObject's p8 is the 8th integer argument (t2); RenderDeformedObject's the 9th (the entry sp + 0)
            const bool p8 = which == 0 ? (w(a, 6) & 0xFFu) != 0 : (load<std::uint64_t>(a.sp) & 0xFFu) != 0;
            b3asm::ctc2_vi(S, 3, p8 ? 1u : 0u);
            for (unsigned k = 0; k < 4; ++k) S.vf[1 + k] = b3asm::ldq(hp(mat + 16 * k));
            for (unsigned k = 0; k < 3; ++k) S.vf[5 + k] = b3asm::ldq(hp(d + 0x310 + 16 * k));
            for (unsigned k = 0; k < 4; ++k) S.vf[8 + k] = b3asm::ldq(hp(d + 0x40 + 0x50 + 16 * k));
            S.vf[12] = b3asm::ldq(hp(self + 0xB0 + 0x10));
            S.vf[13] = b3asm::ldq(hp(self + 0xB0 + 0x30));
            S.vf[14] = b3asm::ldq(hp(d + 0x340));
            b3asm::vcallms(S, 251u);   // vcallms 0x7D8
        }
        std::int32_t k;
        if (which == 0) {
            store<std::int32_t>(d + 0x398, 0);   // +0x390.w[2]
            store<std::int32_t>(d + 0x3C, 13);
            k = 13;
        } else {
            store<std::int32_t>(d + 0x3C, 13);
            if (vu) {   // the deformation matrices to +0x40 + 13 qwords
                const b3host::gaddr src = w(a, 6);
                for (std::uint32_t i = 0; i < 4 * n; ++i) b3asm::stq(hp(d + 0x40 + 16 * (13 + i)), b3asm::ldq(hp(src + 16 * i)));
            }
            store<std::int32_t>(d + 0x398, static_cast<std::int32_t>(n));
            store<std::int32_t>(d + 0x3C, static_cast<std::int32_t>(13 + 4 * n));
            k = static_cast<std::int32_t>(13 + 4 * n);
        }
        if (vu) {   // the 13-quad header's GIF tag (pcpyld) at +0x40
            const std::uint64_t lo = b3asm::sx32(static_cast<std::uint32_t>((k - 1) | 0x10000000));
            const std::uint64_t hi = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(((k - 1) << 16) | 0x6C0003C2)) << 32) | 0x01000404u;
            b3asm::stq(hp(d + 0x40), b3host::make_u128(std::uint32_t(lo), std::uint32_t(lo >> 32), std::uint32_t(hi), std::uint32_t(hi >> 32)));
        }
        store<std::uint32_t>(d + 0x34, a.fpr[0]);
        store<std::int32_t>(d + 0x38, static_cast<std::int32_t>(w(a, 5) & 0xFFFFu));
        store<std::int32_t>(d + 0x390, static_cast<std::int32_t>(w(a, 1)));   // +0x390.w[0]
        if (vu) {
            b3asm::ctc2_vi(S, 4, 0);
            static constexpr unsigned kOrder[12] = {5, 6, 7, 8, 1, 2, 3, 4, 14, 9, 10, 11};
            for (unsigned j = 0; j < 12; ++j) b3asm::stq(hp(d + 0x40 + 16 * (1 + j)), S.vf[kOrder[j]]);
        }
        const std::uint32_t mask = w(a, 4) & 0xFFFFu;
        const int count = load<std::int8_t>(obj + 0);
        int last = -1;   // kLast: the last mesh drawn
        if (mode == kLast)
            for (int i = 0; i < count; ++i)
                if (mask & load<std::uint16_t>(load<std::uint32_t>(obj + 4) + static_cast<std::uint32_t>(i << 4) + 8)) last = i;
        std::uint64_t packets_made = 0;
        for (int i = 0; i < count; ++i) {
            const b3host::gaddr e = load<std::uint32_t>(obj + 4) + static_cast<std::uint32_t>(i << 4);
            const std::uint32_t f8 = load<std::uint16_t>(e + 8);
            if ((mask & f8) == 0) continue;
            const b3host::gaddr dd = load<std::uint32_t>(self + 0x100);
            const bool run362 = mode == kAll || (mode == kLast && i == last);
            if (run362) {
                b3asm::ctc2_vi(S, 5, load<std::uint8_t>(e + 0xB));
                b3asm::ctc2_vi(S, 4, f8);
                b3asm::ctc2_vi(S, 6, load<std::uint8_t>(e + 0xD));
                b3asm::ctc2_vi(S, 9, load<std::uint8_t>(e + 0xA));
                for (unsigned j = 0; j < 4; ++j) S.vf[1 + j] = b3asm::ldq(hp(dd + 16 * j));
                b3asm::vcallms(S, 362u);   // vcallms 0xB50
            }
            b3host::call_guest<void>(0x001F3080u, int(0), int(load<std::int32_t>(dd + 0x3C) + 0xC));   // _rwDMAOpenVIFPkt
            const std::int32_t m = load<std::int32_t>(d + 0x3C);
            const b3host::gaddr p = load<std::uint32_t>(0x004E27C0u);   // farFogPlane.field_0
            if (m != 0) store<std::int32_t>(d + 0x3C, 0);
            if (run362) {   // the read-backs: vi7 -> +0x390.w[1], vi8 -> +0x3B0 (64-bit), vf6..vf9 -> +0x350..+0x380
                const std::uint32_t c7 = b3asm::cfc2_vi(S, 7), c8 = b3asm::cfc2_vi(S, 8);
                for (unsigned j = 0; j < 4; ++j) b3asm::stq(hp(d + 0x350 + 16 * j), S.vf[6 + j]);
                store<std::int32_t>(d + 0x394, static_cast<std::int32_t>(c7));
                store<std::uint64_t>(d + 0x3B0, b3asm::sx32(c8));
            }
            const std::int32_t f4 = load<std::int32_t>(e + 4);
            if (f4 != 0) store<std::int32_t>(d + 0x3A4, f4);   // +0x3A0.w[1]
            store<std::uint32_t>(0x004E27C0u, p + static_cast<std::uint32_t>(m + 12) * 16u);
            ++packets_made;
        }
        counts()[which].fetch_add(1, std::memory_order_relaxed);
        packets()[which].fetch_add(packets_made, std::memory_order_relaxed);
    }
    // B3NATIVE_PACKET_LITE_VU: 1 (default) every launch kept; 0 none; 251 the per-call launch only; last the per-call
    // launch and the last drawn mesh's
    enum { kDrop = 0, kAll = 1, k251 = 2, kLast = 3 };
    static int keep_vu() {
        static const int v = [] {
            const char* e = std::getenv("B3NATIVE_PACKET_LITE_VU");
            if (!e || !*e) return int(kAll);
            const std::string m(e);
            return m == "0" ? int(kDrop) : m == "251" ? int(k251) : m == "last" ? int(kLast) : int(kAll);
        }();
        return v;
    }
    static void render_object(const b3host::CallArgs& a, b3host::CallResult&) { body(a, 0, 0, keep_vu()); }
    // t2 the matrices, t3 n
    static void render_deformed(const b3host::CallArgs& a, b3host::CallResult&) { body(a, w(a, 7), 1, keep_vu()); }

    std::vector<b3host::gaddr> addrs_;
};

}  // namespace b3native

#endif
