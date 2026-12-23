// PLAY's startup check (vita_startup_check.cpp). Run from vita_main.cpp for PLAY launches only, after the run log is
// open and before the game, GXM or any worker thread starts.
#ifndef B3_VITA_STARTUP_CHECK_H
#define B3_VITA_STARTUP_CHECK_H

#include <string>
#include <vector>

namespace b3vita {

// Where the disc's files are under `root` (ux0:data/burnout3): <root>/disc when it holds SYSTEM.CNF, else <root> itself
// when it holds SYSTEM.CNF and SLUS_210.50 (the ISO's contents copied straight into the data folder). Empty: neither.
std::string find_disc_dir(const std::string& root);

// The player's setup checked before anything starts: libshacccg.suprx (the system's shader compiler), the disc's files
// (find_disc_dir), SYSTEM.CNF naming SLUS_210.50 (the NTSC-U disc) and SLUS_210.50 being the retail program (size and
// FNV-1a 64, b3port/game_program.h). All good: returns the disc folder. Otherwise an error screen (a CPU framebuffer) names
// each problem with its path and fix, waits for a button and ends the app (sceKernelExitProcess(1)): never returns then.
std::string play_startup_check(const std::string& root);

// ux0's free space, logged. Below `warn_mb` (vita_main.cpp: 300, B3VITA_FREE_WARN_MB; 0 off) it returns a short notice for
// the run's first screen (live.cpp's corner bubble, B3VITA_START_NOTICE); otherwise empty. Never blocks. Why 300 MB: the
// route cache writes a track's cache (15-27 MB) only while ux0 keeps 256 MB free after it (B3NATIVE_ROUTE_CACHE_FREE_MB).
std::string free_space_notice(const std::string& root, int warn_mb);

// The shader cache build (b3gfx_gxm_warm.inc wpe_first_build, wpe_hold): "BUILDING CACHE", the percent and a bar, drawn by
// the CPU into the buffer on screen. Only while the renderer is stopped (no flip queued). False: not a 960 x 544 buffer.
bool draw_shader_wait(int done, int total);

// `args`' "--game <dir>" value set to `dir` (added when missing); true when it changed
bool set_game_arg(std::vector<std::string>& args, const std::string& dir);

// The boot splash (B3VITA_SPLASH, vita_main.cpp): "Burnout 3 - loading..." on a dark screen, drawn by the CPU into one 2 MB
// CDRAM memblock and put on the display until GXM's first flip replaces it. splash_show: false = nothing shown (the block
// freed at once). splash_dots(n): the dots redrawn (0..3). splash_release: the block freed, only once the display no longer
// scans it (the caller waits for GXM's first flip and a VBlank after it). Each at most once, from one thread.
// Mode 2: no text: the game's own first loading screen from the frame the renderer kept at an earlier start
// (ux0:data/burnout3/cache/bootsplash.bin, b3live/boot_screen.h; live.cpp B3VITA_BOOT_FRAME), else black; no dots.
bool splash_show(int mode = 1);
void splash_dots(int n);
void splash_release();

}  // namespace b3vita

#endif
