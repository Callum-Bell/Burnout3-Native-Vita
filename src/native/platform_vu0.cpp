// platform_vu0.cpp -- see platform_vu0.h: the native platform's one VU0 (src/native/vu0_unit.h).
#include "platform_vu0.h"

#include "site_counts.h"
#include "vu0_unit.h"

#include <cstdlib>
#include <cstring>

namespace b3native::platform {
namespace {
Vu0Unit* g_unit = nullptr;   // the unit once made (vu0_fast_call's plain pointer)
Vu0Unit& vu0() {
    static Vu0Unit* v = [] {
        auto* u = new Vu0Unit;
        if (const char* e = std::getenv("B3_VU0_STATS"); e && *e == '1') std::atexit([] { vu0_report(stderr); });
        g_unit = u;
        return u;
    }();
    return *v;
}
}  // namespace

void vu0_fast_call(b3asm::State& s, std::uint32_t entry) {
    B3_SITE_COUNT(site_counts::vu0_launch(entry));   // the counting build only (as vu0_micro_call)
    Vu0Unit* u = g_unit;
    if (!u) [[unlikely]] u = &vu0();   // the first launch makes the unit, as vu0_micro_call's first call does
    u->call_fast(s, entry);
}
bool vu0_fast_wanted() {
    const char* e = std::getenv("B3NATIVE_VU0_FAST");
    return e && std::strcmp(e, "1") == 0;
}
void vu0_totals(std::FILE* out, const char* prefix, std::uint64_t vblank) {
    Vu0Unit& u = vu0();
    std::fprintf(out, "%sVU0 totals at VBlank %llu: %llu launches (%llu counted), %llu pairs, %llu generated, %llu specialised; fast %d\n",
                 prefix, static_cast<unsigned long long>(vblank), static_cast<unsigned long long>(u.calls()),
                 static_cast<unsigned long long>(g_vu0_launches),
                 static_cast<unsigned long long>(g_vu0_pairs), static_cast<unsigned long long>(u.aot_launches()),
                 static_cast<unsigned long long>(u.spec_launches()), u.fast() ? 1 : 0);
}

std::uint8_t* vu0_micro_bytes() { return vu0().micro_bytes(); }
std::uint8_t* vu0_data_bytes() { return vu0().data_bytes(); }
void vu0_micro_changed() { vu0().micro_changed(); }
std::uint64_t vu0_micro_calls() { return vu0().calls(); }
void vu0_micro_call(b3asm::State& s, std::uint32_t entry, std::uint32_t caller_pc) {
    B3_SITE_COUNT(site_counts::vu0_launch(entry));   // the counting build only
    vu0().call(s, entry, caller_pc);
}
void vif0_upload(std::uint32_t chcr, std::uint32_t tadr, const std::function<std::uint32_t(std::uint32_t)>& read32) {
    vu0().vif0_upload(chcr, tadr, read32);
}
void vu0_report(std::FILE* out) { vu0().report(out); }
void vu0_set_strict(bool on) { vu0().set_strict(on); }
void vu0_summary(std::FILE* out, const char* prefix) { vu0().summary(out, prefix); }
bool vu0_triclip_ready() { return vu0().triclip_ready(); }
vu0aot::Core& vu0_core() { return vu0().core(); }
void vu0_account(std::uint32_t entry, std::uint64_t launches, std::uint64_t pairs, bool image_b) {
    for (std::uint64_t k = 0; k < launches; ++k) B3_SITE_COUNT(site_counts::vu0_launch(entry));   // the counting build only
    vu0().account(entry, launches, pairs, image_b);
}
unsigned vu0_spline_launch(b3asm::State& s) {
    const unsigned n = vu0().spline_launch(s);
    if (n != 0u) B3_SITE_COUNT(site_counts::vu0_launch(0u));   // the counting build only (as vu0_micro_call)
    return n;
}
bool vu0_sphere_launch(b3asm::State& s, std::uint32_t entry) {
    if (!vu0().sphere_launch(s, entry)) return false;
    B3_SITE_COUNT(site_counts::vu0_launch(entry));   // the counting build only (as vu0_micro_call)
    return true;
}
bool vu0_sphere_pure(std::uint32_t entry) { return vu0().sphere_pure(entry); }
Vu0KernelFn vu0_sphere_kernel(std::uint32_t entry) { return vu0().sphere_kernel(entry); }

}  // namespace b3native::platform
