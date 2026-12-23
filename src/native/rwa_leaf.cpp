// rwa-leaf: the SPU2 voice's leaf parameter accessors, registered for b3host::leaf_param (b3host/leaf_param.h: RWA's
// handle accessors call them directly when that is exact).
#include "b3gen/prelude.h"
#include "rwa/rwacore.h"
#include "rwa/rwaspu2.h"

#include "b3host/leaf_param.h"
#include "b3host/native_backend.h"

#include <cstdlib>

// the accessors (extern "C", defined in their generated unit's namespace) and their generated wrappers
#define B3_RWA_LEAVES(X) \
    X(002B08B0, RwReal) X(002B0900, RwReal) X(002B09C0, RwBool) X(002B0A00, RwUInt32) X(002B0A20, RwUInt32) \
    X(002B0A40, RwBool) X(002B0A80, RwBool) X(002B0AB0, RwReal) X(002B0AE0, RwReal) X(002B0B10, RwReal) \
    X(002B0B30, RwReal)
#define B3_RWA_LEAF_DECL(a, V) \
    extern "C" RwaSPU2Voice *func_##a(RwaSPU2Voice *v, RwUInt32 param, V *value); \
    b3host::gp<void> b3gen_##a(b3host::gp<void> a0, unsigned int a1, b3host::gp<void> a2);
B3_RWA_LEAVES(B3_RWA_LEAF_DECL)
#undef B3_RWA_LEAF_DECL

namespace {
// As the generated wrapper: `gp<void>(func(a0.cast<RwaSPU2Voice>(), a1, a2.cast<V>()))`, with a2's host pointer given
template <class V, RwaSPU2Voice* (*Fn)(RwaSPU2Voice*, RwUInt32, V*)>
b3host::gaddr leaf(b3host::gaddr obj, std::uint32_t index, void* value) {
    return b3host::gp<void>(Fn(b3host::gp<void>::from_raw(obj).cast<RwaSPU2Voice>(), index, static_cast<V*>(value))).raw;
}
#define B3_RWA_LEAF_ROW(a, V) \
    {0x##a##u, &b3host::traced_entry<0x##a##u, &b3host::native_entry<&b3gen_##a>>, &leaf<V, &func_##a>},
const b3host::LeafParam kLeaves[] = {B3_RWA_LEAVES(B3_RWA_LEAF_ROW)};
#undef B3_RWA_LEAF_ROW

// add_cost(k) on the bound backend now would not run its timed event: NativeBackend::add_cost runs on_time once cost()
// reaches time_event_. Any other backend: no (the call path).
bool native_cost_fits(std::uint32_t k) {
    static b3host::Backend* seen = nullptr;
    static b3host::NativeBackend* nb = nullptr;
    b3host::Backend* b = &b3host::backend();
    if (b != seen) {
        seen = b;
        nb = dynamic_cast<b3host::NativeBackend*>(b);
    }
    return nb != nullptr && (!nb->on_time || nb->cost() + k < nb->time_event_);
}

[[maybe_unused]] const bool g_registered = [] {   // sorted by address (set_leaf_params)
    const char* e = std::getenv("B3NATIVE_LEAF_PARAM");
    if (!(e && e[0] == '0' && e[1] == 0))
        b3host::set_leaf_params(kLeaves, sizeof kLeaves / sizeof kLeaves[0], &native_cost_fits);
    return true;
}();
}  // namespace
