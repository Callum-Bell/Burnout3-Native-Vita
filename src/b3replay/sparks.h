// b3replay sparks (docs/native-renderer.md): the six CB3SparkArray drawn the game's way from the captured state
// (ContactFx: array heads, params, ring blocks, the static DMA chains and the 18-frame camera history).
#ifndef B3REPLAY_SPARKS_H
#define B3REPLAY_SPARKS_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "b3asset/particleshade.h"
#include "b3asset/popcornshade.h"
#include "b3gfx/b3gfx.h"
#include "capture.h"

namespace b3asset { struct DecodedRaster; }   // (raster.h: RACE-60 crash windows (c) fx_alpha_mask_make)

namespace b3replay {

struct SparkStats {
    int arrays = 0, banks = 0, segments = 0, quads = 0, culled = 0, intervals = 0;
    // B3NATIVE_SPARKS_CUT: `vis_max` the most history intervals any renderable array built (its `intervals` without the
    // cut)
    int vis_max = 0;
    long long work = 0, kept = 0;
};

// B3NATIVE_SPARKS_CUT=1. The streak's texture coordinate s rises with the interval's age (st_t: s_k = +0x6C + (t0 -
// t_k) x rate) and reaches 1.0 at about 49 ms
bool sparks_cut_on();
// the tick's renderable spark arrays (RenderSparkArray's test, as build_sparks makes it), -1 when the tick has no spark
// state or no camera history; `now` (when given) the history's newest time (BeginRender's t)
int spark_live_arrays(const ContactFx& c, float* now = nullptr);
// a camera history's newest time (hist[0].t)
float spark_history_time(const SparkHistory& h);

// Builds the quads RenderPostFogEffects 0x261E00 -> CB3SparkRenderer draws for the tick (none unless the capture holds
// the whole camera history this tick). `cam914` = camera record (+0x170, +0x174, +0x178, +0x168).
bool build_sparks(const ContactFx& c, const std::uint32_t cam914[4], std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx,
                  SparkStats* stats = nullptr, int level = 3, std::uint32_t half_bits = 0);
// the tick's half step h as float bits (0: no half build, the in-between frames hold the tick's build)
std::uint32_t spark_half_bits(const ContactFx& c);

// the particle effects' levels. A particle's identity (its array, bank and slot in the game's ring: the same number for
// as long as the particle lives, from tick to tick and frame to frame) is mixed into 2 bits
std::uint32_t particle_id(std::uint32_t array, std::uint32_t bank, std::uint32_t slot);
bool particle_kept(int level, std::uint32_t id);
// so that a thinned effect still reads as bright, the particles a level keeps are drawn a little larger
float spark_width_scale(int level);
float debris_size_scale(int level);

// Popcorn: CB3PopcornArray::Render 0x365920 per array (RenderPostFogEffects 0x261E00 draws the four only while the
// player's crash flag gWorld + 0x12C63A is set)
struct PopcornDraw {
    int array = 0;
    std::uint32_t alpha = 0;     // array +0x0 low word: ALPHA_1 (0x48 array 0, 0x44 arrays 1-3)
    const char* texture = "";
    std::uint32_t first = 0, count = 0;   // indices
};
// `level` as build_sparks (the sprites of a thinned particle are left out; the others are drawn exactly as at High).
// sixty R5: `dt` the game's step for the tick (the program's per-frame time, 1/60 at 60 Hz, 1/30 at the 30 Hz step).
int build_popcorn(const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                  std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level = 3,
                  float dt = 1.0f / 60.0f);
// build_popcorn's result (the same vertex, index and draw bytes, the same count) in passes per array
struct PopcornScratch {
    std::vector<b3asset::PopcornLive> live;
    std::vector<std::uint32_t> keep, depth, fade;   // fade: 4 a kept particle
};
int build_popcorn_fast(const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                       std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level, float dt,
                       PopcornScratch& w, bool hw);
// build_popcorn_fast's part for array `a` alone (appended to verts / idx / draws as there); build_popcorn_fast is these
// for a = 0..3 in order
int build_popcorn_fast_array(int a, const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                             std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level,
                             float dt, PopcornScratch& w, bool hw);

// CRASH60 WP-A POPCORN-GPU (effects.h, B3NATIVE_POPCORN_GPU; vita/shaders/popcorn_v.cg). NOT exact: IEEE float on the
// GPU in place of the PS2 float model, the ST mirror by slot parity in place of the game camera's sprite order.
struct PopcornGpuArrayInfo {
    std::uint32_t alpha = 0;
    const char* texture = "";
    float lifetime = 0;   // params +0xC (L)
};
bool popcorn_gpu_array_info(int a, const ContactFx& c, PopcornGpuArrayInfo& out);
// Pack: every slot of array `a` whose birth time ts lies in [lo, hi) (the slots that can be live for a `now` in [lo +
// L, hi]) and that the effects level keeps, four vertices each, appended to `out`
int pack_popcorn_gpu_array(int a, const ContactFx& c, float lo, float hi, int level, std::vector<b3gfx::Vertex>& out,
                           std::vector<std::uint32_t>* slots);
// The vertex program's per-array uniforms for a frame (32 floats: pc_t, pc_c0, pc_dc, pc_fade, pc_eye, pc_at, pc_sr,
// pc_up, in popcorn_v.cg's order), from the same set-up build_popcorn_fast_array makes.
bool popcorn_gpu_uniforms(int a, const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                          int level, float dt, float u[32]);
// popcorn_v.cg's math on one packed vertex in host float (the B3NATIVE_POPCORN_GPU=2 check's mirror)
struct PopcornGpuVertex {
    bool live = false;
    float pos[3] = {};
    std::uint32_t rgba = 0;
    float uv[2] = {};
};
void popcorn_gpu_eval(const float u[32], const b3gfx::Vertex& v, PopcornGpuVertex& o);

// Particles (docs/native-renderer.md): the 24 CB3ParticleArray (tyre / exhaust smoke, dust, gravel, snow, glass, fire,
// explosions), CB3ParticleRenderer::EndRender 0x254580 / DispatchArray 0x254340 per array and bank
struct ParticleDraw {
    int array = 0, bank = 0;
    std::string texture;
    std::uint64_t alpha = 0, test = 0;
    std::uint32_t first = 0, count = 0;   // indices
};
//    "screen"; triangles unclipped) per array, and the part a trim to the texture's visible alpha would leave out;
//    effects.cpp prints "[b3live] FX-FILL ..." every 300 frames (crash / driving frames apart).
//    frame as it was where As = 0 (GS ALPHA C = As, D = Cd: the GXM effect blend SRC_ALPHA x Cs + (1 - As or 1) x Cd)
//    is cut to the part of its UV rectangle whose bilinear taps can read a texel with an alpha byte > 0 (FxAlphaMask,
//    one texel of margin), or left out where there is none. Outside that part every pixel's As = floor(At x 128 x Av) /
//    128 is 0 and the blend keeps Cd, Z is never written (ZMSK) and the alpha test keeps or drops only such pixels:
//    the picture is the same but for the cut quad's own interpolation (its corners are the old corners' affine mix: a
//    UV may round differently in its last bit). Only parallelogram sprites with a rectangular UV pattern and one
//    colour, a mask for the texture, and a mip level <= 2 at the sprite's size
//    B3VITA_FX_TRIM_VERIFY=<n>: the first crash build (or the 600th build) and every n-th after it keep the untrimmed
//    vertices too (dropped sprites kept as zero-area quads); its draws carry DrawItem::fx_alt and the GXM backend draws
struct FxAlphaMask;   // (sparks.cpp) per texture: the UV cells' largest readable alpha
// the mask of `tex` (the name a ParticleDraw carries), made from its decoded raster by Effects at the draw's first use
std::shared_ptr<const FxAlphaMask> fx_alpha_mask_find(const std::string& tex);
bool fx_alpha_mask_known(const std::string& tex);   // made (or tried: a texture with no mask is remembered as such)
void fx_alpha_mask_make(const std::string& tex, const b3asset::DecodedRaster* r);   // r null or not RGBA: no mask
void fx_alpha_mask_clear();
std::size_t fx_alpha_mask_bytes();   // the masks' memory
struct ParticleFill {
    float scr[b3asset::kParticleArrays] = {}, trim[b3asset::kParticleArrays] = {};   // screens drawn; screens a trim leaves out
    std::uint32_t sprites = 0, trimmed = 0, dropped = 0, lod = 0, nomask = 0, other = 0;
    // (c2) strip quads (fx_trim_quad) alike; tris: the other triangles (strips that are no isolated quad, triangle
    // lists)
    std::uint32_t quads = 0, qtrimmed = 0, qdropped = 0, qlod = 0, qnomask = 0, qother = 0, tris = 0;
};
// PICTURE CHANGE, default off; b3live/fx_trim.h fx_smoke_cap: B3VITA_FX_SMOKE_CAP=<n> caps each particle build's fill
// at n / 100 screens
struct FxCapStats {
    float scr = 0, dropped = 0;
    std::uint32_t units = 0, left_out = 0;
    std::uint32_t max_alpha = 0;             // the largest vertex alpha among the units left out (0..255)
};
struct ParticleTrimIn {
    bool fill = false, trim = false;
    std::vector<b3gfx::Vertex>* ref = nullptr;   // the verify build: the untrimmed vertices, one for one with `verts`
    float cap = 0.0f;                            // RACE-60 r2 B3VITA_FX_SMOKE_CAP: screens; 0 off
};
struct ParticleBuildStats {
    int arrays = 0, banks = 0, quads = 0, triangles = 0;
    b3asset::ParticleStats vu;
    ParticleFill fill;   // with B3VITA_FX_FILL / B3VITA_FX_TRIM only
    FxCapStats cap;      // with B3VITA_FX_SMOKE_CAP only
};
// `crash` = the player's crash flag (the crash banks are drawn only then), `debris_level` / `smoke_level` as the effect
// levels
int particle_layer_level(int setting, bool full);

bool build_particles(const ContactFx& c, bool crash, int smoke_level, int debris_level, b3asset::ParticleVu& vu,
                     std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<ParticleDraw>& draws,
                     ParticleBuildStats* stats = nullptr, float time_add = 0.0f,   // WP-V time_add: ParticleVu::run's
                     const ParticleTrimIn* trim = nullptr);

// The array whose raster EndRender 0x2636B0 binds (the first renderable one's; all six name "fxspark" [C params
// +0x68]).
const char* spark_texture_name();

}  // namespace b3replay

#endif
