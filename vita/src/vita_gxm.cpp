// The first GPU path on the Vita (GXM): a 960x544 double-buffered display, shaders compiled at run time by the system's Cg
// compiler (ur0:data/external/libshacccg.suprx, loaded here; the weak SceShaccCg stubs bind to it), one textured full-screen
// quad showing the game's movie pictures, handed over by platform_movie.cpp's write_picture as 16x16 RGBA macroblock strips
// (b3vita_movie_picture below) and untiled on the render thread. On only with B3VITA_GXM=1.
#include "vita_gxm.h"

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/shacccg.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kW = 960, kH = 544, kStride = 960, kBufs = 2;
constexpr unsigned align_up(unsigned v, unsigned a) { return (v + a - 1) & ~(a - 1); }

struct Block { SceUID uid = -1; void* base = nullptr; };

void* gpu_alloc(SceKernelMemBlockType type, unsigned size, unsigned attribs, Block& b) {
    size = align_up(size, type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256u * 1024u : 4u * 1024u);
    b.uid = sceKernelAllocMemBlock("b3gxm", type, size, nullptr);
    if (b.uid < 0) return nullptr;
    sceKernelGetMemBlockBase(b.uid, &b.base);
    if (sceGxmMapMemory(b.base, size, static_cast<SceGxmMemoryAttribFlags>(attribs)) < 0) {
        sceKernelFreeMemBlock(b.uid);
        b = Block{};
        return nullptr;
    }
    return b.base;
}
void* usse_alloc(bool vertex, unsigned size, unsigned* offset, Block& b) {
    size = align_up(size, 4096u);
    b.uid = sceKernelAllocMemBlock("b3gxm_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, nullptr);
    if (b.uid < 0) return nullptr;
    sceKernelGetMemBlockBase(b.uid, &b.base);
    const int r = vertex ? sceGxmMapVertexUsseMemory(b.base, size, offset) : sceGxmMapFragmentUsseMemory(b.base, size, offset);
    if (r < 0) {
        sceKernelFreeMemBlock(b.uid);
        b = Block{};
        return nullptr;
    }
    return b.base;
}

struct DisplayData { void* address; };
void display_callback(const void* data) {
    const DisplayData* d = static_cast<const DisplayData*>(data);
    SceDisplayFrameBuf fb{};
    fb.size = sizeof fb;
    fb.base = d->address;
    fb.pitch = kStride;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = kW;
    fb.height = kH;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

void* patcher_alloc(void*, unsigned size) { return std::malloc(size); }
void patcher_free(void*, void* p) { std::free(p); }

// ---- the run-time shader compiler ----
const char* kVertexSrc =
    "void main(float2 aPosition, float2 aTexcoord, float2 out vTexcoord : TEXCOORD0, float4 out vPosition : POSITION)\n"
    "{ vPosition = float4(aPosition, 0.0f, 1.0f); vTexcoord = aTexcoord; }\n";
const char* kFragmentSrc =
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex : TEXUNIT0) { return tex2D(tex, vTexcoord); }\n";

const char* g_source = nullptr;
SceShaccCgSourceFile g_file{};
SceShaccCgSourceFile* open_file(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*, const char**) {
    g_file.fileName = name;
    g_file.text = g_source;
    g_file.size = static_cast<SceUInt32>(std::strlen(g_source));
    return &g_file;
}

SceGxmProgram* compile(const char* src, bool vertex) {
    g_source = src;
    SceShaccCgCallbackList cb{};
    sceShaccCgInitializeCallbackList(&cb, SCE_SHACCCG_TRIVIAL);
    cb.openFile = open_file;
    SceShaccCgCompileOptions opt{};
    sceShaccCgInitializeCompileOptions(&opt);
    opt.mainSourceFile = vertex ? "b3_vertex.cg" : "b3_fragment.cg";
    opt.targetProfile = vertex ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opt.entryFunctionName = "main";
    opt.locale = SCE_SHACCCG_ENGLISH;
    opt.optimizationLevel = 3;
    const SceShaccCgCompileOutput* out = sceShaccCgCompileProgram(&opt, &cb, 0);
    if (!out) {
        std::printf("[gxm] shader compiler: no output\n");
        return nullptr;
    }
    for (int i = 0; i < out->diagnosticCount; ++i)
        std::printf("[gxm] shader %s: %s\n", vertex ? "vertex" : "fragment", out->diagnostics[i].message);
    SceGxmProgram* p = nullptr;
    if (out->programData && out->programSize) {
        p = static_cast<SceGxmProgram*>(std::malloc(out->programSize));
        std::memcpy(p, out->programData, out->programSize);
        if (sceGxmProgramCheck(p) < 0) {
            std::printf("[gxm] shader %s: the compiled program does not check\n", vertex ? "vertex" : "fragment");
            std::free(p);
            p = nullptr;
        }
    }
    sceShaccCgDestroyCompileOutput(out);
    return p;
}

// ---- the state ----
struct Vertex { float x, y, u, v; };

struct Gxm {
    SceGxmContext* ctx = nullptr;
    SceGxmRenderTarget* rt = nullptr;
    SceGxmShaderPatcher* patcher = nullptr;
    Block vdm, vring, fring, fusse, bufs[kBufs], depth, pbuf, pvusse, pfusse, verts, tex;
    unsigned fusse_off = 0, pvusse_off = 0, pfusse_off = 0;
    void* host_mem = nullptr;
    void* fb[kBufs] = {};
    SceGxmColorSurface surf[kBufs] = {};
    SceGxmSyncObject* sync[kBufs] = {};
    SceGxmDepthStencilSurface ds{};
    SceGxmShaderPatcherId vid = nullptr, fid = nullptr;
    SceGxmVertexProgram* vprog = nullptr;
    SceGxmFragmentProgram* fprog = nullptr;
    Vertex* quad = nullptr;
    std::uint16_t* idx = nullptr;
    SceGxmTexture texture{};
    std::uint8_t* tex_mem = nullptr;
    int tex_w = 0, tex_h = 0;
    int front = 0, back = 1;
};
Gxm g;
std::atomic<bool> g_run{false};
std::thread g_thread;

// the newest movie picture (strips), from the game thread
std::mutex g_pic_mutex;
std::vector<std::uint8_t> g_pic;
int g_pic_mbw = 0, g_pic_mbh = 0;
std::uint64_t g_pic_seq = 0;

bool setup(std::string& why) {
    SceGxmInitializeParams ip{};
    ip.displayQueueMaxPendingCount = kBufs - 1;
    ip.displayQueueCallback = display_callback;
    ip.displayQueueCallbackDataSize = sizeof(DisplayData);
    ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    if (int r = sceGxmInitialize(&ip); r < 0) { why = "sceGxmInitialize " + std::to_string(r); return false; }
    const unsigned R = SCE_GXM_MEMORY_ATTRIB_READ, RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
    void* vdm = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, R, g.vdm);
    void* vring = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, R, g.vring);
    void* fring = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, R, g.fring);
    void* fusse = usse_alloc(false, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, &g.fusse_off, g.fusse);
    if (!vdm || !vring || !fring || !fusse) { why = "ring buffers"; return false; }
    g.host_mem = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    SceGxmContextParams cp{};
    cp.hostMem = g.host_mem;
    cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem = vdm;
    cp.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem = vring;
    cp.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem = fring;
    cp.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferMem = fusse;
    cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferOffset = g.fusse_off;
    if (int r = sceGxmCreateContext(&cp, &g.ctx); r < 0) { why = "sceGxmCreateContext " + std::to_string(r); return false; }
    SceGxmRenderTargetParams rp{};
    rp.width = kW;
    rp.height = kH;
    rp.scenesPerFrame = 1;
    rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    rp.driverMemBlock = -1;
    if (int r = sceGxmCreateRenderTarget(&rp, &g.rt); r < 0) { why = "sceGxmCreateRenderTarget " + std::to_string(r); return false; }
    for (int i = 0; i < kBufs; ++i) {
        g.fb[i] = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * kStride * kH, RW, g.bufs[i]);
        if (!g.fb[i]) { why = "display buffers"; return false; }
        std::memset(g.fb[i], 0, 4u * kStride * kH);
        sceGxmColorSurfaceInit(&g.surf[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kW, kH, kStride, g.fb[i]);
        sceGxmSyncObjectCreate(&g.sync[i]);
    }
    const unsigned dw = align_up(kW, SCE_GXM_TILE_SIZEX), dh = align_up(kH, SCE_GXM_TILE_SIZEY);
    void* depth = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * dw * dh, RW, g.depth);
    if (!depth) { why = "depth buffer"; return false; }
    sceGxmDepthStencilSurfaceInit(&g.ds, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, depth, nullptr);
    constexpr unsigned kPatcher = 64u * 1024u;
    void* pbuf = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kPatcher, RW, g.pbuf);
    void* pv = usse_alloc(true, kPatcher, &g.pvusse_off, g.pvusse);
    void* pf = usse_alloc(false, kPatcher, &g.pfusse_off, g.pfusse);
    if (!pbuf || !pv || !pf) { why = "shader patcher memory"; return false; }
    SceGxmShaderPatcherParams pp{};
    pp.hostAllocCallback = patcher_alloc;
    pp.hostFreeCallback = patcher_free;
    pp.bufferMem = pbuf;
    pp.bufferMemSize = kPatcher;
    pp.vertexUsseMem = pv;
    pp.vertexUsseMemSize = kPatcher;
    pp.vertexUsseOffset = g.pvusse_off;
    pp.fragmentUsseMem = pf;
    pp.fragmentUsseMemSize = kPatcher;
    pp.fragmentUsseOffset = g.pfusse_off;
    if (int r = sceGxmShaderPatcherCreate(&pp, &g.patcher); r < 0) { why = "sceGxmShaderPatcherCreate " + std::to_string(r); return false; }

    // the shaders, compiled now
    const SceUID mod = sceKernelLoadStartModule("ur0:data/external/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr);
    if (mod < 0) { why = "libshacccg.suprx not loaded (" + std::to_string(mod) + ")"; return false; }
    sceShaccCgSetDefaultAllocator(std::malloc, std::free);
    SceGxmProgram* vp = compile(kVertexSrc, true);
    SceGxmProgram* fp = compile(kFragmentSrc, false);
    if (!vp || !fp) { why = "shader compile"; return false; }
    sceGxmShaderPatcherRegisterProgram(g.patcher, vp, &g.vid);
    sceGxmShaderPatcherRegisterProgram(g.patcher, fp, &g.fid);
    const SceGxmProgramParameter* pos = sceGxmProgramFindParameterByName(vp, "aPosition");
    const SceGxmProgramParameter* uv = sceGxmProgramFindParameterByName(vp, "aTexcoord");
    if (!pos || !uv) { why = "vertex shader parameters"; return false; }
    SceGxmVertexAttribute va[2]{};
    va[0].streamIndex = 0;
    va[0].offset = 0;
    va[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    va[0].componentCount = 2;
    va[0].regIndex = sceGxmProgramParameterGetResourceIndex(pos);
    va[1].streamIndex = 0;
    va[1].offset = 8;
    va[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    va[1].componentCount = 2;
    va[1].regIndex = sceGxmProgramParameterGetResourceIndex(uv);
    SceGxmVertexStream vs{};
    vs.stride = sizeof(Vertex);
    vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    if (int r = sceGxmShaderPatcherCreateVertexProgram(g.patcher, g.vid, va, 2, &vs, 1, &g.vprog); r < 0) { why = "vertex program " + std::to_string(r); return false; }
    if (int r = sceGxmShaderPatcherCreateFragmentProgram(g.patcher, g.fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE,
                                                         nullptr, vp, &g.fprog); r < 0) { why = "fragment program " + std::to_string(r); return false; }
    // the quad: four corners and four indices
    void* vb = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, R, g.verts);
    if (!vb) { why = "vertex buffer"; return false; }
    g.quad = static_cast<Vertex*>(vb);
    g.idx = reinterpret_cast<std::uint16_t*>(static_cast<std::uint8_t*>(vb) + 1024);
    g.quad[0] = {-1.f, 1.f, 0.f, 0.f};
    g.quad[1] = {1.f, 1.f, 1.f, 0.f};
    g.quad[2] = {-1.f, -1.f, 0.f, 1.f};
    g.quad[3] = {1.f, -1.f, 1.f, 1.f};
    for (int i = 0; i < 4; ++i) g.idx[i] = static_cast<std::uint16_t>(i);
    return true;
}

// a texture of w x h (linear RGBA), made or remade when the picture's size changes
bool texture_for(int w, int h) {
    if (g.tex_mem && g.tex_w == w && g.tex_h == h) return true;
    if (g.tex_mem) {
        sceGxmFinish(g.ctx);
        sceGxmUnmapMemory(g.tex.base);
        sceKernelFreeMemBlock(g.tex.uid);
        g.tex = Block{};
        g.tex_mem = nullptr;
    }
    const unsigned stride = align_up(static_cast<unsigned>(w), 8u);
    g.tex_mem = static_cast<std::uint8_t*>(gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * stride * static_cast<unsigned>(h),
                                                     SCE_GXM_MEMORY_ATTRIB_READ, g.tex));
    if (!g.tex_mem) return false;
    std::memset(g.tex_mem, 0, 4u * stride * static_cast<unsigned>(h));
    sceGxmTextureInitLinear(&g.texture, g.tex_mem, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, static_cast<unsigned>(w), static_cast<unsigned>(h), 0);
    sceGxmTextureSetMinFilter(&g.texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&g.texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    g.tex_w = w;
    g.tex_h = h;
    return true;
}

// the strips (16x16 RGBA macroblocks, column by column: block k = column k / mbh, row k % mbh) into the texture;
// alpha forced opaque (the IPU's 0x80 is the PS2's half-alpha scale)
void untile(const std::vector<std::uint8_t>& s, int mbw, int mbh) {
    const int w = mbw * 16, h = mbh * 16;
    if (!texture_for(w, h)) return;
    sceGxmFinish(g.ctx);   // the GPU is done with the texture
    const unsigned stride = align_up(static_cast<unsigned>(w), 8u);
    const std::size_t blocks = s.size() / 1024u;
    for (std::size_t k = 0; k < blocks; ++k) {
        const int c = static_cast<int>(k) / mbh, r = static_cast<int>(k) % mbh;
        const std::uint8_t* src = s.data() + k * 1024u;
        for (int y = 0; y < 16; ++y) {
            std::uint32_t* d = reinterpret_cast<std::uint32_t*>(g.tex_mem) + (static_cast<unsigned>(r * 16 + y) * stride + static_cast<unsigned>(c * 16));
            const std::uint32_t* p = reinterpret_cast<const std::uint32_t*>(src + y * 64);
            for (int x = 0; x < 16; ++x) d[x] = p[x] | 0xFF000000u;
        }
    }
}

void frame() {
    sceGxmBeginScene(g.ctx, 0, g.rt, nullptr, nullptr, g.sync[g.back], &g.surf[g.back], &g.ds);
    if (g.tex_mem) {
        sceGxmSetVertexProgram(g.ctx, g.vprog);
        sceGxmSetFragmentProgram(g.ctx, g.fprog);
        sceGxmSetFragmentTexture(g.ctx, 0, &g.texture);
        sceGxmSetVertexStream(g.ctx, 0, g.quad);
        sceGxmDraw(g.ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, g.idx, 4);
    }
    sceGxmEndScene(g.ctx, nullptr, nullptr);
    sceGxmPadHeartbeat(&g.surf[g.back], g.sync[g.back]);
    DisplayData dd{g.fb[g.back]};
    sceGxmDisplayQueueAddEntry(g.sync[g.front], g.sync[g.back], &dd);
    g.front = g.back;
    g.back = (g.back + 1) % kBufs;
}

void render_main() {
    std::uint64_t shown = 0;
    std::vector<std::uint8_t> pic;
    int mbw = 0, mbh = 0;
    while (g_run.load()) {
        bool fresh = false;
        {
            std::lock_guard<std::mutex> l(g_pic_mutex);
            if (g_pic_seq != shown) {
                pic.swap(g_pic);
                mbw = g_pic_mbw;
                mbh = g_pic_mbh;
                shown = g_pic_seq;
                fresh = true;
            }
        }
        if (fresh && mbw > 0 && mbh > 0) untile(pic, mbw, mbh);
        frame();   // paced by the display queue (one VBlank a frame)
    }
    sceGxmFinish(g.ctx);
    sceGxmDisplayQueueFinish();
}

}  // namespace

// platform_movie.cpp's write_picture hands each picture over (game thread): the strips copied, the render thread shows
// the newest
extern "C" void b3vita_movie_picture(const std::uint8_t* strips, std::uint32_t bytes, int mbw, int mbh) {
    if (!g_run.load()) return;
    std::lock_guard<std::mutex> l(g_pic_mutex);
    g_pic.assign(strips, strips + bytes);
    g_pic_mbw = mbw;
    g_pic_mbh = mbh;
    ++g_pic_seq;
}

namespace b3vita::gxm {

bool start() {
    std::string why;
    if (!setup(why)) {
        std::printf("[gxm] no picture: %s\n", why.c_str());
        std::fflush(stdout);
        return false;
    }
    g_run = true;
    g_thread = std::thread(render_main);
    std::printf("[gxm] on: %dx%d, shaders compiled at run time (%s)\n", kW, kH, sceShaccCgGetVersionString());
    std::fflush(stdout);
    return true;
}

void stop() {
    if (!g_run.exchange(false)) return;
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace b3vita::gxm
