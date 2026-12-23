// platform_charge.h -- virtual EE time for a platform row that stands for more retail code than its own entry
// (sif-lane).
#ifndef B3NATIVE_PLATFORM_CHARGE_H
#define B3NATIVE_PLATFORM_CHARGE_H

#include "b3host/host.h"

#include <cstdint>

namespace b3native::platform {

// The static cost of the retail function at `fn` (its size / 4 from the decomp's function list; fatal when the list has
// no function there).
std::uint32_t static_cost(b3host::gaddr fn);
// One nested call's worth of virtual time: as if the row had called fn and fn had returned at once.
void charge(b3host::gaddr fn);
// The same for several calls in order.
inline void charge(std::initializer_list<b3host::gaddr> fns) {
    for (b3host::gaddr f : fns) charge(f);
}

// A semaphore a library keeps for its whole life (its request lock and the like): made through the kernel's CreateSema
// (the call and its time as the library's)
std::int32_t library_sema(std::int32_t max_count, std::int32_t init_count);
void library_sema_delete(std::int32_t id);

}  // namespace b3native::platform

#endif
