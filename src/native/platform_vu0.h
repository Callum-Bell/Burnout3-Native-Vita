// platform_vu0.h -- VU0 micro mode (then vu0): VU0's 4 KB micro and data memories, VCALLMS / VCALLMSR, and VIF0's MPG,
// with the macro-mode registers (a b3asm::State: VF, VI, ACC, I, Q, R) as the register file.
#ifndef B3NATIVE_PLATFORM_VU0_H
#define B3NATIVE_PLATFORM_VU0_H

#include "b3host/eeasm.h"

#include <cstdint>
#include <cstdio>
#include <functional>

namespace b3native::vu0aot {
struct Core;   // src/native/vu0_aot_rt.h
}

namespace b3native::platform {

// The memories as bytes (micro: 512 64-bit pairs, lower word first; data: 256 qwords).
std::uint8_t* vu0_micro_bytes();   // 4096 bytes; call vu0_micro_changed() after writing
std::uint8_t* vu0_data_bytes();    // 4096 bytes
void vu0_micro_changed();
// VCALLMS entry (the pair index, (word >> 6) & 0x7FFF; CMSAR0): runs on `s` (VF, VI, ACC, I, Q, R) to the E bit.
// `caller_pc` is for the reports only.
void vu0_micro_call(b3asm::State& s, std::uint32_t entry, std::uint32_t caller_pc = 0);
std::uint64_t vu0_micro_calls();
// WP3 B3NATIVE_VU0_FAST (vu0_unit.h Vu0Unit::call_fast; default 0): b3asm::vcallms's hook when B3NATIVE_VU0_FAST=1
// (platform_hw.cpp)
void vu0_fast_call(b3asm::State& s, std::uint32_t entry);
bool vu0_fast_wanted();
// B3NATIVE_VU0_TOTALS=1, native_play every 300 VBlanks: "<prefix>VU0 totals at VBlank V: L launches, P pairs, G
// generated, S specialised (slot sums: launches, pairs), fast 0|1" -- equal with the switches on and off
void vu0_totals(std::FILE* out, const char* prefix, std::uint64_t vblank);

// a VIF0 transfer (HwModel::on_vif0_kick: CHCR, TADR) loads the retail VU0 image whose DMA chain is at TADR -- one of
// the four (C decomp assembly/assets/vu game_004787D0 / 00479610 / 0047F6D0 / 004839E0)
void vif0_upload(std::uint32_t chcr, std::uint32_t tadr, const std::function<std::uint32_t(std::uint32_t)>& read32);

// Counters (B3_VU0_STATS=1 prints them at exit).
void vu0_report(std::FILE* out);
// vu0n: native_play --strict -- a launch no generated program covers ends the run in an interpreter build too
void vu0_set_strict(bool on);
// The end-of-run line: launches, generated, interpreted, without a generated program (Vu0Unit::summary)
void vu0_summary(std::FILE* out, const char* prefix);

// src/native/native_hot/triclip.cpp: whether func_00272EA0's launches may run as one host function
// (Vu0Unit::triclip_ready)
bool vu0_triclip_ready();
vu0aot::Core& vu0_core();
// `image_b`: launches of image 004839E0
void vu0_account(std::uint32_t entry, std::uint64_t launches, std::uint64_t pairs, bool image_b = false);
// src/native/native_hot/spline.cpp: image 004839E0's entry 0 run straight on `s` as the exact generated specialised
// launch, counted as a launch (Vu0Unit::spline_launch)
unsigned vu0_spline_launch(b3asm::State& s);
// src/native/native_hot/worldsphere.cpp: image 004787D0's entry 0 / 5 straight on `s` as call()'s specialised launch,
// counted as one (Vu0Unit::sphere_launch)
bool vu0_sphere_launch(b3asm::State& s, std::uint32_t entry);
bool vu0_sphere_pure(std::uint32_t entry);
// src/native/native_hot/sphere16.cpp: the lazy / native kernel a launch of image 004787D0's entry 0 / 5 would run now
// (Vu0Unit::sphere_kernel), or null.
using Vu0KernelFn = unsigned (*)(b3asm::State&, vu0aot::Core&, std::uint32_t*);
Vu0KernelFn vu0_sphere_kernel(std::uint32_t entry);

}  // namespace b3native::platform

#endif
