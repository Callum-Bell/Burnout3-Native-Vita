// hook_count.h -- UPSTREAM-4: which hooked game functions the game thread pays for.
#ifndef B3NATIVE_HOOK_COUNT_H
#define B3NATIVE_HOOK_COUNT_H

#include "hook_table.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace b3native {

class HookCount {
public:
    static unsigned period() {
        const char* e = std::getenv("B3NATIVE_HOOK_COUNT");
        const long n = e && *e ? std::atol(e) : 0;
        return n > 0 ? unsigned(n) : 0u;
    }
    // `name(addr)`: the function's name for the lines
    template <class NameFn>
    bool install(HookTable& t, NameFn name) {
        period_ = period();
        if (period_ == 0) return false;
        std::vector<Hook> set;
        for (b3host::gaddr a : t.hooked_addresses()) {
            auto rec = std::make_unique<Rec>();
            rec->address = a;
            rec->name = name(a);
            for (const HookTable::Link& l : t.chain(a))
                if (l.layer != HookLayer::kGenerated) rec->owners += (rec->owners.empty() ? "" : " ") + l.owner;
            const Hook h = bind_hook(a, HookLayer::kPort, &entry, rec.get());
            if (!h.fn) break;   // no bound slot left: the rest uncounted
            set.push_back(h);
            recs_.push_back(std::move(rec));
        }
        std::string error;
        if (set.empty() || !t.install("port:hook_count", set, &error)) {
            std::fprintf(stderr, "hook_count: %s\n", set.empty() ? "nothing hooked" : error.c_str());
            recs_.clear();
            return false;
        }
        std::printf("hook_count: %zu hooked addresses counted, a report every %u VBlanks (B3NATIVE_HOOK_COUNT)\n", recs_.size(), period_);
        std::fflush(stdout);
        return true;
    }
    // each VBlank (the game thread's VBlank hook)
    void vblank(std::uint64_t v) {
        if (recs_.empty() || v == 0 || v % period_ != 0) return;
        std::vector<std::pair<std::uint64_t, const Rec*>> rows;
        std::uint64_t total = 0;
        for (auto& r : recs_) {
            const std::uint64_t d = r->calls - r->last;
            r->last = r->calls;
            total += d;
            if (d) rows.emplace_back(d, r.get());
        }
        std::sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        for (const auto& [d, r] : rows)
            std::printf("hook_count: VBlank %llu 0x%08X %s: %llu calls (%.1f / VBlank) [%s]\n", static_cast<unsigned long long>(v),
                        unsigned(r->address), r->name.c_str(), static_cast<unsigned long long>(d), double(d) / period_, r->owners.c_str());
        std::printf("hook_count: VBlank %llu: %llu calls into %zu hooked addresses in the last %u VBlanks (%.1f / VBlank)\n",
                    static_cast<unsigned long long>(v), static_cast<unsigned long long>(total), rows.size(), period_, double(total) / period_);
        std::fflush(stdout);
    }

private:
    struct Rec {
        b3host::gaddr address = 0;
        std::uint64_t calls = 0, last = 0;   // the game thread's (the hooks run there)
        std::string name, owners;
    };
    static void entry(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        ++static_cast<Rec*>(user)->calls;
        next(a, r);
    }
    std::vector<std::unique_ptr<Rec>> recs_;
    unsigned period_ = 0;
};

}  // namespace b3native

#endif
