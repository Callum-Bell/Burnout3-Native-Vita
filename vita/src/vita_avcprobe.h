// B3VITA_AVC_PROBE: the Vita H.264 hardware decoder's init / caps / teardown report (vita/src/vita_avcprobe.cpp).
// Measurement only: no game state, no picture, no files (the run log's lines only).
#ifndef B3_VITA_AVCPROBE_H
#define B3_VITA_AVCPROBE_H

#include <string>

namespace b3vita {
// Runs the probe on the calling thread (vita_main.cpp runs it on its own thread under a watchdog). Each step's line is
// printed and flushed before the step ("[vita] avcprobe step ..."), so a hang shows where. `step` names the step now
// running (for the watchdog's line). Returns the one-line summary ("[vita] avcprobe summary: ..."). A build without
// B3VITA_AVC_PROBE_BUILD (vita/CMakeLists.txt, default OFF: no SceVideodec import) returns "not built" at once.
std::string avc_probe(const char* volatile* step);
}  // namespace b3vita

#endif
