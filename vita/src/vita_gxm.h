// the Vita's GPU path (vita_gxm.cpp): GXM, shaders compiled at run time, a textured quad that shows the game's movie
// pictures for now. Started with B3VITA_GXM=1 (vita_main.cpp).
#ifndef B3_VITA_GXM_H
#define B3_VITA_GXM_H

namespace b3vita::gxm {
bool start();   // false (and why, printed) when there is no GPU path: then the run stays headless
void stop();
}  // namespace b3vita::gxm

#endif
