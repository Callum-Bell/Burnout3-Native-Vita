// packet_skip.h -- vita1: B3NATIVE_SKIP_PACKETS=<hex address>[,<hex address>...]: those guest functions return at once
// (a port hook that never calls the function below it).
#ifndef B3NATIVE_PACKET_SKIP_H
#define B3NATIVE_PACKET_SKIP_H

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "hook_table.h"

namespace b3native {

class PacketSkip {
public:
    // The addresses of B3NATIVE_SKIP_PACKETS (empty: off)
    static std::vector<b3host::gaddr> requested() {
        std::vector<b3host::gaddr> out;
        const char* e = std::getenv("B3NATIVE_SKIP_PACKETS");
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
        if (addrs.empty() || addrs.size() > kMax) return false;
        std::vector<Hook> set;
        for (std::size_t i = 0; i < addrs.size(); ++i) {
            if (!hooks.has_row(addrs[i])) {
                std::fprintf(stderr, "packet_skip: 0x%08X has no native row: nothing skipped\n", unsigned(addrs[i]));
                return false;
            }
            set.push_back({addrs[i], HookLayer::kPort, kSkip[i], &next_[i]});
        }
        std::string error;
        if (!hooks.install("port:packet_skip", set, &error)) {
            std::fprintf(stderr, "packet_skip: %s: nothing skipped\n", error.c_str());
            return false;
        }
        addrs_ = addrs;
        std::printf("packet_skip: %zu functions return at once (B3NATIVE_SKIP_PACKETS):", addrs.size());
        for (b3host::gaddr a : addrs) std::printf(" 0x%08X", unsigned(a));
        std::printf("\n");
        return true;
    }
    ~PacketSkip() { report(); }
    // calls skipped per address, for the end-of-run line
    void report() const {
        for (std::size_t i = 0; i < addrs_.size(); ++i)
            std::printf("packet_skip: 0x%08X skipped %llu calls\n", unsigned(addrs_[i]), (unsigned long long)counts()[i].load());
    }

private:
    static constexpr std::size_t kMax = 8;
    static std::atomic<std::uint64_t>* counts() { static std::atomic<std::uint64_t> c[kMax]; return c; }
    template <std::size_t I>
    static void skip(const b3host::CallArgs&, b3host::CallResult&) { counts()[I].fetch_add(1, std::memory_order_relaxed); }
    static constexpr void (*kSkip[kMax])(const b3host::CallArgs&, b3host::CallResult&) = {&skip<0>, &skip<1>, &skip<2>, &skip<3>,
                                                                                         &skip<4>, &skip<5>, &skip<6>, &skip<7>};
    void (*next_[kMax])(const b3host::CallArgs&, b3host::CallResult&) = {};
    std::vector<b3host::gaddr> addrs_;
};

}  // namespace b3native

#endif
