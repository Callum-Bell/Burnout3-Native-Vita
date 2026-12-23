// b3gfx::Device on GXM: the Vita backend of the native renderer, modelled on the PC backend (b3gfx_sdl.cpp).
// The scene is an RGBA8 960x544 surface in GS units (as the PS2's 8-bit buffer); every call comes from the render thread.
#include "b3gfx/b3gfx.h"
#include "b3gfx/upload_jobs.h"
#include "b3gfx/perf.h"
#include "b3gfx/batch.h"
#include "b3gfx/rmark.h"

#include "b3gfx_dynbuf.h"
#include "b3live/longframe.h"
#include "b3live/audio_scene.h"
#include "b3live/fx_vb.h"
#include "b3live/fx_trim.h"
#include "b3live/substamp.h"
#include "b3live/longflip.h"
#include "b3live/playlog.h"     // B3VITA_PLAYLOG (b3gfx_gxm_playlog.inc)
#include "b3live/route_hint.h"  // (the play log's route name)
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/dmac.h>   // sceDmacMemcpy
#include <malloc.h>                // memalign, mallinfo
#ifndef B3_VITA_HEAP_MB
#define B3_VITA_HEAP_MB 224          // (vita_main.cpp's newlib heap; the build sets it)
#endif
#include <psp2/shacccg.h>

#include <algorithm>
#include <array>
#include <numeric>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <list>
#include <cstddef>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <tuple>
#include <memory>
#include <string>
#include <thread>
#include <functional>
#include <vector>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "b3gfx_gxm_shaders.h"
#include "vita_startup_check.h"   // draw_shader_wait (b3gfx_gxm_warm.inc)

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "b3host/host.h"
#include "b3host/movie_image.h"
#include "fast_load.h"

extern "C" std::uint64_t b3vita_vblank();   // the game's VBlank count (vita_main.cpp)
extern "C" void b3vita_thread_label(const char* label);   // the thread's name in the meter's map (vita_main.cpp)

namespace b3gfx {

#include "../../src/b3gfx/b3gfx_math.inc"

namespace {

constexpr int kW = 960, kH = 544, kStride = 960, kMaxBufs = 4;   // triple buffered by default (up to 4: nbufs_)
std::uint64_t now_ns() { return std::uint64_t(sceKernelGetProcessTimeWide()) * 1000u; }
constexpr unsigned align_up(unsigned v, unsigned a) { return (v + a - 1) & ~(a - 1); }

// ---- memory ----------------------------------------------------------------------------------------------------
// tag = who asked (kGpuTag*), where = 1 CDRAM, 2 the phycont arena, 3 user memory (0: none)
struct Block { SceUID uid = -1; void* base = nullptr; unsigned size = 0; bool phy = false; std::uint8_t tag = 0, where = 0; };

// Memory census (B3VITA_MEM_CENSUS): GPU blocks by tag and location; atomics, as blocks are made on several threads.
// B3VITA_MEM_FLOOR_MB: a user-memory block that would leave less than the floor free is refused like a system refusal.
enum GpuTagId : std::uint8_t {
    kGpuTagMisc = 0, kGpuTagPool, kGpuTagDisplay, kGpuTagScene, kGpuTagDepth, kGpuTagRings, kGpuTagPatcher, kGpuTagUsse, kGpuTagOffscreen,
    kGpuTagLow3d, kGpuTagStencil, kGpuTagReproj, kGpuTagInst, kGpuTagCar, kGpuTagUarena, kGpuTagCarpal, kGpuTagPre, kGpuTagZoomblur,
    kGpuTagTiled, kGpuTagRtdrv, kGpuTagCount
};
const char* const kGpuTagName[kGpuTagCount] = {"misc", "pool", "display", "scene", "depth", "rings", "patcher", "usse", "offscreen",
                                               "low3d", "stencil", "reproj", "inst", "car", "uarena", "carpal", "pre", "zoomblur",
                                               "tiled", "rtdrv"};
thread_local std::uint8_t t_gpu_tag = kGpuTagMisc;
struct GpuTag {
    std::uint8_t prev;
    explicit GpuTag(std::uint8_t t) : prev(t_gpu_tag) { t_gpu_tag = t; }
    ~GpuTag() { t_gpu_tag = prev; }
    GpuTag(const GpuTag&) = delete;
    GpuTag& operator=(const GpuTag&) = delete;
};
std::atomic<unsigned> g_gpu_kb[kGpuTagCount][4];      // [tag][where]: live KB
std::atomic<unsigned> g_gpu_n[kGpuTagCount][4];       // [tag][where]: live blocks
std::atomic<unsigned> g_gpu_floor_refused[kGpuTagCount];   // the floor's refusals, by tag
std::atomic<unsigned long long> g_gpu_floor_kb{0};
void gpu_count(Block& b, int where) {
    b.tag = t_gpu_tag < kGpuTagCount ? t_gpu_tag : std::uint8_t(kGpuTagMisc);
    b.where = std::uint8_t(where);
    g_gpu_kb[b.tag][where].fetch_add(b.size >> 10, std::memory_order_relaxed);
    g_gpu_n[b.tag][where].fetch_add(1, std::memory_order_relaxed);
}
void gpu_uncount(const Block& b) {
    if (b.where == 0 || b.where > 3 || b.tag >= kGpuTagCount) return;
    g_gpu_kb[b.tag][b.where].fetch_sub(b.size >> 10, std::memory_order_relaxed);
    g_gpu_n[b.tag][b.where].fetch_sub(1, std::memory_order_relaxed);
}
}  // namespace
}  // namespace b3gfx
extern "C" int b3vita_mem_room(unsigned bytes) __attribute__((weak));   // 0 = under the floor
extern "C" int b3vita_mem_low() __attribute__((weak));                 // the low-memory state
// newlib's heap walked under its lock (out[0..7]: arena, in use, free inside, free chunks, top, largest free chunk,
// headroom, chunks walked); 0: no walk
extern "C" int b3vita_heap_frag(unsigned long long* out) __attribute__((weak));
extern "C" int b3vita_heap_low() __attribute__((weak));   // B3VITA_HEAP_FLOOR_MB's heap-low state
extern "C" int b3vita_clock_set(int which, int def, int* asked) __attribute__((weak));
extern "C" void b3vita_boot_t(const char* what) __attribute__((weak));
// Shots asked for at run time from any thread (b3vita_shot_request below)
static std::atomic<unsigned> g_shot_request{0};
namespace b3gfx {
namespace {
bool user_room(unsigned bytes) {   // the floor's verdict for a user-memory block
    if (!b3vita_mem_room || b3vita_mem_room(bytes)) return true;
    const std::uint8_t tag = t_gpu_tag < kGpuTagCount ? t_gpu_tag : std::uint8_t(kGpuTagMisc);
    const unsigned k = g_gpu_floor_refused[tag].fetch_add(1, std::memory_order_relaxed) + 1;
    const unsigned long long kb = g_gpu_floor_kb.fetch_add(bytes >> 10, std::memory_order_relaxed) + (bytes >> 10);
    if (k <= 4 || k % 256 == 0)
        std::printf("[b3gfx] MEM-1 floor (B3VITA_MEM_FLOOR_MB): a %u KB GPU block for %s refused in user memory (%u refused for it, "
                    "%llu KB in all): not made, as when the system refuses one\n", bytes >> 10, kGpuTagName[tag], k, kb);
    return false;
}

// B3VITA_GPU_PHYCONT (default 1): the GPU's uncached main-memory blocks come from one physically contiguous block
// (first fit in 4 KB pages); what does not fit takes user memory. B3VITA_GPU_PHYCONT_MB sets its size.
class PhyArena {
public:
    bool alloc(unsigned size, Block& b) {
        std::lock_guard<std::mutex> l(mu_);
        if (!start()) return false;
        size = align_up(size, kPage);
        for (int i = 0; i < nfree_; ++i) {
            if (free_[i].size < size) continue;
            const unsigned off = free_[i].off;
            free_[i].off += size;
            free_[i].size -= size;
            if (!free_[i].size) {
                for (int j = i; j + 1 < nfree_; ++j) free_[j] = free_[j + 1];
                --nfree_;
            }
            b.uid = uid_;
            b.base = base_ + off;
            b.size = size;
            b.phy = true;
            used_ += size;
            peak_ = std::max(peak_, used_);
            ++blocks_;
            return true;
        }
        if (refused_++ % 64 == 0)
            std::printf("[b3gfx] PL-1 GPU phycont arena: %u KB asked, no room (%u of %u KB used in %u blocks, %d free ranges; %u refused): user "
                        "memory\n", size >> 10, used_ >> 10, size_ >> 10, blocks_, nfree_, refused_);
        return false;
    }
    void release(Block& b) {
        std::lock_guard<std::mutex> l(mu_);
        const unsigned off = unsigned(static_cast<std::uint8_t*>(b.base) - base_), size = b.size;
        int i = 0;
        while (i < nfree_ && free_[i].off < off) ++i;
        const bool join_prev = i > 0 && free_[i - 1].off + free_[i - 1].size == off;
        const bool join_next = i < nfree_ && off + size == free_[i].off;
        if (join_prev && join_next) {
            free_[i - 1].size += size + free_[i].size;
            for (int j = i; j + 1 < nfree_; ++j) free_[j] = free_[j + 1];
            --nfree_;
        } else if (join_prev) free_[i - 1].size += size;
        else if (join_next) {
            free_[i].off = off;
            free_[i].size += size;
        } else if (nfree_ < kMaxFree) {
            for (int j = nfree_; j > i; --j) free_[j] = free_[j - 1];
            free_[i] = Free{off, size};
            ++nfree_;
        } else ++lost_;   // (the list full: the pages stay taken)
        used_ -= size;
        --blocks_;
        b = Block{};
    }
    void stats(unsigned* used_kb, unsigned* peak_kb, unsigned* size_kb) {
        std::lock_guard<std::mutex> l(mu_);
        if (used_kb) *used_kb = used_ >> 10;
        if (peak_kb) *peak_kb = peak_ >> 10;
        if (size_kb) *size_kb = size_ >> 10;
    }
    void free_ranges(unsigned* largest_kb, int* ranges, unsigned* refused) {   // MEM-1: the census
        std::lock_guard<std::mutex> l(mu_);
        unsigned m = 0;
        for (int i = 0; i < nfree_; ++i) m = std::max(m, free_[i].size);
        *largest_kb = m >> 10;
        *ranges = nfree_;
        *refused = refused_;
    }

private:
    static constexpr unsigned kPage = 4096;
    static constexpr int kMaxFree = 512;
    struct Free { unsigned off, size; };
    bool start() {   // (under mu_) the block made and mapped on first use; false: off or refused
        if (state_) return state_ > 0;
        state_ = -1;
        const char* e = std::getenv("B3VITA_GPU_PHYCONT");
        if (e && *e == '0') {
            std::printf("[b3gfx] PL-1 GPU phycont arena: off (B3VITA_GPU_PHYCONT=0): the uncached GPU blocks in user memory as before\n");
            return false;
        }
        SceKernelFreeMemorySizeInfo fm{};
        fm.size = sizeof fm;
        const int free_phy = sceKernelGetFreeMemorySize(&fm) >= 0 ? fm.size_phycont : 0;
        unsigned mb = free_phy > (2 << 20) ? unsigned(free_phy >> 20) - 1u : 0u;
        if (const char* m = std::getenv("B3VITA_GPU_PHYCONT_MB"); m && *m) mb = unsigned(std::clamp(std::atoi(m), 0, 64));
        const SceUID uid = mb ? sceKernelAllocMemBlock("b3gfx_phy", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, mb << 20, nullptr) : -1;
        void* base = nullptr;
        if (uid < 0 || sceKernelGetMemBlockBase(uid, &base) < 0 || !base ||
            sceGxmMapMemory(base, mb << 20, static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) {
            if (uid >= 0) sceKernelFreeMemBlock(uid);
            std::printf("[b3gfx] PL-1 GPU phycont arena: %u MB refused (0x%08X; phycont free %d KB): user memory as before\n", mb, unsigned(uid),
                        free_phy >> 10);
            return false;
        }
        uid_ = uid;
        base_ = static_cast<std::uint8_t*>(base);
        size_ = mb << 20;
        free_[0] = Free{0, size_};
        nfree_ = 1;
        state_ = 1;
        std::printf("[b3gfx] PL-1 GPU phycont arena (B3VITA_GPU_PHYCONT): %u MB of the physically contiguous pool (%d KB free) for the "
                    "uncached GPU blocks; user memory past it\n", mb, free_phy >> 10);
        return true;
    }
    std::mutex mu_;
    int state_ = 0;   // 0 not tried, 1 on, -1 off
    SceUID uid_ = -1;
    std::uint8_t* base_ = nullptr;
    unsigned size_ = 0, used_ = 0, peak_ = 0, blocks_ = 0, refused_ = 0, lost_ = 0;
    Free free_[kMaxFree];
    int nfree_ = 0;
};
PhyArena& phy_arena() {
    static PhyArena a;
    return a;
}

bool gpu_block(SceKernelMemBlockType type, unsigned size, unsigned attribs, Block& b) {
    if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE && phy_arena().alloc(align_up(size, 4u * 1024u), b)) {
        gpu_count(b, 2);
        return true;
    }
    const bool cdram = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW;
    size = align_up(size, cdram ? 256u * 1024u : 4u * 1024u);
    if (!cdram && !user_room(size)) return false;
    b.uid = sceKernelAllocMemBlock("b3gfx", type, size, nullptr);
    if (b.uid < 0) return false;
    sceKernelGetMemBlockBase(b.uid, &b.base);
    if (sceGxmMapMemory(b.base, size, static_cast<SceGxmMemoryAttribFlags>(attribs)) < 0) {
        sceKernelFreeMemBlock(b.uid);
        b = Block{};
        return false;
    }
    b.size = size;
    gpu_count(b, cdram ? 1 : 3);
    return true;
}
void gpu_free(Block& b) {
    if (b.uid < 0) return;
    gpu_uncount(b);
    if (b.phy) {
        phy_arena().release(b);
        return;
    }
    sceGxmUnmapMemory(b.base);
    sceKernelFreeMemBlock(b.uid);
    b = Block{};
}
bool usse_block(bool vertex, unsigned size, unsigned* offset, Block& b) {
    size = align_up(size, 4096u);
    if (!user_room(size)) return false;
    b.uid = sceKernelAllocMemBlock("b3gfx_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, nullptr);
    if (b.uid < 0) return false;
    sceKernelGetMemBlockBase(b.uid, &b.base);
    const int r = vertex ? sceGxmMapVertexUsseMemory(b.base, size, offset) : sceGxmMapFragmentUsseMemory(b.base, size, offset);
    if (r < 0) {
        sceKernelFreeMemBlock(b.uid);
        b = Block{};
        return false;
    }
    b.size = size;
    {
        GpuTag gt(kGpuTagUsse);
        gpu_count(b, 3);
    }
    return true;
}

// The resources' memory: bump allocation in blocks (CDRAM first, then main memory), released all at once by
// clear_resources (on a track load). B3VITA_MEM_POOL_FIT (default 1): reuse earlier blocks' ends, shrink new blocks
// to fit (CDRAM, phycont arena, then user memory), and refuse a recently refused size at once for the next 64 requests.
struct PoolStat {   // for the census (relaxed atomics: written on the render thread, read by the meter)
    std::atomic<unsigned long long> used{0};   // bytes handed out (with their alignment) since the last release
    std::atomic<unsigned> tail_hits{0}, cdram_small{0}, phy_blocks{0}, user_blocks{0}, refused{0}, skipped{0}, releases{0};
    std::atomic<unsigned long long> tail_bytes{0};
};
PoolStat g_pool_stat;
bool pool_fit_on() {
    static const bool on = [] { const char* e = std::getenv("B3VITA_MEM_POOL_FIT"); return !(e && *e == '0'); }();
    return on;
}
class Pool {
public:
    void* alloc(unsigned bytes, unsigned align = 16) {
        bytes = align_up(bytes ? bytes : 16u, 16u);
        if (!blocks_.empty()) {
            const unsigned off = align_up(used_, align);
            if (off + bytes <= blocks_.back().size) {
                g_pool_stat.used.fetch_add(off + bytes - used_, std::memory_order_relaxed);
                used_ = off + bytes;
                ends_.back() = used_;
                return static_cast<std::uint8_t*>(blocks_.back().base) + off;
            }
        }
        if (pool_fit_on()) return alloc_fit(bytes, align);
        Block b;
        const unsigned want = std::max(bytes, kChunk);
        GpuTag gt(kGpuTagPool);
        const bool ok = (cdram_used_ + want <= kCdramBudget &&
                         gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, want, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, b)) ||
                        gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, want, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, b);
        if (!ok) return nullptr;
        if (b.size >= kChunk && cdram_used_ + b.size <= kCdramBudget) cdram_used_ += b.size;
        push(b, bytes);
        return b.base;
    }
    // Device::reserve_pool (B3VITA_POOL_RESERVE_MB): make `bytes` free in one place, opening a new block if needed.
    // 1: had room, 2: a block opened, 0: refused
    int reserve(unsigned bytes) {
        bytes = align_up(bytes ? bytes : 16u, 16u);
        if (!blocks_.empty() && align_up(used_, 16u) + bytes <= blocks_.back().size) return 1;
        for (std::size_t i = 0; i + 1 < blocks_.size(); ++i)
            if (align_up(ends_[i], 16u) + bytes <= blocks_[i].size) return 1;
        if (!pool_fit_on()) return 0;
        const std::size_t n0 = blocks_.size();
        if (!alloc_fit(bytes, 16)) return 0;
        if (blocks_.size() == n0) return 1;   // (not reached: no end had room above)
        g_pool_stat.used.fetch_sub(used_, std::memory_order_relaxed);   // the new block wholly free again
        used_ = 0;
        ends_.back() = 0;
        return 2;
    }
    void release() {
        for (Block& b : blocks_) gpu_free(b);
        blocks_.clear();
        ends_.clear();
        used_ = 0;
        cdram_used_ = 0;
        skip_left_ = 0;
        g_pool_stat.used.store(0, std::memory_order_relaxed);
        g_pool_stat.releases.fetch_add(1, std::memory_order_relaxed);
    }
    std::size_t bytes() const {
        std::size_t n = 0;
        for (const Block& b : blocks_) n += b.size;
        return n;
    }
    // The blocks' bytes by location (Block::where: 1 CDRAM, 2 the phycont arena, 3 user memory)
    std::size_t bytes_where(int w) const {
        std::size_t n = 0;
        for (const Block& b : blocks_) n += int(b.where) == w ? b.size : 0;
        return n;
    }
    // Where the block holding `p` lives (Block::where; 0 not in the pool)
    int where_of(const void* p) const {
        const std::uint8_t* q = static_cast<const std::uint8_t*>(p);
        for (const Block& b : blocks_) {
            const std::uint8_t* s = static_cast<const std::uint8_t*>(b.base);
            if (q >= s && q < s + b.size) return b.where <= 3 ? int(b.where) : 0;
        }
        return 0;
    }

private:
    static constexpr unsigned kChunk = 8u << 20;
    static constexpr unsigned kCdramBudget = 96u << 20;   // of the 128 MB (display, scene, depth and rings take ~10)
    static constexpr unsigned kRW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
    std::vector<Block> blocks_;
    std::vector<unsigned> ends_;   // each block's bytes used (the newest's = used_)
    unsigned used_ = 0, cdram_used_ = 0;
    unsigned skip_need_ = 0, skip_left_ = 0;   // a refused size and the requests still refused at once
    void push(const Block& b, unsigned bytes) {
        blocks_.push_back(b);
        ends_.push_back(bytes);
        used_ = bytes;
        g_pool_stat.used.fetch_add(bytes, std::memory_order_relaxed);
    }
    void* alloc_fit(unsigned bytes, unsigned align) {   // B3VITA_MEM_POOL_FIT: see the class comment
        for (std::size_t i = 0; i + 1 < blocks_.size(); ++i) {   // (1) an earlier block's end (the newest was tried)
            const unsigned off = align_up(ends_[i], align);
            if (off + bytes <= blocks_[i].size) {
                g_pool_stat.used.fetch_add(off + bytes - ends_[i], std::memory_order_relaxed);
                g_pool_stat.tail_hits.fetch_add(1, std::memory_order_relaxed);
                g_pool_stat.tail_bytes.fetch_add(bytes, std::memory_order_relaxed);
                ends_[i] = off + bytes;
                return static_cast<std::uint8_t*>(blocks_[i].base) + off;
            }
        }
        if (skip_left_ > 0 && bytes >= skip_need_) {   // (3)
            --skip_left_;
            g_pool_stat.skipped.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        GpuTag gt(kGpuTagPool);
        Block b;
        bool ok = false;
        const unsigned need_cd = align_up(bytes, 256u * 1024u);
        for (unsigned want = std::max(need_cd, kChunk);; want = std::max(need_cd, align_up(want / 2, 256u * 1024u))) {   // (2) CDRAM
            if (cdram_used_ + want <= kCdramBudget && gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, want, kRW, b)) {
                ok = true;
                cdram_used_ += b.size;   // (4)
                if (b.size < kChunk) g_pool_stat.cdram_small.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (want <= need_cd) break;
        }
        const unsigned need_mm = align_up(std::max(bytes, 1u << 20), 4096u);
        for (unsigned want = std::max(need_mm, kChunk); !ok; want = std::max(need_mm, align_up(want / 2, 4096u))) {   // the phycont arena
            if (phy_arena().alloc(want, b)) {
                gpu_count(b, 2);
                ok = true;
                g_pool_stat.phy_blocks.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (want <= need_mm) break;
        }
        if (!ok && user_block(need_mm, b)) {   // user memory, the smallest block (under the floor: refused)
            ok = true;
            g_pool_stat.user_blocks.fetch_add(1, std::memory_order_relaxed);
        }
        if (!ok) {
            skip_need_ = bytes;
            skip_left_ = 64;
            const unsigned k = g_pool_stat.refused.fetch_add(1, std::memory_order_relaxed) + 1;
            if (k <= 4 || k % 64 == 0)
                std::printf("[b3gfx] MEM-1 pool (B3VITA_MEM_POOL_FIT): %u KB refused everywhere (CDRAM, the phycont arena, user memory; %u "
                            "refused so far): not made; the next 64 of this size or more refused at once\n", bytes >> 10, k);
            return nullptr;
        }
        push(b, bytes);
        return b.base;
    }
    static bool user_block(unsigned size, Block& b) {   // gpu_block's user-memory half (no phycont arena: tried above)
        if (!user_room(size)) return false;
        b.uid = sceKernelAllocMemBlock("b3gfx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, nullptr);
        if (b.uid < 0) return false;
        sceKernelGetMemBlockBase(b.uid, &b.base);
        if (sceGxmMapMemory(b.base, size, static_cast<SceGxmMemoryAttribFlags>(kRW)) < 0) {
            sceKernelFreeMemBlock(b.uid);
            b = Block{};
            return false;
        }
        b.size = size;
        gpu_count(b, 3);
        return true;
    }
};

// ---- the run-time shader compiler -----------------------------------------------------------------------------
const char* g_source = nullptr;
SceShaccCgSourceFile g_file{};
SceShaccCgSourceFile* open_file(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*, const char**) {
    g_file.fileName = name;
    g_file.text = g_source;
    g_file.size = static_cast<SceUInt32>(std::strlen(g_source));
    return &g_file;
}
// Compiled programs cached at ux0:data/burnout3/shadercache/<name>_<hash>.gxp (FNV-1a 64 over compiler version,
// profile, options and source). A file failing sceGxmProgramCheck is recompiled. B3VITA_GXM_CACHE=0: no cache.
const bool g_cache_on = [] { const char* e = std::getenv("B3VITA_GXM_CACHE"); return !(e && *e == '0'); }();
std::atomic<int> g_cache_hits{0}, g_cache_writes{0};
// B3VITA_SHADER_CACHE_DIR=<folder>: the cache and its variants.txt in another folder (bare name: under ux0:data/burnout3/)
const std::string& cache_dir() {
    static const std::string d = [] {
        const char* e = std::getenv("B3VITA_SHADER_CACHE_DIR");
        if (!e || !*e) return std::string("ux0:data/burnout3/shadercache");
        return std::strchr(e, ':') ? std::string(e) : std::string("ux0:data/burnout3/") + e;
    }();
    return d;
}
std::string cache_path(const char* name, const char* src, bool vertex) {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const char* p) { for (; *p; ++p) h = (h ^ std::uint8_t(*p)) * 1099511628211ULL; h = (h ^ 0xFFu) * 1099511628211ULL; };
    mix(sceShaccCgGetVersionString());
    mix(vertex ? "vp o3" : "fp o3");
    mix(src);
    char buf[320];
    std::snprintf(buf, sizeof buf, "%s/%s_%016llx.gxp", cache_dir().c_str(), name, static_cast<unsigned long long>(h));
    return buf;
}
// The first start's cache build (b3gfx_gxm_warm.inc wpe_first_build): 1 wanted (the game held at its first VBlank), 2 being
// made, 0 none / done. built.txt in the cache folder holds the id of the eboot whose build was finished.
std::atomic<int> g_first_build{0};
std::string g_first_build_id;   // (written before the threads start)
void first_build_mark() {
    sceIoMkdir("ux0:data/burnout3", 0777);
    sceIoMkdir(cache_dir().c_str(), 0777);
    if (std::FILE* f = std::fopen((cache_dir() + "/built.txt").c_str(), "w")) {
        std::fprintf(f, "%s\n", g_first_build_id.c_str());
        std::fclose(f);
    }
}
SceGxmProgram* cache_read(const std::string& path) {
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return nullptr;
    const SceOff n = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    SceGxmProgram* p = nullptr;
    if (n > 0 && n < (8 << 20)) {
        p = static_cast<SceGxmProgram*>(std::malloc(std::size_t(n)));
        if (p && (sceIoRead(fd, p, SceSize(n)) != int(n) || sceGxmProgramCheck(p) < 0 || sceGxmProgramGetSize(p) != unsigned(n))) {
            std::free(p);
            p = nullptr;
        }
    }
    sceIoClose(fd);
    return p;
}
void cache_write(const std::string& path, const SceGxmProgram* p) {
    sceIoMkdir("ux0:data/burnout3", 0777);
    sceIoMkdir(cache_dir().c_str(), 0777);
    const std::string tmp = path + ".tmp";
    const SceUID fd = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    const unsigned n = sceGxmProgramGetSize(p);
    const bool ok = sceIoWrite(fd, p, n) == int(n);
    sceIoClose(fd);
    sceIoRemove(path.c_str());
    if (ok && sceIoRename(tmp.c_str(), path.c_str()) >= 0) ++g_cache_writes;
    else sceIoRemove(tmp.c_str());
}
SceGxmProgram* compile_now(const char* name, const char* src, bool vertex);
// B3VITA_SHADER_FAILCACHE=1: a variant compile that failed on 2 starts is not tried again (<cache file>.fail counts);
// variant worker compiles only, never the base shaders
std::atomic<int> g_variant_thid{-1};   // the variant worker's thread (compile_worker)
std::atomic<int> g_fail_skips{0};
bool failcache_on() {   // (read at first use: after vita_main.cpp set the env)
    static const bool on = [] { const char* e = std::getenv("B3VITA_SHADER_FAILCACHE"); return e && *e == '1'; }();
    return on;
}
int fail_count(const std::string& path) {
    const SceUID fd = sceIoOpen((path + ".fail").c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    char b[16] = {};
    const int n = sceIoRead(fd, b, sizeof b - 1);
    sceIoClose(fd);
    return n > 0 ? std::max(0, std::atoi(b)) : 0;
}
void fail_note(const std::string& path, int count) {
    sceIoMkdir("ux0:data/burnout3", 0777);
    sceIoMkdir(cache_dir().c_str(), 0777);
    const SceUID fd = sceIoOpen((path + ".fail").c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    char b[16];
    const int n = std::snprintf(b, sizeof b, "%d\n", count);
    sceIoWrite(fd, b, SceSize(n));
    sceIoClose(fd);
}
// B3VITA_CARSHADER_FIX: one fatal internal error leaves libshacccg broken for the process, and car_f_18877923's folded
// k = 1.0 triggers it. 1: those variants read k = mode.y (1.0 exactly); 2: also adopt the SKYND vertex twins.
int carfix_level() {   // (read at first use: after vita_main.cpp set the env)
    static const int n = [] { const char* e = std::getenv("B3VITA_CARSHADER_FIX"); return e && *e >= '0' && *e <= '9' ? std::atoi(e) : 0; }();
    return n;
}
char g_fatal_first[48] = "";   // the first source this start that hit the compiler's fatal internal error
int g_fatal_after = 0;         // the fatal internal errors after it
SceGxmProgram* compile(const char* name, const char* src, bool vertex) {
    if (!g_cache_on) return compile_now(name, src, vertex);
    const std::string path = cache_path(name, src, vertex);
    if (SceGxmProgram* p = cache_read(path)) {
        ++g_cache_hits;
        return p;
    }
    const bool fc = failcache_on() && sceKernelGetThreadId() == g_variant_thid.load(std::memory_order_relaxed);
    const int failed = fc ? fail_count(path) : 0;
    if (failed >= 2) {
        ++g_fail_skips;
        std::printf("[b3gfx] shader %s: not compiled (it failed on %d earlier starts; BOOT-B B3VITA_SHADER_FAILCACHE 1)\n", name, failed);
        return nullptr;
    }
    SceGxmProgram* p = compile_now(name, src, vertex);
    if (p) cache_write(path, p);
    else if (fc) fail_note(path, failed + 1);
    return p;
}
SceGxmProgram* compile_now(const char* name, const char* src, bool vertex) {
    g_source = src;
    SceShaccCgCallbackList cb{};
    sceShaccCgInitializeCallbackList(&cb, SCE_SHACCCG_TRIVIAL);
    cb.openFile = open_file;
    SceShaccCgCompileOptions opt{};
    sceShaccCgInitializeCompileOptions(&opt);
    opt.mainSourceFile = name;
    opt.targetProfile = vertex ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opt.entryFunctionName = "main";
    opt.locale = SCE_SHACCCG_ENGLISH;
    opt.optimizationLevel = 3;
    const SceShaccCgCompileOutput* out = sceShaccCgCompileProgram(&opt, &cb, 0);
    if (!out) {
        std::printf("[b3gfx] shader %s: the compiler gave no output\n", name);
        return nullptr;
    }
    for (int i = 0; i < out->diagnosticCount; ++i) {
        std::printf("[b3gfx] shader %s: line %d: %s\n", name, out->diagnostics[i].location ? int(out->diagnostics[i].location->lineNumber) : 0,
                    out->diagnostics[i].message);
        if (out->diagnostics[i].message && std::strstr(out->diagnostics[i].message, "fatal internal error")) {   // CARSHADER (log only)
            if (!g_fatal_first[0]) {
                std::snprintf(g_fatal_first, sizeof g_fatal_first, "%s", name);
                std::printf("[b3gfx] CARSHADER: %s is this start's first fatal internal error in the compiler; every compile after it "
                            "fails the same way (the compiler stays broken for the process: shtest runs 2 / 3)\n", name);
            } else if (++g_fatal_after <= 64)
                std::printf("[b3gfx] CARSHADER: %s failed after %s's fatal internal error (%d so far): most likely that crash's aftermath, "
                            "not its own source\n", name, g_fatal_first, g_fatal_after);
        }
    }
    SceGxmProgram* p = nullptr;
    if (out->programData && out->programSize) {
        p = static_cast<SceGxmProgram*>(std::malloc(out->programSize));
        std::memcpy(p, out->programData, out->programSize);
        if (sceGxmProgramCheck(p) < 0) {
            std::printf("[b3gfx] shader %s: the program does not check\n", name);
            std::free(p);
            p = nullptr;
        }
    }
    sceShaccCgDestroyCompileOutput(out);
    std::fflush(stdout);
    return p;
}

// Display queue flips; the callback runs on GXM's display thread, one entry at a time. Each flip is stamped with its VBlank;
// B3VITA_FLIP_LOG writes one line a flip. B3VITA_GPU_HOLD=<n>: keep each frame on screen for at least n VBlanks.
struct FlipData {
    void* addr;
    std::uint64_t frame;       // draw_frame's frame number
    std::uint64_t submit_ns;   // when draw_frame queued it
    unsigned w, h, pitch;      // 960 x 544 (pitch 960), or 720 x 408 (pitch 768) scaled up by the display
    int old_buf;               // the display buffer this flip lets go of (its sync released after the callback)
    std::uint64_t target;      // the VBlank (vc64) the frame is due on, 0 none (display_target)
    int min_iv;                // VBlanks at least after the previous flip (display_target; 1: none)
};
// When each display buffer was last let go of: a present into it waits on the GPU (sceGxmBeginScene's sync object)
std::atomic<std::uint64_t> g_buf_free_ns[8];
std::atomic<bool> g_o5_refused{false};   // the display refused a 720 x 408 buffer (draw_frame stops using it)
struct FlipRec {
    std::uint64_t frame, submit_ns, flip_ns;
    unsigned vcount, interval, held;
    std::uint64_t vc64, target, ready_ns, flip_ns_live;   // the VBlank (64-bit), the one it was due on; clock_ns() times
};
constexpr unsigned kFlipRing = 1024;
FlipRec g_flip_ring[kFlipRing];
std::atomic<unsigned> g_flip_head{0};
std::atomic<int> g_hold{0};
std::atomic<int> g_front_hold{0};   // the front end's hold, VBlanks (Device::set_front_hold)
std::atomic<bool> g_cadence45{false};   // FRAME RATE 45 (Device::set_cadence45)
unsigned g_flip_ones = 0;   // flips in a row one VBlank after the flip before (display thread only)
std::atomic<std::uint64_t> g_flip_hist[5];   // intervals of 1, 2, 3, 4, 5+ VBlanks (since the start)
std::atomic<std::uint64_t> g_held_flips{0}, g_held_vblanks{0};
std::atomic<unsigned> g_flip_w1s_min{~0u};   // the fewest frames shown in any 60 VBlanks since the last flips line
unsigned g_last_flip = 0;   // (display thread only)
bool g_flipped = false;
std::atomic<std::uint64_t> g_frame_shown{0};   // the last frame the display callback showed (its GPU work done)
// Flips done and the first one's process time (us): the boot splash is freed only once GXM's own buffer is on screen
std::atomic<std::uint64_t> g_boot_flips{0};
std::atomic<std::uint64_t> g_boot_first_flip_us{0};
// The last frame whose present scene the GPU finished (scenes complete in order)
std::atomic<std::uint64_t> g_gpu_frame_done{0};
// When gpu_watch saw each frame's present scene done, keyed by frame number; flip_drain appends it as " gd <us>"
// (0: not stamped). Stored after the time (release) so the drain pairs it with its own frame.
std::atomic<std::uint64_t> g_gpu_done_fr[kFlipRing];
std::atomic<std::uint64_t> g_gpu_done_ns[kFlipRing];
// The display's VBlank count widened to 64 bits, the last flip's VBlank and time as a seqlocked pair, and target holds:
// a frame with a target is shown no earlier than that VBlank (the callback waits up to 8 VBlanks)
std::atomic<std::uint64_t> g_vc64{0};
std::uint64_t vc_now64() {
    const std::uint64_t raw = std::uint64_t(unsigned(sceDisplayGetVcount()));
    std::uint64_t last = g_vc64.load(std::memory_order_acquire);
    for (;;) {
        if (last == 0) {   // the first read: the count as it is
            if (g_vc64.compare_exchange_weak(last, raw ? raw : 1, std::memory_order_acq_rel)) return raw ? raw : 1;
            continue;
        }
        const std::uint64_t d = (raw - last) & 0xFFFFu;
        if (d >= 0x8000u) return last;   // another reader is already past this count (by a VBlank)
        if (d == 0) return last;
        if (g_vc64.compare_exchange_weak(last, last + d, std::memory_order_acq_rel)) return last + d;
    }
}
std::atomic<unsigned> g_lf_seq{0};
std::uint64_t g_lf_vc[2] = {}, g_lf_ns[2] = {};
std::atomic<std::uint64_t> g_target_held{0}, g_target_held_vb{0}, g_target_frames{0};
void last_flip_store(std::uint64_t vc, std::uint64_t ns) {   // (display thread only)
    const unsigned q = g_lf_seq.load(std::memory_order_relaxed) + 1;
    g_lf_vc[q & 1] = vc;
    g_lf_ns[q & 1] = ns;
    g_lf_seq.store(q, std::memory_order_release);
}
bool last_flip_load(std::uint64_t& vc, std::uint64_t& ns) {
    for (int k = 0; k < 8; ++k) {
        const unsigned q = g_lf_seq.load(std::memory_order_acquire);
        if (q == 0) return false;
        vc = g_lf_vc[q & 1];
        ns = g_lf_ns[q & 1];
        if (g_lf_seq.load(std::memory_order_acquire) == q) return true;
    }
    return false;
}

void display_callback(const void* data) {
    const FlipData& d = *static_cast<const FlipData*>(data);
    SceDisplayFrameBuf fb{};
    fb.size = sizeof fb;
    fb.base = d.addr;
    fb.pitch = d.pitch;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = d.w;
    fb.height = d.h;
    const std::uint64_t ready_ns = b3live::clock_ns();   // the display took the frame (its GPU work done)
    const int hold = std::max({g_hold.load(std::memory_order_relaxed), d.min_iv,
                               g_front_hold.load(std::memory_order_relaxed),   // (the frame's cadence; the front end's hold)
                               g_cadence45.load(std::memory_order_relaxed) && g_flip_ones >= 2 ? 2 : 0});
    unsigned held = 0;
    if (hold > 1 && g_flipped)   // the buffer set now goes on the screen at the next VBlank (vcount + 1)
        while (held < 8 && int(unsigned(sceDisplayGetVcount()) + 1u - g_last_flip) < hold) {
            sceDisplayWaitVblankStart();
            ++held;
        }
    if (d.target) {   // not before its VBlank (the buffer set now goes on the screen at vcount + 1)
        unsigned th = 0;
        while (th < 8 && vc_now64() + 1u < d.target) {
            sceDisplayWaitVblankStart();
            ++th;
        }
        g_target_frames.fetch_add(1, std::memory_order_relaxed);
        if (th) {
            g_target_held.fetch_add(1, std::memory_order_relaxed);
            g_target_held_vb.fetch_add(th, std::memory_order_relaxed);
        }
        held += th;
    }
    if (sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 && d.w != unsigned(kW)) g_o5_refused.store(true);
    sceDisplayWaitVblankStart();
    const std::uint64_t v64 = vc_now64();
    const std::uint64_t flip_live = b3live::clock_ns();
    last_flip_store(v64, flip_live);
    const unsigned v = unsigned(sceDisplayGetVcount());
    const unsigned interval = g_flipped ? v - g_last_flip : 0;
    if (g_flipped) g_flip_hist[std::min(interval, 5u) - (interval ? 1u : 0u)].fetch_add(1, std::memory_order_relaxed);
    if (g_flipped) {   // the frames shown in the last 60 VBlanks (a 1 s window), the 300-frame line's worst
        static unsigned w1_vc[64];
        static std::uint64_t w1_n = 0;
        w1_vc[w1_n++ & 63u] = v;
        unsigned n = 0;
        std::uint64_t k = w1_n;
        while (k > 0 && n < 64 && v - w1_vc[(k - 1) & 63u] < 60u) { ++n; --k; }
        if (k > 0 && n < 64) {   // (a flip 60+ VBlanks back is known: the 1 s span is whole)
            unsigned cur = g_flip_w1s_min.load(std::memory_order_relaxed);
            if (n < cur) g_flip_w1s_min.store(n, std::memory_order_relaxed);
        }
    }
    if (held) {
        g_held_flips.fetch_add(1, std::memory_order_relaxed);
        g_held_vblanks.fetch_add(held, std::memory_order_relaxed);
    }
    g_flip_ones = interval == 1 ? g_flip_ones + 1 : 0;
    g_last_flip = v;
    g_flipped = true;
    const unsigned h = g_flip_head.load(std::memory_order_relaxed);
    const std::uint64_t flip_ns = now_ns();
    g_flip_ring[h % kFlipRing] = FlipRec{d.frame, d.submit_ns, flip_ns, v, interval, held, v64, d.target, ready_ns, flip_live};
    g_flip_head.store(h + 1, std::memory_order_release);
    if (d.old_buf >= 0 && d.old_buf < 8) g_buf_free_ns[d.old_buf].store(flip_ns, std::memory_order_release);
    g_frame_shown.store(d.frame, std::memory_order_release);   // every scene up to this frame's present is done
    if (g_boot_flips.load(std::memory_order_relaxed) == 0)   // the display thread alone writes these
        g_boot_first_flip_us.store(std::uint64_t(sceKernelGetProcessTimeWide()), std::memory_order_relaxed);
    g_boot_flips.fetch_add(1, std::memory_order_release);
}

// ---- Movie images the GPU samples in place (B3NATIVE_MOVIE_ZEROCOPY, b3host/movie_image.h) --------------------------
// Sources (B3NATIVE_MOVIE_ZEROCOPY_SRC): "cdram" (default) / "phy" are uncached (a DSB publishes the picture); "heap" /
// "block" are cached and need a clean (sceDmacMemcpy of the block onto itself). A refused source falls to the next.
// Idle blocks are given back after B3NATIVE_MOVIE_ZEROCOPY_IDLE_MS so a track load finds its memory.
namespace zc {
constexpr std::size_t kBlock = 328u * 4096u;   // 640 x 512 RGBA (1,310,720) + its side fill (20,480), in pages of 4 KB
constexpr std::size_t kCdramBlock = (kBlock + 262143u) & ~std::size_t(262143u);   // 1536 KB
enum Kind { kMem = 0, kHeap = 1, kCdram = 2, kPhy = 3 };   // memblock / heap (cached), CDRAM / phycont (uncached)
struct Slot {
    void* p = nullptr;
    SceUID uid = -1;
    int kind = kMem;
    Block gb;   // (kPhy: the arena's block)
};
std::mutex mu;
std::vector<Slot> all, free_list;
std::atomic<std::uint64_t> refused{0}, low_mem{0}, map_failed{0}, clean_failed{0};
std::atomic<std::uint64_t> heap_made{0}, heap_freed{0}, block_made{0};
std::atomic<std::uint64_t> cdram_made{0}, phy_made{0}, nc_freed{0}, nc_cleans{0}, cdram_low{0}, phy_low{0};
int heap_bad = 0;              // the heap mapping's error (0: none yet)
int cdram_bad = 0;             // the CDRAM mapping's error (0: none yet)
std::atomic<int> dmac_err{0};  // the first failed clean's error code
std::uint64_t last_get = 0;    // the last block asked for (us)
bool told_low = false, told_cdram = false;
// 3 cdram (default), 2 phy, 1 heap, 0 block
int src_mode() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_SRC");
        if (!e || !*e) return 3;
        return std::strcmp(e, "block") == 0 ? 0 : std::strcmp(e, "heap") == 0 ? 1 : std::strcmp(e, "phy") == 0 ? 2 : 3;
    }();
    return m;
}
const char* src_name() { static const char* const n[4] = {"block", "heap", "phy", "cdram"}; return n[src_mode()]; }
int src_heap() { return src_mode() >= 1 ? 1 : 0; }   // the heap is tried after the uncached sources
int pool_cap() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_POOL"); return e && *e ? std::clamp(std::atoi(e), 0, 32) : src_mode() >= 2 ? 16 : 12; }();
    return n;
}
std::uint64_t idle_us() {
    static const std::uint64_t n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_IDLE_MS"); return std::uint64_t(e && *e ? std::max(0, std::atoi(e)) : 1000) * 1000u; }();
    return n;
}
int free_mb() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_FREE"); return e && *e ? std::max(0, std::atoi(e)) : 24; }();
    return n;
}
// The heap source only while the heap keeps B3NATIVE_MOVIE_ZEROCOPY_HEAPFREE MB (default 32) free beside the block,
// and at most B3NATIVE_MOVIE_ZEROCOPY_HEAPMAX heap blocks (default 8); otherwise the copy path
int heap_free_mb() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_HEAPFREE"); return e && *e ? std::max(0, std::atoi(e)) : 32; }();
    return n;
}
int heap_max() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_HEAPMAX"); return e && *e ? std::max(0, std::atoi(e)) : 8; }();
    return n;
}
std::atomic<std::uint64_t> heap_low{0};   // heap blocks refused
bool told_heap_low = false;
// B3NATIVE_MOVIE_ZEROCOPY_HEADROOM=1: the heap floor counts real headroom (unreached reserve + largest free chunk)
// instead of total minus in-use, which counts holes as free
bool headroom_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_HEADROOM"); return e && *e == '1'; }();
    return on;
}
// B3NATIVE_MOVIE_ZC_MEMBLOCK_FIRST=1: source order CDRAM -> arena -> user memblock -> heap last
bool memblock_first() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZC_MEMBLOCK_FIRST"); return e && *e == '1'; }();
    return on;
}
bool told_heap_floor5 = false;
int cdram_free_mb() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_CDRAM_FREE"); return e && *e ? std::max(0, std::atoi(e)) : 8; }();
    return n;
}
int clean_mode() {   // 1 dmac, 0 none
    static const int m = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_CLEAN"); return e && std::strcmp(e, "none") == 0 ? 0 : 1; }();
    return m;
}
// The own memblock (USER_RW, mapped read only), above B3NATIVE_MOVIE_ZEROCOPY_FREE; the caller holds mu
void* mem_block_locked() {
    SceKernelFreeMemorySizeInfo fi{};
    fi.size = sizeof fi;
    if (sceKernelGetFreeMemorySize(&fi) < 0 || std::size_t(fi.size_user) < kBlock + std::size_t(free_mb()) * 1048576u) {
        low_mem.fetch_add(1, std::memory_order_relaxed);
        if (!told_low) {   // the cause above, said once
            told_low = true;
            std::printf("[gxm] FE-10 zero copy: no memblock: %u KB of user memory free, %d MB kept free (B3NATIVE_MOVIE_ZEROCOPY_FREE) + "
                        "a block of %u KB\n", unsigned(fi.size_user >> 10), free_mb(), unsigned(kBlock >> 10));
            std::fflush(stdout);
        }
        return nullptr;
    }
    const SceUID uid = sceKernelAllocMemBlock("b3movie_zc", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, kBlock, nullptr);
    if (uid < 0) {
        low_mem.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    void* base = nullptr;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base || sceGxmMapMemory(base, kBlock, SCE_GXM_MEMORY_ATTRIB_READ) < 0) {
        sceKernelFreeMemBlock(uid);
        map_failed.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    Slot s;
    s.p = base;
    s.uid = uid;
    s.kind = kMem;
    all.push_back(s);
    block_made.fetch_add(1, std::memory_order_relaxed);
    return base;
}
void* get(std::size_t n) {
    if (n == 0 || n > kBlock) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    std::lock_guard<std::mutex> l(mu);
    last_get = sceKernelGetProcessTimeWide();
    if (!free_list.empty()) {
        void* p = free_list.back().p;
        free_list.pop_back();
        return p;
    }
    if (int(all.size()) >= pool_cap()) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (src_mode() == 3 && cdram_bad == 0) {   // a CDRAM memblock, mapped for the GPU (read only)
        SceKernelFreeMemorySizeInfo fi{};
        fi.size = sizeof fi;
        const bool room = sceKernelGetFreeMemorySize(&fi) >= 0 && std::size_t(fi.size_cdram) >= kCdramBlock + std::size_t(cdram_free_mb()) * 1048576u;
        const SceUID uid = room ? sceKernelAllocMemBlock("b3movie_cd", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, kCdramBlock, nullptr) : -1;
        void* base = nullptr;
        if (uid >= 0 && sceKernelGetMemBlockBase(uid, &base) >= 0 && base) {
            const int r = sceGxmMapMemory(base, kCdramBlock, SCE_GXM_MEMORY_ATTRIB_READ);
            if (r >= 0) {
                Slot s;
                s.p = base;
                s.uid = uid;
                s.kind = kCdram;
                all.push_back(s);
                cdram_made.fetch_add(1, std::memory_order_relaxed);
                return base;
            }
            sceKernelFreeMemBlock(uid);
            cdram_bad = r;
            map_failed.fetch_add(1, std::memory_order_relaxed);
            std::printf("[gxm] FE-11 zero copy: sceGxmMapMemory of a CDRAM block refused (0x%08X): the next source from now on\n", unsigned(r));
            std::fflush(stdout);
        } else {
            if (uid >= 0) sceKernelFreeMemBlock(uid);
            cdram_low.fetch_add(1, std::memory_order_relaxed);
            if (!told_cdram) {
                told_cdram = true;
                std::printf("[gxm] FE-11 zero copy: no CDRAM block (%s: %u KB of CDRAM free, %d MB kept free (B3NATIVE_MOVIE_ZEROCOPY_CDRAM_FREE) + "
                            "a block of %u KB; 0x%08X): the next source\n", room ? "refused" : "low", unsigned(fi.size_cdram >> 10), cdram_free_mb(),
                            unsigned(kCdramBlock >> 10), unsigned(uid));
                std::fflush(stdout);
            }
        }
    }
    if (src_mode() >= 2) {   // the phycont arena (already mapped for the GPU)
        Block b;
        if (phy_arena().alloc(unsigned(kBlock), b)) {
            Slot s;
            s.p = b.base;
            s.kind = kPhy;
            s.gb = b;
            all.push_back(s);
            phy_made.fetch_add(1, std::memory_order_relaxed);
            return b.base;
        }
        phy_low.fetch_add(1, std::memory_order_relaxed);
    }
    const bool mb_first = memblock_first();
    if (mb_first)
        if (void* p = mem_block_locked()) return p;
    if (src_heap() && heap_bad == 0) {   // a block from newlib's heap, mapped for the GPU
        if (b3vita_heap_low && b3vita_heap_low()) {   // the heap is low (B3VITA_HEAP_FLOOR_MB): no heap block
            heap_low.fetch_add(1, std::memory_order_relaxed);
            low_mem.fetch_add(1, std::memory_order_relaxed);
            if (!told_heap_floor5) {
                told_heap_floor5 = true;
                std::printf("[gxm] MEM-PLAN F5 zero copy: no heap block (heap low: B3VITA_HEAP_FLOOR_MB): %s\n",
                            mb_first ? "the memblock was tried first; the copy path" : "the copy path");
                std::fflush(stdout);
            }
            return nullptr;
        }
        {   // the heap's floor and the blocks' cap
            int heap_blocks = 0;
            for (const Slot& b : all) heap_blocks += b.kind == kHeap ? 1 : 0;
            const struct mallinfo mi = mallinfo();
            const long long total = (long long)B3_VITA_HEAP_MB << 20;
            long long left = total - (long long)mi.uordblks;
            if (headroom_on()) {   // the real headroom (never reached + the largest free chunk)
                unsigned long long hf[8] = {};
                if (b3vita_heap_frag && b3vita_heap_frag(hf)) left = (long long)hf[6];
                else left = total - (long long)mi.arena + (long long)mi.fordblks / 2;
            }
            const bool capped = heap_blocks >= heap_max();
            if (capped || left < (long long)kBlock + ((long long)heap_free_mb() << 20)) {
                heap_low.fetch_add(1, std::memory_order_relaxed);
                low_mem.fetch_add(1, std::memory_order_relaxed);
                if (!told_heap_low) {
                    told_heap_low = true;
                    std::printf("[gxm] OWN-A3 zero copy: no heap block (%s: %d heap blocks, at most %d (B3NATIVE_MOVIE_ZEROCOPY_HEAPMAX); heap "
                                "%d MB, %lld KB in use, %lld KB counted free (%s), %d MB kept free (B3NATIVE_MOVIE_ZEROCOPY_HEAPFREE) + a "
                                "block of %u KB): the copy path\n",
                                capped ? "the cap" : "the heap's floor", heap_blocks, heap_max(), int(B3_VITA_HEAP_MB),
                                (long long)mi.uordblks >> 10, left >> 10,
                                headroom_on() ? "MEM-PLAN F4: never reached + the largest free chunk" : "the reserve less the bytes in use",
                                heap_free_mb(), unsigned(kBlock >> 10));
                    std::fflush(stdout);
                }
                return nullptr;
            }
        }
        if (void* p = memalign(4096, kBlock)) {
            const int r = sceGxmMapMemory(p, kBlock, SCE_GXM_MEMORY_ATTRIB_READ);
            if (r >= 0) {
                Slot s;
                s.p = p;
                s.kind = kHeap;
                all.push_back(s);
                heap_made.fetch_add(1, std::memory_order_relaxed);
                return p;
            }
            std::free(p);
            heap_bad = r;
            map_failed.fetch_add(1, std::memory_order_relaxed);
            std::printf("[gxm] FE-10 zero copy: sceGxmMapMemory of a heap block refused (0x%08X): FE-8's memblocks from now on\n", unsigned(r));
            std::fflush(stdout);
        } else {
            low_mem.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
    }
    if (mb_first) return nullptr;   // the memblock was tried first
    return mem_block_locked();
}
void put(void* p) {
    std::lock_guard<std::mutex> l(mu);
    for (const auto& b : all)
        if (b.p == p) {
            free_list.push_back(b);
            return;
        }
}
// Once a frame: with no block asked for in idle_us(), the free heap, CDRAM and arena blocks are given back
// (an image's block is free only once its last holder let go)
void trim() {
    std::lock_guard<std::mutex> l(mu);
    // With memory low (B3VITA_MEM_FLOOR_MB + 4 MB) every free block goes back at once, user memblocks too
    const bool low = b3vita_mem_low && b3vita_mem_low();
    bool any = false;
    for (const auto& b : free_list) any = any || b.kind != kMem || low;
    if (!any || (!low && sceKernelGetProcessTimeWide() - last_get < idle_us())) return;
    std::vector<Slot> keep_all, keep_free;
    for (auto& b : free_list) {
        if (b.kind == kMem && !low) { keep_free.push_back(b); continue; }
        if (b.kind == kMem) {   // (low memory only)
            sceGxmUnmapMemory(b.p);
            sceKernelFreeMemBlock(b.uid);
            nc_freed.fetch_add(1, std::memory_order_relaxed);
        } else if (b.kind == kHeap) {
            sceGxmUnmapMemory(b.p);
            std::free(b.p);
            heap_freed.fetch_add(1, std::memory_order_relaxed);
        } else if (b.kind == kCdram) {
            sceGxmUnmapMemory(b.p);
            sceKernelFreeMemBlock(b.uid);
            nc_freed.fetch_add(1, std::memory_order_relaxed);
        } else {
            phy_arena().release(b.gb);
            nc_freed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (const auto& b : all) {   // (the blocks given back left out)
        const bool was_free = std::find_if(free_list.begin(), free_list.end(), [&](const Slot& f) { return f.p == b.p; }) != free_list.end();
        if (!was_free || (b.kind == kMem && !low)) keep_all.push_back(b);
    }
    all.swap(keep_all);
    free_list.swap(keep_free);
}
// The first 8 cleans also compare the CPU's view before and after: a driver dropping dirty lines would change it
// (the bytes are restored, the image copied and zero copy turned off for the run)
std::atomic<int> verified{0};
std::atomic<bool> broken{false};
int check_every() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_ZEROCOPY_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    return n;
}
int kind_of(const void* p) {   // the kind of the block p is in (-1: none)
    std::lock_guard<std::mutex> l(mu);
    for (const auto& b : all) {
        const std::uint8_t* s = static_cast<const std::uint8_t*>(b.p);
        if (static_cast<const std::uint8_t*>(p) >= s && static_cast<const std::uint8_t*>(p) < s + kBlock) return b.kind;
    }
    return -1;
}
bool clean(void* p, std::size_t n) {
    if (kind_of(p) >= kCdram) {   // uncached: the picture's stores drained to memory
        asm volatile("dsb" ::: "memory");
        nc_cleans.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (broken.load(std::memory_order_relaxed)) return false;
    if (clean_mode() == 0) return true;
    const bool verify = verified.load(std::memory_order_relaxed) < 8 || check_every() > 0;
    std::vector<std::uint8_t> before;
    if (verify) before.assign(static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n);
    if (const int r = sceDmacMemcpy(p, p, SceSize(n)); r < 0) {
        clean_failed.fetch_add(1, std::memory_order_relaxed);
        int z = 0;
        if (dmac_err.compare_exchange_strong(z, r)) {   // said once
            std::printf("[gxm] FE-11 zero copy: the dmac clean (sceDmacMemcpy of %u bytes onto itself at %p) failed: 0x%08X\n", unsigned(n), p, unsigned(r));
            std::fflush(stdout);
        }
        return false;
    }
    if (verify) {
        const int k = verified.fetch_add(1, std::memory_order_relaxed) + 1;
        if (std::memcmp(before.data(), p, n) != 0) {
            std::memcpy(p, before.data(), n);
            broken.store(true, std::memory_order_relaxed);
            std::printf("[gxm] FE-8 zero copy: the clean changed the image's bytes (sceDmacMemcpy onto itself): zero copy off for this run\n");
            std::fflush(stdout);
            return false;
        }
        if (k == 8) {
            std::printf("[gxm] FE-8 zero copy: 8 cleans (sceDmacMemcpy onto itself) left the CPU's bytes as written\n");
            std::fflush(stdout);
        }
    }
    return true;
}
bool owns(const void* p, std::size_t n) {   // [p, p + n) inside one of the blocks
    std::lock_guard<std::mutex> l(mu);
    for (const auto& b : all) {
        const std::uint8_t* s = static_cast<const std::uint8_t*>(b.p);
        if (static_cast<const std::uint8_t*>(p) >= s && static_cast<const std::uint8_t*>(p) + n <= s + kBlock) return true;
    }
    return false;
}
std::size_t blocks() {
    std::lock_guard<std::mutex> l(mu);
    return all.size();
}
}  // namespace zc
void* patcher_alloc(void*, unsigned size) { return std::malloc(size); }
void patcher_free(void*, void* p) { std::free(p); }

// A compiled program and its parameters by name (a parameter the compiler removed, unused, is simply absent).
struct Prog {
    SceGxmProgram* prog = nullptr;
    SceGxmShaderPatcherId id = nullptr;
    // Keyed by the name's address (callers pass string literals): no string built per lookup. `direct`: the offset in the
    // default uniform buffer (floats) once proven equal to sceGxmSetUniformDataF (-1 not so, -2 untested); `res`: resource index
    struct Param {
        const char* name;
        const SceGxmProgramParameter* p;
        int direct = -2;
        unsigned direct_n = 0;
        int res = -1;
    };
    std::vector<Param> params;
    std::size_t hint = 0;   // where the next lookup starts (a draw sets its uniforms in the same order each time)
    // draw_car's uniforms' places in this program's default buffer (floats; -1 absent), found once: lay_state 0 not yet,
    // 1 all at set()'s direct offset, -1 not so; lay_run: the places are consecutive in CarFU's order
    int lay_state = 0;
    bool lay_run = false;
    short lay_off[12] = {};
    int uni_lay = -1;   // draw_item's / draw_car's uniform layout (b3gfx_gxm_uni.inc uni_lays_; -1 not found yet)
    Param* slot(const char* name) {
        const std::size_t n = params.size();
        for (std::size_t i = 0, k = hint; i < n; ++i, k = k + 1 == n ? 0 : k + 1)
            if (params[k].name == name) {
                hint = k + 1 == n ? 0 : k + 1;
                return &params[k];
            }
        const SceGxmProgramParameter* p = prog ? sceGxmProgramFindParameterByName(prog, name) : nullptr;
        params.push_back(Param{name, p, -2, 0, p ? int(sceGxmProgramParameterGetResourceIndex(p)) : -1});
        hint = 0;
        return &params.back();
    }
    const SceGxmProgramParameter* param(const char* name) { return slot(name)->p; }
};

// The GPU blend state (a fragment program is made per program x blend: GXM bakes the blend into it).
struct BlendKey {
    std::uint8_t on = 0, cfunc = SCE_GXM_BLEND_FUNC_ADD, csrc = SCE_GXM_BLEND_FACTOR_ONE, cdst = SCE_GXM_BLEND_FACTOR_ZERO,
                 afunc = SCE_GXM_BLEND_FUNC_ADD, asrc = SCE_GXM_BLEND_FACTOR_ONE, adst = SCE_GXM_BLEND_FACTOR_ZERO,
                 mask = SCE_GXM_COLOR_MASK_ALL;
    std::uint64_t key() const {
        return std::uint64_t(on) | std::uint64_t(cfunc) << 8 | std::uint64_t(csrc) << 16 | std::uint64_t(cdst) << 24 |
               std::uint64_t(afunc) << 32 | std::uint64_t(asrc) << 40 | std::uint64_t(adst) << 48 | std::uint64_t(mask) << 56;
    }
};
BlendKey blend(SceGxmBlendFunc cf, SceGxmBlendFactor cs, SceGxmBlendFactor cd, SceGxmBlendFunc af, SceGxmBlendFactor as,
               SceGxmBlendFactor ad, unsigned mask = SCE_GXM_COLOR_MASK_ALL) {
    BlendKey b;
    b.on = 1;
    b.cfunc = std::uint8_t(cf);
    b.csrc = std::uint8_t(cs);
    b.cdst = std::uint8_t(cd);
    b.afunc = std::uint8_t(af);
    b.asrc = std::uint8_t(as);
    b.adst = std::uint8_t(ad);
    b.mask = std::uint8_t(mask);
    return b;
}

struct Tex {
    SceGxmTexture t{};
    std::uint8_t* mem = nullptr;
    int w = 0, h = 0;
    unsigned stride = 0;   // texels
    // The descriptor with draw_item's sampling, made on first use (index: point 4 | clamp U 2 | clamp V 1)
    SceGxmTexture var[16] = {};   // (+ 8 the nearest mip, B3VITA_GPU_MIPNEAREST)
    std::uint16_t var_made = 0;
    bool pal = false;   // P8 with a palette (texels not RGBA: a same-size update makes it again)
    bool swz = false;   // the chain stored swizzled (B3VITA_GPU_SWZ; a same-size update writes level 0 swizzled)
    std::uint8_t amin = 0;   // the smallest texel alpha byte of the whole chain (B3VITA_GPU_AOPQ; 0: unknown)
    std::uint32_t pre_ver = 0;   // in-place uploads (upload_tex): a recorded draw's decision is made again
    SceGxmTexture car_var{};   // draw_car's descriptor (U / V repeat), made on first use
    bool car_made = false;
    SceGxmTexture car_varn{};  // car_var with the nearest mip (B3VITA_GPU_MIPNEAREST)
    // B3VITA_GPU_AOPQ2: per level, the min / max texel alpha of each 4 x 4 block (chains not all 255): bounds over a UV box
    struct AlphaGrid {
        struct Level { int w = 0, h = 0, gw = 0, gh = 0; std::vector<std::uint8_t> mn, mx; };
        std::vector<Level> lv;
    };
    std::shared_ptr<const AlphaGrid> ag;
    // `mem` is another's texels sampled in place (update_texture_ref), held by `ref` until the GPU is done with them;
    // `own`: this texture's pool memory for copies
    std::shared_ptr<const void> ref;
    std::uint8_t* own = nullptr;
    std::uint8_t given = 0;   // the levels the game gave (create_texture / create_prepared; 0: not set)
    const std::uint8_t* palm = nullptr;   // P8 / P4: its palette when not just before `mem` (B3VITA_GPU_CARP8's shared indices)
    // B3VITA_GPU_HUDTRIM: level 0's box of texels with alpha > 0 (x0 y0 x1 y1 inclusive; x1 < x0: none), valid while
    // hb_ok and hb_ver == pre_ver
    std::int16_t hb[4] = {0, 0, -1, -1};
    bool hb_ok = false;
    std::uint32_t hb_ver = 0;
};
struct Buf {
    void* mem = nullptr;
    std::size_t cap = 0;   // bytes
    bool dyn = false;   // written again after creation (update_buf): no cached vertex-alpha bound
    std::uint64_t ver = 0;   // the device's write serial of its last write: the 2D memo's key
    void* own = nullptr;     // the buffer's own memory (`mem` may be one of its copies, B3VITA_GXM_DYNBUF)
};

// GXM's swizzled layout of a power-of-two level: index = zx[x] | zy[y], the low bits of x and y interleaved up to the
// smaller side. `order` and `pad` come from the start check (swz_selftest)
static void swz_tables(unsigned w, unsigned h, int order, std::vector<std::uint32_t>& zx, std::vector<std::uint32_t>& zy) {
    unsigned k = 0;
    while ((1u << k) < std::min(w, h)) ++k;
    auto spread = [k](unsigned v, unsigned sh) {
        std::uint32_t z = 0;
        for (unsigned i = 0; i < k; ++i) z |= std::uint32_t((v >> i) & 1u) << (2 * i + sh);
        return z;
    };
    const unsigned m = (1u << k) - 1u;
    zx.resize(w);
    zy.resize(h);
    for (unsigned x = 0; x < w; ++x) zx[x] = spread(x & m, order ? 1 : 0) | (w > h ? std::uint32_t(x >> k) << (2 * k) : 0u);
    for (unsigned y = 0; y < h; ++y) zy[y] = spread(y & m, order ? 0 : 1) | (h > w ? std::uint32_t(y >> k) << (2 * k) : 0u);
}
// One level (lw x lh texels of `bpp` bytes, rows `sstride` apart) into its padded pw x ph swizzled block
// (tables passed in for the route load's workers: no thread_local there)
static void swz_level_with(std::vector<std::uint32_t>& zx, std::vector<std::uint32_t>& zy, std::uint8_t* dst, const std::uint8_t* src, unsigned lw,
                           unsigned lh, unsigned sstride, unsigned pw, unsigned ph, unsigned bpp, int order);
static void swz_level(std::uint8_t* dst, const std::uint8_t* src, unsigned lw, unsigned lh, unsigned sstride, unsigned pw, unsigned ph,
                      unsigned bpp, int order) {
    static thread_local std::vector<std::uint32_t> zx, zy;
    swz_level_with(zx, zy, dst, src, lw, lh, sstride, pw, ph, bpp, order);
}
static void swz_level_with(std::vector<std::uint32_t>& zx, std::vector<std::uint32_t>& zy, std::uint8_t* dst, const std::uint8_t* src, unsigned lw,
                           unsigned lh, unsigned sstride, unsigned pw, unsigned ph, unsigned bpp, int order) {
    swz_tables(pw, ph, order, zx, zy);
    std::memset(dst, 0, std::size_t(pw) * ph * bpp);
    for (unsigned y = 0; y < lh; ++y) {
        const std::uint8_t* row = src + std::size_t(y) * sstride * bpp;
        const std::uint32_t zr = zy[y];
        if (bpp == 4)
            for (unsigned x = 0; x < lw; ++x) std::memcpy(dst + std::size_t(zx[x] | zr) * 4, row + std::size_t(x) * 4, 4);
        else
            for (unsigned x = 0; x < lw; ++x) dst[zx[x] | zr] = row[x];
    }
}
static std::uint8_t alpha_min(const std::uint8_t* rgba, std::size_t texels) {
    std::uint8_t m = 255;
    for (std::size_t i = 0; i < texels; ++i) m = std::min(m, rgba[i * 4 + 3]);
    return m;
}
// alpha_min and the copy into the texture in one pass, 16 texels at a time (only byte 3 counts toward the minimum).
// B3VITA_UPLOAD_FUSE=0: the two passes
static std::uint8_t copy_alpha_min(std::uint8_t* dst, const std::uint8_t* rgba, std::size_t texels);
static bool upload_fuse() {
    // (checked once against memcpy + alpha_min; a difference falls back to the two passes)
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_UPLOAD_FUSE");
        if (e && *e == '0') return false;
        std::vector<std::uint8_t> src(80 * 4), a(80 * 4), b(80 * 4);
        std::uint32_t x = 0xB3F5u;
        for (std::size_t n = 0; n <= 80; ++n)
            for (int rep = 0; rep < 4; ++rep) {
                for (auto& v : src) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; v = std::uint8_t(x | (rep < 2 ? 0x80u : 0u)); }
                std::fill(a.begin(), a.end(), 0x5A);
                std::fill(b.begin(), b.end(), 0x5A);
                const std::uint8_t m1 = copy_alpha_min(a.data(), src.data(), n);
                std::memcpy(b.data(), src.data(), n * 4);
                const std::uint8_t m2 = alpha_min(src.data(), n);
                if (m1 != m2 || a != b) {
                    std::printf("[gxm] FE-5 upload fuse: self-check failed at %u texels (min %u vs %u): two passes" "\n", unsigned(n), unsigned(m1), unsigned(m2));
                    return false;
                }
            }
        std::printf("[gxm] FE-5 upload fuse (B3VITA_UPLOAD_FUSE 1): copy and alpha minimum in one pass (self-check passed)" "\n");
        return true;
    }();
    return on;
}
static std::uint8_t copy_alpha_min(std::uint8_t* dst, const std::uint8_t* rgba, std::size_t texels) {
    std::size_t i = 0;
    std::uint8_t m = 255;
#if defined(__ARM_NEON)
    const uint8x16_t colour = vreinterpretq_u8_u32(vdupq_n_u32(0x00FFFFFFu));   // (little-endian: bytes 0-2 of a texel)
    uint8x16_t mn = vdupq_n_u8(255);
    for (; i + 16 <= texels; i += 16) {
        const std::uint8_t* s = rgba + i * 4;
        __builtin_prefetch(s + 256);
        const uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), d = vld1q_u8(s + 48);
        std::uint8_t* o = dst + i * 4;
        vst1q_u8(o, a);
        vst1q_u8(o + 16, b);
        vst1q_u8(o + 32, c);
        vst1q_u8(o + 48, d);
        mn = vminq_u8(mn, vminq_u8(vminq_u8(vorrq_u8(a, colour), vorrq_u8(b, colour)), vminq_u8(vorrq_u8(c, colour), vorrq_u8(d, colour))));
    }
    uint8x8_t h = vpmin_u8(vget_low_u8(mn), vget_high_u8(mn));
    h = vpmin_u8(h, h);
    h = vpmin_u8(h, h);
    h = vpmin_u8(h, h);
    m = vget_lane_u8(h, 0);
#endif
    if (i < texels) {
        std::memcpy(dst + i * 4, rgba + i * 4, (texels - i) * 4);
        for (; i < texels; ++i) m = std::min(m, rgba[i * 4 + 3]);
    }
    return m;
}
// A chain's alpha bounds per 4 x 4 block of each level (Tex::AlphaGrid)
static std::shared_ptr<const Tex::AlphaGrid> alpha_grid(const std::vector<const std::uint8_t*>& src, int w, int h, int n) {
    auto g = std::make_shared<Tex::AlphaGrid>();
    g->lv.resize(std::size_t(n));
    for (int k = 0; k < n; ++k) {
        Tex::AlphaGrid::Level& L = g->lv[std::size_t(k)];
        L.w = std::max(1, w >> k);
        L.h = std::max(1, h >> k);
        L.gw = (L.w + 3) / 4;
        L.gh = (L.h + 3) / 4;
        L.mn.assign(std::size_t(L.gw) * L.gh, 255);
        L.mx.assign(std::size_t(L.gw) * L.gh, 0);
        const std::uint8_t* q = src[std::size_t(k)];
        for (int y = 0; y < L.h; ++y)
            for (int x = 0; x < L.w; ++x) {
                const std::uint8_t a = q[(std::size_t(y) * L.w + x) * 4 + 3];
                const std::size_t i = std::size_t(y >> 2) * L.gw + (x >> 2);
                L.mn[i] = std::min(L.mn[i], a);
                L.mx[i] = std::max(L.mx[i], a);
            }
    }
    return g;
}

// The fixed full-screen geometry: one triangle covering the target (fullscreen_v.cg's `corner`)
struct Corner { float x, y; };

// The clear (a full-screen triangle of one colour, no depth test): GXM has no clear command
const char* kClearV =
    "void main(float2 corner, float4 out vPosition : POSITION) { vPosition = float4(corner.x * 2.0f - 1.0f, 1.0f - corner.y * 2.0f, 0.0f, 1.0f); }\n";
const char* kClearF = "float4 main(uniform float4 colour) : COLOR { return colour; }\n";
// The low-size 3D's upscale into the GS frame (bilinear, every channel kept: the 2D stage blends with its alpha)
const char* kCopyF =
    "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D scene : TEXUNIT0, uniform float4 scale) : COLOR { return tex2D(scene, v_uv) * scale.x; }\n";

// A frame's draw list as two spans walked in place (a then b): no join. operator[] / iteration index the joined list;
// item pointers stay valid for the frame.
struct Items {
    const DrawItem* a = nullptr;
    std::size_t na = 0;
    const DrawItem* b = nullptr;
    std::size_t nb = 0;
    Items() = default;
    Items(const std::vector<DrawItem>& v) : a(v.data()), na(v.size()) {}   // NOLINT: implicit on purpose
    Items(const DrawItem* a_, std::size_t na_, const DrawItem* b_, std::size_t nb_) : a(a_), na(na_), b(b_), nb(nb_) {}
    std::size_t size() const { return na + nb; }
    bool empty() const { return na + nb == 0; }
    const DrawItem& operator[](std::size_t i) const { return i < na ? a[i] : b[i - na]; }
    struct It {
        const Items* s;
        std::size_t i;
        const DrawItem& operator*() const { return (*s)[i]; }
        const DrawItem* operator->() const { return &(*s)[i]; }
        It& operator++() { ++i; return *this; }
        bool operator!=(const It& o) const { return i != o.i; }
        bool operator==(const It& o) const { return i == o.i; }
    };
    It begin() const { return {this, 0}; }
    It end() const { return {this, na + nb}; }
    // f(index, item) for every item in order, one plain loop per span (the hot walks)
    template <class F> void each(F&& f) const {
        for (std::size_t k = 0; k < na; ++k) f(k, a[k]);
        for (std::size_t k = 0; k < nb; ++k) f(na + k, b[k]);
    }
    std::vector<DrawItem> joined() const {   // (checks only)
        std::vector<DrawItem> v;
        v.reserve(size());
        v.insert(v.end(), a, a + na);
        v.insert(v.end(), b, b + nb);
        return v;
    }
};

class GxmDevice final : public Device {
public:
    ~GxmDevice() override {
        ta_line(true);   // the GPU_TA_GATE run's totals
        {   // every shot written
            std::lock_guard<std::mutex> lk(shot_mu_);
            shot_quit_ = true;
        }
        shot_cv_.notify_all();
        for (std::thread& t : shot_th_)
            if (t.joinable()) t.join();
        if (b3gfx::upload::g_hooks.self == this) b3gfx::upload::g_hooks = b3gfx::upload::Hooks{};
        if (worker_.joinable()) {
            {
                std::lock_guard<std::mutex> lk(cmu_);
                stop_ = true;
            }
            ccv_.notify_all();
            worker_.join();
        }
        if (!ctx_) return;
        sceGxmFinish(ctx_);
        sceGxmDisplayQueueFinish();
        if (gpu_th_.joinable()) {   // every notification it waits for was submitted, and Finish completed them
            {
                std::lock_guard<std::mutex> lk(gmu_);
                g_stop_ = true;
            }
            gcv_.notify_all();
            gpu_th_.join();
        }
        pool_.release();
        if (fog_blk_state_ > 0) gpu_free(fog_blk_);   // (the fog ring's own block, after sceGxmFinish)
    }

    // B3VITA_GPU_RTCDRAM=1: the render targets' driver memory (sceGxmGetRenderTargetMemSize) in a CDRAM block of ours;
    // refused: -1 (GXM takes main memory)
    const bool rtcdram_ = [] { const char* e = std::getenv("B3VITA_GPU_RTCDRAM"); return e && *e == '1'; }();
    const int ringcdram_ = [] { const char* e = std::getenv("B3VITA_GPU_RINGCDRAM"); return e && *e ? std::clamp(std::atoi(e), 0, 7) : 0; }();
    int create_rt(SceGxmRenderTargetParams& rp, SceGxmRenderTarget** rt, const char* what, bool cdram = false) {
        if (rtcdram_ || cdram) {
            unsigned size = 0;
            const int q = sceGxmGetRenderTargetMemSize(&rp, &size);
            const SceUID uid = q >= 0 && size ? sceKernelAllocMemBlock("b3gfx_rtdrv", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, align_up(size, 256u * 1024u), nullptr)
                                              : SceUID(-1);
            if (uid >= 0) {
                rp.driverMemBlock = uid;
                const int r = sceGxmCreateRenderTarget(&rp, rt);
                std::printf("[b3gfx] render target %s: driver memory %u KB in CDRAM (S84 A4, B3VITA_GPU_RTCDRAM): %s (0x%08X)\n", what, size >> 10,
                            r < 0 ? "refused, main memory as before" : "ok", unsigned(r));
                if (r >= 0) return r;
                sceKernelFreeMemBlock(uid);
            } else std::printf("[b3gfx] render target %s: no CDRAM block for its driver memory (%u KB, 0x%08X): main memory as before\n", what,
                               size >> 10, unsigned(q));
            rp.driverMemBlock = -1;
        }
        return sceGxmCreateRenderTarget(&rp, rt);
    }
    bool init(const Options& opt, std::string* err) {
        (void)opt;
        ms_opt_ = opt.msaa;   // MSAA (b3gfx_gxm_msaa.inc): logged only (B3VITA_MSAA decides)
        if (b3vita_boot_t) b3vita_boot_t("GXM init start");
        auto fail = [&](const std::string& why) { if (err) *err = why; std::printf("[b3gfx] GXM: %s\n", why.c_str()); return false; };
        // The GPU at its stock 222 MHz (the system leaves it at 41 when nothing asks). B3VITA_GPU_MHZ asks another clock
        // (at most 222); B3VITA_CLOCK_LOG=1 times the set
        const int clk = b3vita_clock_set ? b3vita_clock_set(1, 222, nullptr) : scePowerSetGpuClockFrequency(222);
        std::printf("[b3gfx] GPU clock: 0x%08X, now %d MHz\n", unsigned(clk), scePowerGetGpuClockFrequency());
        // B3VITA_GPU_XBAR=<MHz>: the GPU crossbar (memory bus) clock, default 166 (the highest stock step); 0: left alone
        {
            const int was = scePowerGetGpuXbarClockFrequency();
            const char* e = std::getenv("B3VITA_GPU_XBAR");
            const int want = e && *e ? std::atoi(e) : 166;
            const int r = want > 0 ? (b3vita_clock_set ? b3vita_clock_set(3, want, nullptr) : scePowerSetGpuXbarClockFrequency(want)) : 0;
            std::printf("[b3gfx] GPU crossbar clock: was %d MHz, asked %d (0x%08X), now %d MHz (gpu1, B3VITA_GPU_XBAR)\n", was, want,
                        unsigned(r), scePowerGetGpuXbarClockFrequency());
        }
        SceGxmInitializeParams ip{};
        // B3VITA_GXM_BUFS=3|4 (default 4): display buffers; the queue holds nbufs_ - 1 frames. GPU-side rings stay safe:
        // frames <= N - nbufs_ are done when frame N is recorded (draw arenas need <= 3 pending, instance ring <= 5, fog ring <= 3)
        ip.displayQueueMaxPendingCount = nbufs_ - 1;
        ip.displayQueueCallback = display_callback;
        ip.displayQueueCallbackDataSize = sizeof(FlipData);   // the frame and its queue time with the address
        // B3VITA_GPU_PB=<MB> (4..64): the parameter buffer (when full, a partial render mid-scene), default the SDK's 16 MB
        ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
        if (const char* e = std::getenv("B3VITA_GPU_PB"); e && std::atoi(e) >= 4 && std::atoi(e) <= 64) ip.parameterBufferSize = unsigned(std::atoi(e)) << 20;
        std::printf("[b3gfx] parameter buffer %u MB (gpu1, B3VITA_GPU_PB)\n", ip.parameterBufferSize >> 20);
        if (int r = sceGxmInitialize(&ip); r < 0) {   // a refused queue depth: 3 buffers
            if (nbufs_ <= 3) return fail("sceGxmInitialize " + std::to_string(r));
            std::printf("[b3gfx] WP-O: sceGxmInitialize refused %d pending frames (0x%08X): 3 buffers\n", nbufs_ - 1, unsigned(r));
            nbufs_ = 3;
            ip.displayQueueMaxPendingCount = nbufs_ - 1;
            if (int r2 = sceGxmInitialize(&ip); r2 < 0) return fail("sceGxmInitialize " + std::to_string(r2));
        }
        std::printf("[b3gfx] WP-O display buffers (B3VITA_GXM_BUFS): %d, the display queue holds %d frames\n", nbufs_, nbufs_ - 1);
        if (zc_on_) {   // the movie images' blocks (GXM is up: they can be mapped)
            b3host::MovieImagePool& ip = b3host::movie_image_pool();
            ip.put.store(zc::put, std::memory_order_release);
            ip.clean.store(zc::clean, std::memory_order_release);
            ip.get.store(zc::get, std::memory_order_release);
            std::printf("[gxm] FE-8 zero copy (B3NATIVE_MOVIE_ZEROCOPY %d): movie images in GPU-mapped blocks of %u KB, at most %d, "
                        "%d MB of user memory kept free; clean %s; check every %d frames; FE-11 source %s (B3NATIVE_MOVIE_ZEROCOPY_SRC; %d MB "
                        "of CDRAM kept free)\n",
                        b3host::movie_zerocopy(), unsigned(zc::kBlock >> 10), zc::pool_cap(), zc::free_mb(), zc::clean_mode() ? "dmac" : "none",
                        zc::check_every(), zc::src_name(), zc::cdram_free_mb());
        }
        g_hold.store(hold_default());
        std::printf("[b3gfx] frame hold (S84 A3, B3VITA_GPU_HOLD): %d VBlanks at least%s; flip log %s\n", g_hold.load(),
                    g_hold.load() > 1 ? "" : " (off)", flip_log_ ? "on (B3VITA_FLIP_LOG)" : "off");
        const unsigned R = SCE_GXM_MEMORY_ATTRIB_READ, RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        // rings: the defaults are sized for small scenes; ~2,000 draws a frame with their uniforms need more
        constexpr unsigned kVdm = 1u << 20, kVring = 4u << 20, kFring = 2u << 20, kFusse = 1u << 20;   // user memory is short
        // B3VITA_GPU_RINGCDRAM=<mask>: the VDM (1), vertex (2) and fragment (4) rings in CDRAM instead of uncached main
        // memory; a ring CDRAM refuses falls back to main memory
        GpuTag gt_mem1_rings(kGpuTagRings);   // the census's tag
        auto ring = [&](int bit, unsigned bytes, Block& b) {
            if ((ringcdram_ & bit) && gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, R, b)) return true;
            return gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, R, b);
        };
        if (!ring(1, kVdm, vdm_) || !ring(2, kVring, vring_) || !ring(4, kFring, fring_) || !usse_block(false, kFusse, &fusse_off_, fusse_))
            return fail("ring buffers");
        std::printf("[b3gfx] rings (S84 A4, B3VITA_GPU_RINGCDRAM %d): VDM %u KB, vertex %u KB, fragment %u KB\n", ringcdram_, vdm_.size >> 10,
                    vring_.size >> 10, fring_.size >> 10);
        host_mem_ = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
        SceGxmContextParams cp{};
        cp.hostMem = host_mem_;
        cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
        cp.vdmRingBufferMem = vdm_.base;
        cp.vdmRingBufferMemSize = vdm_.size;
        cp.vertexRingBufferMem = vring_.base;
        cp.vertexRingBufferMemSize = vring_.size;
        cp.fragmentRingBufferMem = fring_.base;
        cp.fragmentRingBufferMemSize = fring_.size;
        cp.fragmentUsseRingBufferMem = fusse_.base;
        cp.fragmentUsseRingBufferMemSize = fusse_.size;
        cp.fragmentUsseRingBufferOffset = fusse_off_;
        if (int r = sceGxmCreateContext(&cp, &ctx_); r < 0) return fail("sceGxmCreateContext " + std::to_string(r));
        if (st_want_) st_set(0, 0);   // the stencil test off (ALWAYS / KEEP) in every scene until P / E set it
        SceGxmRenderTargetParams rp{};
        rp.width = kW;
        rp.height = kH;
        rp.scenesPerFrame = 2;   // the scene, the present
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        if (int r = create_rt(rp, &rt_, "960x544"); r < 0) return fail("sceGxmCreateRenderTarget " + std::to_string(r));
        for (int i = 0; i < nbufs_; ++i) {
            GpuTag gt_mem1_display(kGpuTagDisplay);   // the census's tag
            if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * kStride * kH, RW, disp_[i])) return fail("display buffers");
            std::memset(disp_[i].base, 0, 4u * kStride * kH);
            sceGxmColorSurfaceInit(&disp_surf_[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kW, kH, kStride, disp_[i].base);
            sceGxmSyncObjectCreate(&sync_[i]);
        }
        // the GS frame: a linear RGBA8 surface, sampled by the present pass (and its texture view)
        GpuTag gt_mem1_scene(kGpuTagScene);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * kStride * kH, RW, scene_)) return fail("scene surface");
        sceGxmColorSurfaceInit(&scene_surf_, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kW, kH, kStride, scene_.base);
        sceGxmTextureInitLinear(&scene_tex_, scene_.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, kW, kH, 0);
        sceGxmTextureSetMinFilter(&scene_tex_, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&scene_tex_, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&scene_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&scene_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        // depth: 32-bit float, reverse-Z (cleared to 0 = far through the background depth)
        const unsigned dw = align_up(kW, SCE_GXM_TILE_SIZEX), dh = align_up(kH, SCE_GXM_TILE_SIZEY);
        GpuTag gt_mem1_depth(kGpuTagDepth);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * dw * dh, RW, depth_)) return fail("depth buffer");
        ds_init(&ds_, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, dh, depth_.base, true, &st_blk_main_);   // (DF32_S8 for PUNCH 3 exact only)
        // the shader patcher
        constexpr unsigned kPatcher = 256u * 1024u;
        GpuTag gt_mem1_patcher(kGpuTagPatcher);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kPatcher, RW, pbuf_) || !usse_block(true, kPatcher, &pv_off_, pvusse_) ||
            !usse_block(false, ms_env_ > 0 ? ((ms_env_ == 4 && dq_env_ > 0 && dq_aa_ != 0) || mcr_env_ >= 0 ? 3u : 2u) * kPatcher : kPatcher, &pf_off_,
                        pfusse_))   // (B3VITA_MSAA: the MSAA forms too)
            return fail("shader patcher memory");
        SceGxmShaderPatcherParams pp{};
        pp.hostAllocCallback = patcher_alloc;
        pp.hostFreeCallback = patcher_free;
        pp.bufferMem = pbuf_.base;
        pp.bufferMemSize = pbuf_.size;
        pp.vertexUsseMem = pvusse_.base;
        pp.vertexUsseMemSize = pvusse_.size;
        pp.vertexUsseOffset = pv_off_;
        pp.fragmentUsseMem = pfusse_.base;
        pp.fragmentUsseMemSize = pfusse_.size;
        pp.fragmentUsseOffset = pf_off_;
        if (int r = sceGxmShaderPatcherCreate(&pp, &patcher_); r < 0) return fail("sceGxmShaderPatcherCreate " + std::to_string(r));
        // the shaders
        if (const SceUID mod = sceKernelLoadStartModule("ur0:data/external/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr); mod < 0)
            return fail("libshacccg.suprx not loaded (" + std::to_string(mod) + ")");
        sceShaccCgSetDefaultAllocator(std::malloc, std::free);
        struct Src { Prog* p; const char* name; const char* src; bool vertex; };
        const Src srcs[] = {
            {&mesh_v_, "mesh_v.cg", kCg_mesh_v, true},       {&mesh_f_, "mesh_f.cg", kCg_mesh_f, false},
            {&car_v_, "car_v.cg", kCg_car_v, true},          {&car_f_, "car_f.cg", kCg_car_f, false},
            {&fsq_v_, "fullscreen_v.cg", kCg_fullscreen_v, true}, {&present_f_, "present_f.cg", kCg_present_f, false},
            {&spec_f_, "specular_f.cg", kCg_specular_f, false}, {&clear_v_, "clear_v.cg", kClearV, true},
            {&clear_f_, "clear_f.cg", kClearF, false},      {&copy_f_, "copy_f.cg", kCopyF, false},
        };
        const int boot_hits0 = g_cache_hits.load();
        for (const Src& s : srcs) {
            s.p->prog = compile(s.name, s.src, s.vertex);
            if (!s.p->prog) return fail(std::string("shader ") + s.name);
            sceGxmShaderPatcherRegisterProgram(patcher_, s.p->prog, &s.p->id);
        }
        if (b3vita_boot_t) {
            char bt[96];
            std::snprintf(bt, sizeof bt, "GXM base shaders ready (%d of %d from the cache)", g_cache_hits.load() - boot_hits0,
                          int(sizeof srcs / sizeof srcs[0]));
            b3vita_boot_t(bt);
        }
        if (!(mesh_vp_ = vertex_program(mesh_v_, false)) || !(car_vp_ = vertex_program(car_v_, false)) ||
            !(fsq_vp_ = vertex_program(fsq_v_, true)) || !(clear_vp_ = vertex_program(clear_v_, true)))
            return fail("vertex programs");
        hr_compile();   // (B3NATIVE_FX_HALFRES only; before the variant worker starts)
        pg_compile();   // (B3NATIVE_POPCORN_GPU=1 only; before the variant worker starts)
        // the full-screen triangle and its indices
        Corner* c = static_cast<Corner*>(pool_fixed(4 * sizeof(Corner) + 16));
        if (!c) return fail("fixed geometry");
        c[0] = {0.f, 0.f};
        c[1] = {2.f, 0.f};
        c[2] = {0.f, 2.f};
        corners_ = c;
        tri_idx_ = reinterpret_cast<std::uint16_t*>(c + 4);
        tri_idx_[0] = 0;
        tri_idx_[1] = 1;
        tri_idx_[2] = 2;
        // the white texture (kNone)
        static const std::uint8_t white[4] = {255, 255, 255, 255};
        if (!make_tex(white_, 1, 1, white)) return fail("white texture");
        swz_selftest();   // (before the palette check: that one compares P8 and RGBA as they will be made)
        pal_selftest();
        pf4_selftest();   // P4 chains (after the swizzle and palette checks)
        g15_bench();      // B3VITA_GPU_TEXBENCH: texture fetch rate per format
        if (mip1_) std::printf("[b3gfx] GPU-15 MIP1 (B3VITA_GPU_MIP1 1): a texture given with one level made with that one level (no generated chain)\n");
        // B3VITA_SHOTS=<VBlank>,...: the first frame shown at or after each VBlank saved as logs/shot_<VBlank>.raw
        // (shot_<tag>_<VBlank>.raw with B3VITA_SHOT_TAG=<tag>)
        if (const char* e = std::getenv("B3VITA_SHOTS"))
            for (const char* q = e; *q;) {
                char* end = nullptr;
                const unsigned long v = std::strtoul(q, &end, 10);
                if (end == q) break;
                shots_.push_back(v);
                q = *end == ',' ? end + 1 : end;
            }
        std::sort(shots_.begin(), shots_.end());
        if (variants_) {
            // Variants compiled ahead on the worker (0.3 - 1.2 s each: at first use they were hitches): the usual race set,
            // switch-dependent ones when their switch is on, and the learned list (warm_load); from the shader cache after a first run.
            for (int k : {0x04, 0x05, 0x06, 0x07, 0x08}) request(true, k);
            if (frameub_) for (int k : {0x14, 0x15, 0x16, 0x17, 0x18}) request(true, k);
            for (int k : {0x10, 0x11, 0x13, 0x14, 0x15, 0x19, 0x1d, 0x21, 0x40, 0x44}) {
                request(false, k);
                if (fogalu_ && (k & 4)) request(false, k | 0x80);   // the fogged ones' FOGALU form too
                if (vfog_ && (k & 4) && (k >> 4) == 1) request(false, kVfogF + k);   // their VFOG form
            }
            if (vfog_)   // the track vertex variants' VFOG twins (plain and trimmed, material types 0 / 1 / 2)
                for (int k : {0x04, 0x05, 0x06, 0x24, 0x25, 0x26}) request(true, kVfogV + k);
            if (caropq_) request(false, kCarOpqF);
            if (carvar_) {   // the race's usual parts (paint opaque with the gloss, glass with it, no env), fog on / off
                // + env mode 4 alone (k 4), and the env parts' folded keys (env sky in display units, sun blob off / on) and the
                // VFOG forms of the fogged
                for (int fog : {0, 32})
                    for (int k : {1 | 2 | 8, 2 | 8 | 16, 1, 0, 4})
                        for (int sun : {0, 1}) {
                            if (sun && !(carfold_ && (k & 6))) continue;
                            const int base = k | fog | (carshare_ && (k & 6) ? 64 : 0) | (carfast_ && (k & 6) ? 128 : 0) |
                                             (carfold_ && (k & 6) ? kCarFold | 256 | (sun ? 1024 : 0) : 0);
                            request(false, kCarVarF + base);
                            if (vfog_ && fog) request(false, kCarVarF + (base | kCarVfog));
                        }
                if (vfog_)
                    for (int vk = 0; vk < 4; ++vk) request(true, kVfogCarV + vk);
                std::printf("[b3gfx] warm-up (r9A): the env mode 4 car fragments requested at start (car_f_%d with fog)\n",
                            kCarVarF + (4 | 32 | (carshare_ ? 64 : 0) | (carfast_ ? 128 : 0)));
            }
            if (carub_ != 0) request(true, kCarUbV);
            cb_request();   // its car vertex twins (b3gfx_gxm_carblk.inc)
            if (cp_on_ && !cp_order_)   // the car palette's vertex twins (VFOG in fogged scenes; none in the order mode)
                for (int k = 0; k < 8; ++k)
                    if (vfog_ || !(k & 4)) request(true, kCarPalV + k);
            if (carub_ == 1) request(false, kCarUbF);
            g2_request();   // the punch pre-pass's variants (b3gfx_gxm_punch.inc)
            wpe_builtin();   // the shipped list (b3gfx_gxm_warm.inc), before the learned one
            warm_load();
            wpe_begin();
            warm_start_ = true;
            worker_ = std::thread([this] { compile_worker(); });
            wpe_first_build();
        }
        if (tiled_ > 0) scene_tiled();   // the GS frame tiled (every mode)
        if (low_w_ > 0) make_low();
        else make_full();   // the 60 mode's 3D at 960 (b3gfx_gxm_full.inc)
        if (!full3d_) make_o5();
        make_reproj();
        hr_make();   // (B3NATIVE_FX_HALFRES only): the layer's target and the linear depth, once
        ms_make();   // (B3VITA_MSAA only): the target, the depth, the descriptors and the start probe, once
        dq_init();   // (B3VITA_DYNQ only): the level ladder from what init made
        if (gpu_notify_) {   // the GPU's time a frame from fragment notifications (B3VITA_GPU_NOTIFY, default on)
            gnote_ = sceGxmGetNotificationRegion();
            if (gnote_) {
                for (int k = 0; k < kNotes; ++k) gnote_[k] = 0;
                gpu_th_ = std::thread([this] { gpu_watch(); });
            } else gpu_notify_ = false;
        }
        if (upq_on_) {   // the upload-job queue (include/b3gfx/upload_jobs.h)
            b3gfx::upload::Hooks hk;
            hk.dev = this;
            hk.q = &upq_;
            hk.self = this;
            hk.here = [](void* self) { return static_cast<GxmDevice*>(self)->upq_here(); };
            hk.run = [](void* self) { static_cast<GxmDevice*>(self)->upq_run(); };
            b3gfx::upload::g_hooks = hk;
        }
        std::printf("[b3gfx] GXM device: %dx%d, shaders compiled (%s)\n", kW, kH, sceShaccCgGetVersionString());
        if (b3vita_boot_t) b3vita_boot_t("GXM init done");
        std::fflush(stdout);
        return true;
    }
    // ---- Upload jobs (B3VITA_GXM_UPQ, default 1; 0: the calls run at once) -------------------------------------------
    // Jobs queued through include/b3gfx/upload_jobs.h run in order on the render thread at the top of its next device call
    // that draws or touches resources; each is the update_* call it stands for. A job with a stale id is dropped and counted.
    const bool upq_on_ = [] { const char* e = std::getenv("B3VITA_GXM_UPQ"); return !(e && *e == '0'); }();
    b3gfx::upload::Queue upq_;
    std::atomic<bool> upq_owned_{false};
    std::thread::id upq_owner_{};
    bool upq_running_ = false;
    std::uint64_t upq_jobs_ = 0, upq_bytes_ = 0, upq_runs_ = 0, upq_dropped_ = 0, upq_last_jobs_ = 0, upq_last_bytes_ = 0, upq_last_runs_ = 0;
    std::uint64_t upq_last_frames_ = 0;
    void upq_claim() {   // the render thread: the first one to draw a frame
        if (upq_on_ && !upq_owned_.load(std::memory_order_relaxed)) {
            upq_owner_ = std::this_thread::get_id();
            upq_owned_.store(true, std::memory_order_release);
        }
    }
    bool upq_here() const { return !upq_owned_.load(std::memory_order_acquire) || std::this_thread::get_id() == upq_owner_; }
    void upq_run() {
        if (!upq_on_ || upq_running_) return;
        if (!upq_.take()) return;
        upq_running_ = true;
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        ++upq_runs_;
        for (const b3gfx::upload::Job& j : upq_.running()) {
            const void* d = upq_.payload(j);
            ++upq_jobs_;
            upq_bytes_ += j.bytes;
            if (j.kind == b3gfx::upload::Kind::kTexture) {
                TextureId id = j.id;
                if (id >= textures_.size()) {
                    ++upq_dropped_;
                    continue;
                }
                update_texture(id, j.w, j.h, static_cast<const std::uint8_t*>(d));
            } else {
                BufferId id = j.id;
                if (id >= buffers_.size()) {
                    ++upq_dropped_;
                    continue;
                }
                update_buf(id, d, j.bytes);
            }
        }
        upq_.release();
        upq_running_ = false;
    }
    void upq_line() {
        if (!upq_on_) return;
        const double n = double(std::max<std::uint64_t>(1, frames_ - upq_last_frames_));
        std::printf("[b3gfx] WP-A upload jobs (B3VITA_GXM_UPQ 1): %.1f jobs a frame (%.1f KB) in %.2f runs; %llu queued in all, %llu dropped\n",
                    double(upq_jobs_ - upq_last_jobs_) / n, double(upq_bytes_ - upq_last_bytes_) / n / 1024.0,
                    double(upq_runs_ - upq_last_runs_) / n, (unsigned long long)upq_.queued(), (unsigned long long)upq_dropped_);
        upq_last_jobs_ = upq_jobs_;
        upq_last_bytes_ = upq_bytes_;
        upq_last_runs_ = upq_runs_;
        upq_last_frames_ = frames_;
    }

    const char* driver_name() const override { return "gxm"; }
    int msaa() const override { return ms_active(); }   // (MSAA, b3gfx_gxm_msaa.inc: 1 unless B3VITA_MSAA is on)
    const char* present_mode_name() const override { return "vsync"; }
    int frames_in_flight() const override { return nbufs_ - 1; }
    void wait_swapchain() override {}
    unsigned resource_epoch() const override { return epoch_; }
    Stats take_stats() override { Stats s = stats_; stats_ = {}; return s; }

    // The resource calls are the perf log's upload stage
    BufferId create_vertex_buffer(const Vertex* v, std::size_t count) override { LfRes lf_r(this); upq_run(); b3rmark::M rm_up(b3rmark::kUpload); B3PERF_SCOPE(kUpload); return make_buf(v, count * sizeof(Vertex)); }
    BufferId create_index_buffer(const std::uint32_t* idx, std::size_t count) override { LfRes lf_r(this); upq_run(); b3rmark::M rm_up(b3rmark::kUpload); B3PERF_SCOPE(kUpload); return make_buf(idx, count * 4); }
    void update_vertex_buffer(BufferId& id, const Vertex* v, std::size_t count) override { LfRes lf_r(this); upq_run(); b3rmark::M rm_up(b3rmark::kUpload); B3PERF_SCOPE(kUpload); update_buf(id, v, count * sizeof(Vertex)); }
    void update_index_buffer(BufferId& id, const std::uint32_t* idx, std::size_t count) override { LfRes lf_r(this); upq_run(); b3rmark::M rm_up(b3rmark::kUpload); B3PERF_SCOPE(kUpload); update_buf(id, idx, count * 4); }

    TextureId create_texture(const std::vector<TextureLevel>& levels) override {
        LfRes lf_r(this);
        upq_run();
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        if (levels.empty() || levels[0].w <= 0 || levels[0].h <= 0 || !levels[0].rgba) return kNone;
        Tex t;
        if (!make_tex_mips(t, levels) && !make_pal(t, {levels[0].rgba}, levels[0].w, levels[0].h, 0) &&
            !make_tex(t, levels[0].w, levels[0].h, levels[0].rgba))
            return kNone;
        t.given = std::uint8_t(std::min<std::size_t>(levels.size(), 255));
        hud_box_set(t, levels[0].rgba, levels[0].w, levels[0].h);   // (B3VITA_GPU_HUDTRIM only)
        textures_.push_back(t);
        return TextureId(textures_.size() - 1);
    }
    void update_texture(TextureId& id, int w, int h, const std::uint8_t* rgba) override {
        LfRes lf_r(this);
        upq_run();
        if (w <= 0 || h <= 0 || !rgba) return;
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        const std::uint64_t su_t = su_mode_ ? now_ns() : 0;   // B3VITA_GXM_SAMEUP (b3gfx_gxm_rcpu.inc)
        if (su_mode_ && id != kNone && id < textures_.size()) {
            const Tex& x = textures_[id];
            if (x.w == w && x.h == h && !x.pal && !x.ref) {   // (the in-place branch below, without a referenced image)
                if (su_same(true, id, rgba, std::size_t(w) * std::size_t(h) * 4)) {
                    if (zc_on_) ++zc_copied_;
                    su_[1].ns += now_ns() - su_t;
                    return;   // (the same texels: nothing written)
                }
            } else
                su_drop(true, id);
        }
        if (id != kNone && id < textures_.size() && textures_[id].w == w && textures_[id].h == h && !textures_[id].pal &&
            (!textures_[id].ref || zc_unref(textures_[id]))) {   // a referenced texture back to its own memory first
            upload_tex(textures_[id], rgba);
            if (su_t) su_[1].ns += now_ns() - su_t;
            if (zc_on_) ++zc_copied_;
            return;
        }
        Tex t;
        if (!make_tex(t, w, h, rgba)) return;
        if (zc_on_) ++zc_copied_;
        if (id != kNone && id < textures_.size()) {
            if (textures_[id].ref) zc_retire(std::move(textures_[id].ref));
            textures_[id] = t;
        } else {
            textures_.push_back(t);
            id = TextureId(textures_.size() - 1);
        }
    }
    // ---- update_texture_ref: the texels sampled in place (the movie worker's linear image in a zc block) ----------------
    // Same descriptor as make_tex's. The image is held (Tex::ref) while the texture names it, then until the frame that
    // replaced it has been shown (zc_hold_). A copy into a referenced texture first moves it back to pool memory (zc_unref).
    // B3NATIVE_MOVIE_ZEROCOPY_CHECK=N: every Nth such frame drawn offscreen referenced and copied, byte-compared.
    const bool zc_on_ = b3host::movie_zerocopy() > 0;
    struct ZcHold { std::uint64_t frame; std::shared_ptr<const void> keep; };
    std::deque<ZcHold> zc_hold_;
    std::uint64_t zc_refs_ = 0, zc_same_ = 0, zc_copied_ = 0, zc_held_max_ = 0, zc_frames_ = 0;
    unsigned zc_check_runs_ = 0, zc_check_bad_ = 0;
    std::uint64_t zc_last_line_ = 0;
    void zc_retire(std::shared_ptr<const void> keep) {
        if (!keep) return;
        zc_hold_.push_back(ZcHold{frames_ + 1, std::move(keep)});   // (the frame being recorded may have drawn it)
        zc_held_max_ = std::max<std::uint64_t>(zc_held_max_, zc_hold_.size());
    }
    void zc_release() {
        const std::uint64_t shown = g_frame_shown.load(std::memory_order_acquire);
        while (!zc_hold_.empty() && zc_hold_.front().frame <= shown) zc_hold_.pop_front();
    }
    bool zc_unref(Tex& x) {   // a referenced texture back to its own pool memory (the texels written by the caller next)
        std::uint8_t* m = x.own ? x.own : static_cast<std::uint8_t*>(pool_.alloc(4u * unsigned(x.w) * unsigned(x.h), 128));
        if (!m) return false;
        zc_retire(std::move(x.ref));
        x.ref.reset();
        x.mem = m;
        x.own = nullptr;
        x.stride = unsigned(x.w);
        if (sceGxmTextureInitLinear(&x.t, x.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(x.w), unsigned(x.h), 0) < 0) return false;
        sceGxmTextureSetMinFilter(&x.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&x.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        x.var_made = 0;
        x.car_made = false;
        x.swz = false;
        x.ag.reset();
        ++x.pre_ver;
        return true;
    }
    void update_texture_ref(TextureId& id, int w, int h, const std::uint8_t* rgba, std::shared_ptr<const void> keep, std::uint8_t amin) override {
        LfRes lf_r(this);
        upq_run();   // (the order of the queued jobs kept)
        if (id != kNone) su_drop(true, id);   // another image (its kept copy goes)
        if (!zc_on_ || !keep || w <= 0 || h <= 0 || !rgba || (w & 7) != 0 || (reinterpret_cast<std::uintptr_t>(rgba) & 15u) != 0 ||
            !zc::owns(rgba, std::size_t(w) * std::size_t(h) * 4u)) {
            update_texture(id, w, h, rgba);
            return;
        }
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        zc_release();
        const bool have = id != kNone && id < textures_.size();
        Tex t;
        if (have) {
            Tex& x = textures_[id];
            if (x.ref && x.mem == rgba && x.w == w && x.h == h) {   // the same image again (never rewritten while held)
                ++zc_same_;
                return;
            }
            if (x.w == w && x.h == h && !x.pal && !x.swz) {
                t.own = x.ref ? x.own : x.mem;   // (its pool memory kept for a later copy)
                t.amin = std::min(x.amin, amin);   // (as upload_tex: a bound of the old and new texels)
            } else
                t.amin = amin;
            t.pre_ver = x.pre_ver + 1;   // decisions made again
            if (x.ref) zc_retire(std::move(x.ref));
        } else
            t.amin = amin;
        t.w = w;
        t.h = h;
        t.stride = unsigned(w);
        t.mem = const_cast<std::uint8_t*>(rgba);   // (read only: the GPU's mapping is too)
        if (sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), 0) < 0) {
            if (have) textures_[id].ref.reset();   // (retired above)
            update_texture(id, w, h, rgba);
            return;
        }
        sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        t.pal = t.swz = false;
        t.ref = std::move(keep);
        ++zc_refs_;
        if (have) textures_[id] = std::move(t);
        else {
            textures_.push_back(std::move(t));
            id = TextureId(textures_.size() - 1);
        }
    }
    // B3NATIVE_MOVIE_ZEROCOPY_CHECK=N: this frame drawn offscreen with each referenced texture as it is and as a pool copy,
    // byte for byte; the images' alpha against the bound given
    void zc_check(const FrameParams& fp, const Items& items) {
        std::vector<TextureId> ids;
        items.each([&](std::size_t, const DrawItem& it) {
            if (it.texture != kNone && it.texture < textures_.size() && textures_[it.texture].ref &&
                std::find(ids.begin(), ids.end(), it.texture) == ids.end())
                ids.push_back(it.texture);
        });
        if (ids.empty() || ++zc_frames_ % std::uint64_t(zc::check_every()) != 1u % std::uint64_t(zc::check_every())) return;
        std::vector<std::uint8_t> a, b;
        const bool ok_a = draw_offscreen(kW, kH, fp, items, a);
        std::vector<Tex> saved;
        bool alpha_ok = true, made = true;
        for (std::size_t k = 0; k < ids.size(); ++k) {
            Tex& x = textures_[ids[k]];
            saved.push_back(x);
            const std::size_t bytes = std::size_t(x.w) * std::size_t(x.h) * 4u;
            if (zc_scratch_.size() <= k) zc_scratch_.resize(k + 1, {nullptr, 0});
            if (zc_scratch_[k].second < bytes) zc_scratch_[k] = {static_cast<std::uint8_t*>(pool_.alloc(unsigned(bytes), 128)), bytes};
            if (!zc_scratch_[k].first) { made = false; break; }
            std::memcpy(zc_scratch_[k].first, x.mem, bytes);
            alpha_ok = alpha_ok && alpha_min(x.mem, std::size_t(x.w) * std::size_t(x.h)) >= x.amin;
            Tex c = x;
            c.ref.reset();
            c.mem = zc_scratch_[k].first;
            sceGxmTextureInitLinear(&c.t, c.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(c.w), unsigned(c.h), 0);
            sceGxmTextureSetMinFilter(&c.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&c.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            c.var_made = 0;
            c.car_made = false;
            ++c.pre_ver;
            x = c;
        }
        const bool ok_b = made && draw_offscreen(kW, kH, fp, items, b);
        for (std::size_t k = 0; k < saved.size(); ++k) {
            saved[k].var_made = 0;   // (made again from the descriptor)
            saved[k].car_made = false;
            ++saved[k].pre_ver;
            textures_[ids[k]] = saved[k];
        }
        std::size_t differ = 0;
        for (std::size_t i = 0; ok_a && ok_b && i < a.size() && i < b.size(); ++i) differ += a[i] != b[i];
        ++zc_check_runs_;
        if (differ || !alpha_ok || !ok_a || !ok_b) ++zc_check_bad_;
        std::printf("[gxm] FE-8 zero-copy check frame %llu: %zu referenced textures, frame bytes %s (%zu differ), alpha %s; %u of %u checks bad\n",
                    (unsigned long long)frames_, ids.size(), !ok_a || !ok_b ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ,
                    alpha_ok ? "ok" : "BELOW THE BOUND", zc_check_bad_, zc_check_runs_);
        std::fflush(stdout);
    }
    std::vector<std::pair<std::uint8_t*, std::size_t>> zc_scratch_;
    void zc_line() {   // every 1800 frames while referenced textures were made or blocks asked for
        const bool tried = zc_refs_ != 0 || zc::refused.load() + zc::low_mem.load() + zc::map_failed.load() + zc::heap_made.load() + zc::block_made.load() != 0;
        if (!zc_on_ || (!tried && zc_last_line_ == 0) || frames_ % 1800 != 0) return;
        zc_last_line_ = frames_;
        const b3host::MovieImagePool& ip = b3host::movie_image_pool();
        std::printf("[gxm] FE-8 zero copy (B3NATIVE_MOVIE_ZEROCOPY %d, clean %s): %llu pictures referenced, %llu the same again, %llu copied "
                    "(since start); %zu images held for the GPU now (at most %llu); blocks %zu of %d (refused %llu, low memory %llu, map "
                    "failed %llu); images %llu in blocks, %llu on the heap; cleans %llu ok, %llu failed\n",
                    b3host::movie_zerocopy(), zc::clean_mode() ? "dmac" : "none", (unsigned long long)zc_refs_, (unsigned long long)zc_same_,
                    (unsigned long long)zc_copied_, zc_hold_.size(), (unsigned long long)zc_held_max_, zc::blocks(), zc::pool_cap(),
                    (unsigned long long)zc::refused.load(), (unsigned long long)zc::low_mem.load(), (unsigned long long)zc::map_failed.load(),
                    (unsigned long long)ip.made.load(), (unsigned long long)ip.heap.load(), (unsigned long long)ip.cleaned.load(),
                    (unsigned long long)ip.unclean.load());
        std::printf("[gxm] FE-10 zero copy (B3NATIVE_MOVIE_ZEROCOPY_SRC %s): blocks made %llu from the heap (%llu given back), %llu memblocks; "
                    "heap mapping %s; OWN-A3 heap blocks refused %llu (floor %d MB, at most %d)\n", zc::src_name(),
                    (unsigned long long)zc::heap_made.load(), (unsigned long long)zc::heap_freed.load(), (unsigned long long)zc::block_made.load(),
                    zc::heap_bad ? "REFUSED" : "ok", (unsigned long long)zc::heap_low.load(), zc::heap_free_mb(), zc::heap_max());
        // The uncached blocks (cdram / phy): made, given back, refused; pictures published without a clean
        std::printf("[gxm] FE-11 zero copy (B3NATIVE_MOVIE_ZEROCOPY_SRC %s): blocks made %llu in CDRAM, %llu in the uncached arena (%llu given "
                    "back; refused: CDRAM %llu, arena %llu; CDRAM mapping %s); %llu pictures uncached (no clean); first dmac clean error 0x%08X\n",
                    zc::src_name(), (unsigned long long)zc::cdram_made.load(), (unsigned long long)zc::phy_made.load(),
                    (unsigned long long)zc::nc_freed.load(), (unsigned long long)zc::cdram_low.load(), (unsigned long long)zc::phy_low.load(),
                    zc::cdram_bad ? "REFUSED" : "ok", (unsigned long long)zc::nc_cleans.load(), unsigned(zc::dmac_err.load()));
        std::fflush(stdout);
    }
    void reserve_pool() override {   // Device::reserve_pool (b3gfx.h)
        static const unsigned mb = [] { const char* e = std::getenv("B3VITA_POOL_RESERVE_MB"); return e && *e ? unsigned(std::clamp(std::atoi(e), 0, 32)) : 0u; }();
        if (!mb) return;
        const std::uint64_t t0 = now_ns();
        const int r = pool_.reserve(mb << 20);
        std::printf("[b3gfx] FIRST-USE F8 pool reserve (B3VITA_POOL_RESERVE_MB %u) at the load's end: %s (%.1f ms); pool %zu KB in blocks\n", mb,
                    r == 2 ? "a block opened" : r == 1 ? "room already" : "refused", double(now_ns() - t0) / 1e6, pool_.bytes() >> 10);
        std::fflush(stdout);
    }
    void clear_resources() override {
        upq_run();   // the jobs queued before the clear run before it
        ++epoch_;
        sceGxmFinish(ctx_);
        zc_hold_.clear();     // the GPU is done with every image
        zc_scratch_.clear();  // (pool memory, released below)
        mc_jobs_.clear();     // no conversion queued for a texture gone
        dr_reset();           // the dynamic buffers' copies go with the pool
        su_clear();           // the kept copies with them
        buffers_.clear();
        textures_.clear();
        car_idx_.clear();   // (PAINT-TEX: their indices were pool memory)
        vmin_.clear();
        ats_clear();     // (its index arrays are pool memory)
        shadow_.clear();
        shadow_total_ = 0;
        // Pool pointers cached in members go with the pool, so the next use remakes them (else they name freed memory the
        // next pool hands out again). The car_select memo and the alpha-test answers start over too (they hold Tex pointers).
        bo_grid_ = nullptr;
        for (auto& p : bo_idx_) p = nullptr;
        bo_cur_idx_ = nullptr;
        for (auto& p : br_idx_) p = nullptr;
        br_cur_idx_ = nullptr;
        for (HzaSlot& s : hza_) s = HzaSlot{};
        ++cs_epoch_;
        if (++rd_gen_ == 0) ++rd_gen_;
        pool_.release();
        fixed_ok_ = false;
        // the fixed geometry and the white texture live in the pool too: made again
        Corner* c = static_cast<Corner*>(pool_fixed(4 * sizeof(Corner) + 16));
        if (c) {
            c[0] = {0.f, 0.f};
            c[1] = {2.f, 0.f};
            c[2] = {0.f, 2.f};
            corners_ = c;
            tri_idx_ = reinterpret_cast<std::uint16_t*>(c + 4);
            tri_idx_[0] = 0;
            tri_idx_[1] = 1;
            tri_idx_[2] = 2;
        }
        static const std::uint8_t white[4] = {255, 255, 255, 255};
        make_tex(white_, 1, 1, white);
    }

    // The scene (the GS frame) into `cs` (w x h) with depth `ds`, on render target `rt`. `mode` 0: the whole scene;
    // 1: its 3D alone (low-size target); 2: the 2D stage alone over `under` (the low-size 3D, upscaled) instead of the clear
    void scene_pass(SceGxmRenderTarget* rt, SceGxmColorSurface* cs, SceGxmDepthStencilSurface* ds, int w, int h,
                    const FrameParams& fp, const Items& items, int mode = 0, const SceGxmTexture* under = nullptr,
                    SceGxmSyncObject* sync = nullptr, float merge_k = 1.0f) {
        // mode 3: mode 2 drawn straight into the display buffer (`cs`, sync `sync`), then the x merge_k present in the tile;
        // mode 4: the one-scene frame: 3D, the rest of the 2D stage and the present in one scene into the display buffer
        const bool two_d = mode == 2 || mode == 3;
        mc_run();   // the movie pictures' GPU conversions queued (their own scenes, before this one)
        cur_w_ = w;
        cur_h_ = h;
        in_scene_ = true;
        struct Out { bool& f; ~Out() { f = false; } } out{in_scene_};
        b3perf::Scope cmd_scope(b3perf::kCmdScene);   // the scene's recording (its 2D stage: kCmdOverlay)
        b3perf::count(b3perf::kPasses);
        // 2D-only scenes have no depth surface (B3VITA_GPU_2DNODS, default 1). Each item's phase is found in one walk
        // (phase_of, B3VITA_GXM_PHASE1, default 1); a 2D-only pass collects only the 2D draws.
        static const bool phase1 = [] { const char* e = std::getenv("B3VITA_GXM_PHASE1"); return !(e && *e == '0'); }();
        bool ov_z = false;
        std::uint64_t dpt = dsp_pass_t();   // the pass's own phases (B3VITA_GXM_DRAWPROF_SPLIT=2)
        {
            b3rmark::M rm_walk(b3rmark::kSceneWalk);
            for (auto& b : bucket_) b.clear();
            g19_check_begin(two_d);   // B3VITA_GXM_OFFCULL_VERIFY's pass (b3gfx_gxm_gpu19.inc)
            if (phase1) {
                items.each([&](std::size_t k, const DrawItem& it) {   // (both spans, in list order)
                    const std::uint32_t i = std::uint32_t(k);
                    if (it.overlay) {
                        bucket_[6].push_back(i);
                        ov_z = ov_z || it.overlay_ztest || it.overlay_zwrite;
                        return;
                    }
                    if (!two_d && !g19_cut(fp, it)) bucket_[phase_of(it)].push_back(i);   // (B3VITA_GXM_OFFCULL: beyond the frame)
                });
                // B3VITA_GXM_PHASE1_CHECK=<n>: every n-th live 3D pass each item's phase_of against in_phase's five tests
                static const int pcheck = [] { const char* e = std::getenv("B3VITA_GXM_PHASE1_CHECK"); return e ? std::max(0, std::atoi(e)) : 0; }();
                if (pcheck > 0 && !two_d && live_pass_ && frames_ % std::uint64_t(pcheck) == 0) {
                    std::uint64_t bad = 0;
                    for (const DrawItem& it : items) {
                        if (it.overlay) continue;
                        const int p = phase_of(it);
                        for (int phase : {0, 1, 3, 4, 5}) bad += in_phase(it, phase) != (phase == p);
                    }
                    ++phase_checks_;
                    phase_items_ += items.size();
                    phase_bad_ += bad;
                    if (bad || phase_checks_ % 300 == 1)
                        std::printf("[b3gfx] WP-K phase walk check (B3VITA_GXM_PHASE1_CHECK %d): %llu passes, %llu items: %llu differ%s\n", pcheck,
                                    (unsigned long long)phase_checks_, (unsigned long long)phase_items_, (unsigned long long)phase_bad_,
                                    bad ? ": DIFFERS" : "");
                }
            } else
                for (std::uint32_t i = 0; i < std::uint32_t(items.size()); ++i) {
                    const DrawItem& it = items[i];
                    if (it.overlay) { bucket_[6].push_back(i); continue; }
                    if (g19_cut(fp, it)) continue;
                    for (int phase : {0, 1, 3, 4, 5})
                        if (in_phase(it, phase)) bucket_[phase].push_back(i);
                }
        }
        g19_check_end(fp);
        dpt = dsp_add(kDspPWalk, dpt);
        // The 720 present (the 3D picture copied 1:1): point-sampled, depth surface kept (o5_present)
        const bool o5p = o5_present(mode, under, w, h);
        // B3NATIVE_FX_HALFRES (b3gfx_gxm_fxhalf.inc): this pass splits around the post-fog effects' layer; its first scene
        // then takes the force-stored linear depth in place of ds
        const bool hr = hr_env_ > 0 && mode == 4 && hr_pick(fp, items, rt, ds, sync, w, h);
        const bool nods = two_d && nods2d_ > 0 && fast_ && !gpu5_off_ && !(phase1 ? ov_z : any_ztest_overlay(items)) && !reproj_draw_ &&   // (the warp tests depth)
                          !(o5p && o5ds_on());
        b3rmark::M rm_scene(b3rmark::kBegin3d);
        sceGxmBeginScene(ctx_, 0, rt, nullptr, nullptr, sync, cs, hr ? &hr_ds_st_ : nods ? nullptr : ds);
        if (sc_on_ && live_pass_)   // the target's settings (once a kind)
            sc_meta(reproj_draw_ ? kScReproj : mode == 0 ? kScWhole : mode == 1 ? kSc3d : mode == 2 ? kSc2d : mode == 3 ? kScPresent : kScOne, rt, cs,
                    nods ? nullptr : ds, w, h);
        rm_scene.to(b3rmark::kSceneSetup);
        state_forget();
        g2_st_scene_ = !nods && !st_surfs_.empty() && ds_stencil(ds);   // this scene's depth has a stencil (PUNCH 3 exact)
        if (g2_st_scene_) st_set(0, 0);
        ++car_scene_;   // a new car block at the scene's first car
        set_full_viewport();
        const float inv = fp.present_scale > 0 ? 1.0f / fp.present_scale : 1.0f;
        const float cc[4] = {fp.clear[0] * inv, fp.clear[1] * inv, fp.clear[2] * inv, 0.0f};
        // The 2D stage's draws classified first (cull2d: no-op draws, draws under an opaque full-screen one)
        if (prep2d_) {}   // classified once for the frame (draw_frame: the 3D scene draws the 2D's first low2d_n_)
        else if (mode != 1 && mode != 4) {   // (mode 4 only with prep2d_: draw_frame)
            B3PERF_SCOPE(kGfx2d);   // the 30 mode's (and an unmerged frame's) 2D classify
            cull2d_prepare(items, two_d);
        }
        else { o2d_.clear(); under_hidden_ = false; }
        if (two_d && under) {
            const float one[4] = {1, 0, 0, 0};
            if (probe3_ == 3) {   // B3VITA_GXM_PROBE=3 (a measurement): no upscale
                const float black[4] = {0, 0, 0, 0};
                clear(black);
            } else if (!under_hidden_) {
                if (reproj_draw_) reproj_warp(fp, under);
                else if (o5p && o5pt_on()) {   // 1:1, point-sampled (an exact copy)
                    SceGxmTexture pt = *under;
                    sceGxmTextureSetMinFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
                    sceGxmTextureSetMagFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
                    if (!zb_fold_copy(&pt) && !bl_copy(&pt)) fullscreen(copy_f_, BlendKey{}, "scale", one, &pt, false);   // (or the fold / the bloom's)
                } else if (!zb_fold_copy(under) && !bl_copy(under)) fullscreen(copy_f_, BlendKey{}, "scale", one, under, false);
                if (!reproj_draw_) zb_composite();   // the zoom blur over the 3D, before the 2D (none after a fold)
            }
        } else if (bo_scene_) bo_ring();   // BLURONE: the display buffer's 3D kept (its tiles loaded), the composite over the ring
        else clear(cc);
        float ld[3] = {fp.light_dir[0], fp.light_dir[1], fp.light_dir[2]};
        const float ll = std::sqrt(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
        if (ll > 0) for (float& v : ld) v /= ll;
        line_width_ = std::max(1.0f, float(h) / 448.0f);
        fog_tab_ = fog_table(fp.fog);
        const bool ub_scene = ub_mode_ && !two_d;   // a scene with 3D
        if (ub_scene) ub_scene_begin(fp, ld);
        // B3VITA_GPU_SKYLATE: the sky drawn after the opaque phase's leading run of plain opaque draws
        const bool skylate = !two_d && sky_late_on() && !bucket_[0].empty();
        // B3VITA_GPU_MSFLUSH=<n>: a scene with 3D kicks its vertex work every n draws
        msf_scene_ = !two_d && msf_n_ > 0 && msf_state_ != 2 && !msf_off_ && fast_ && !ub_scene;
        msf_at_ = draws_;
        bool sky_done = false;
        auto draw_sky = [&] {   // the sky's items (phase 0) at this point, in list order
            sky_done = true;
            if (skip_phase_ == 0) return;   // (probe 2 / 4: no sky)
            cur_phase_ = 0;
            for (const std::uint32_t i : bucket_[0]) {
                q_draw(fp, items[i], ld);
                if (msf_sky_ && msf_scene_) msf_tick();   // (B3VITA_GPU_MSFLUSH_SKY)
            }
            cur_phase_ = 1;
        };
        rm_scene.to(b3rmark::kScene3d);
        dpt = dsp_add(kDspPBegin, dpt);
        for (int phase = 0; phase < 7; ++phase) {
            q_flush(fp, ld);   // an instanced run never spans two phases (nor the specular pass or the 2D stage)
            rd_scope_ = false;   // phase 1's kept alpha-test answers end with its last queued draw
            if (msfp_mask_ && !two_d) msfp_phase(phase);   // (B3VITA_GPU_MSFLUSH_PHASE)
            if (phase == 6) sun_phase6(fp, mode, two_d, under != nullptr);   // FX-1: the sun's query / sprites before the 2D stage
            if (phase == 6 && mode == 4 && zb_hold_one_ && live_pass_ && !two_d) zb_pass(2, -1, &zb_tex_[1], zb_blend());   // (HOLD 2)
            if (rr_on_ && rr_phase(fp, ld, phase, mode)) continue;   // drawn from the tick frame's record (b3gfx_gxm_pre.inc)
            if ((mode == 1 && phase == 6 && !low2d_n_) || (two_d && phase != 6)) continue;   // (the 2D's leading layers at 720)
            if (phase == 0 && skylate) continue;   // drawn inside phase 1 below
            if (phase == 2 && cen_stop_) break;   // B3VITA_GPU_SPEC_CENSUS (b3gfx_gxm_dtrg.inc): the census pass ends after phase 1
            if (phase == skip_phase_ && !two_d) continue;   // B3VITA_GXM_PROBE=2 (a measurement)
            cur_phase_ = phase;
            const bool alate = phase == 1 && !two_d && alate_on();
            if (phase == 1 && (skylate || alate)) {   // (the alpha-tested draws after each run of plain draws)
                if (alate && g2_phase1(fp, items, ld, skylate, sky_done, draw_sky)) continue;   // (b3gfx_gxm_punch.inc)
                std::uint32_t run = 0;
                defer_.clear();
                if (alate) rd_scope_begin();   // B3VITA_GXM_REC_DEDUP: the alpha-test answers kept for draw_item
                auto flush = [&] {
                    for (const std::uint32_t j : defer_)
                        if (!ats_draw(fp, items[j], ld)) q_draw(fp, items[j], ld);   // split by triangle (B3VITA_GPU_ATSPLIT)
                    alate_moved_ += defer_.size();
                    defer_.clear();
                };
                for (const std::uint32_t& i : bucket_[1]) {
                    rd_pf(items, bucket_[1], i);   // B3VITA_GXM_REC_DEDUP: walk-order prefetch
                    const bool plain = sky_late_plain(items[i]);
                    if (!plain && alate) flush();   // (before the sky: it lands only where no draw wrote depth)
                    if (skylate && !sky_done && !plain) {
                        draw_sky();
                        sky_run_ += run;
                    }
                    if (skylate && !sky_done) ++run;
                    if (alate && plain && [&] { WalkScope ws(this, kDspWDisc); return item_discards(items[i]); }()) {   // (timed)
                        defer_.push_back(i);
                        continue;
                    }
                    q_draw(fp, items[i], ld);
                    if (msf_scene_) msf_tick();
                }
                if (alate) {
                    flush();
                    ++alate_scenes_;
                }
                if (skylate) {
                    if (!sky_done) {
                        draw_sky();
                        sky_run_ += run;
                    }
                    sky_p1_ += bucket_[1].size();
                    sky_moved_ += bucket_[0].size();
                    ++sky_scenes_;
                }
                continue;
            }
            if (phase == 2) {   // the full-screen specular: Cd + Cs Ad, frame alpha kept
                if (fp.specular[0] <= 0 && fp.specular[1] <= 0 && fp.specular[2] <= 0) continue;
                if (cg_skip_pass(23)) continue;   // (B3VITA_GPU_CRASHSPLIT_SET 23: a measurement)
                const float c[4] = {fp.specular[0], fp.specular[1], fp.specular[2], 0};
                BlendKey sb = blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ONE,
                                    SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE);
                rl5_spec_key(sb);   // B3VITA_GPU_SPEC_RGB: the alpha (ZERO, ONE) = Ad not written back
                // B3VITA_GPU_SPEC_DEPTH=1: the quad at z = 0 tested LESS, no depth write (rejected on sky-only depth-0 pixels)
                fullscreen(spec_f_, sb, "colour", c, nullptr, sd_spec_z());
                continue;
            }
            if (phase == 6) {   // the 2D stage, in list order, with its scissor
                b3perf::Scope overlay_scope(b3perf::kCmdOverlay);
                bool clipped = false;
                std::size_t oi = 0, li = 0;
                for (const std::uint32_t i : bucket_[6]) {
                    const DrawItem& it = items[i];
                    const bool at_low = li++ < low2d_n_;   // drawn in the 720 3D scene (mode 1), not here
                    if (mode != 4 && (mode == 1 ? !at_low : at_low)) { ++oi; continue; }   // (mode 4: every 2D draw, in order)
                    if (oi < o2d_.size() && o2d_[oi++]) continue;   // culled (no pixel changes)
                    if (it.gs_test == b3gfx::kHudBlur2dTest && it.index_count == 0) continue;   // FX-1: the map blur's marker (nothing drawn)
                    if (probe3_ == 1) continue;   // probe 3: no 2D draws
                    if (hudtrim_live()) {   // the scissor and the texture's box as one clip (b3gfx_gxm_hudtrim.inc)
                        int sc[4], r[4];
                        const bool has_sc = it.scissor[2] > it.scissor[0] && it.scissor[3] > it.scissor[1];
                        if (has_sc) {
                            sc[0] = std::max(0, int(std::floor(it.scissor[0] * w + 0.5f)));
                            sc[1] = std::max(0, int(std::floor(it.scissor[1] * h + 0.5f)));
                            sc[2] = std::min(w, int(std::floor(it.scissor[2] * w + 0.5f)));
                            sc[3] = std::min(h, int(std::floor(it.scissor[3] * h + 0.5f)));
                            if (sc[2] <= sc[0] || sc[3] <= sc[1]) continue;
                        }
                        const int k = hudtrim_clip(it, w, h, has_sc ? sc : nullptr, r);
                        if (k == 2) continue;
                        if (k == 1) {
                            set_clip(unsigned(r[0]), unsigned(r[1]), unsigned(r[2]), unsigned(r[3]));
                            clipped = true;
                        } else if (has_sc) {
                            set_clip(unsigned(sc[0]), unsigned(sc[1]), unsigned(sc[2] - 1), unsigned(sc[3] - 1));
                            clipped = true;
                        } else if (clipped) {
                            set_clip(0, 0, unsigned(w - 1), unsigned(h - 1));
                            clipped = false;
                        }
                    } else if (it.scissor[2] > it.scissor[0] && it.scissor[3] > it.scissor[1]) {
                        const int x0 = std::max(0, int(std::floor(it.scissor[0] * w + 0.5f))), y0 = std::max(0, int(std::floor(it.scissor[1] * h + 0.5f)));
                        const int x1 = std::min(w, int(std::floor(it.scissor[2] * w + 0.5f))), y1 = std::min(h, int(std::floor(it.scissor[3] * h + 0.5f)));
                        if (x1 <= x0 || y1 <= y0) continue;
                        set_clip(unsigned(x0), unsigned(y0), unsigned(x1 - 1), unsigned(y1 - 1));
                        clipped = true;
                    } else if (clipped) {
                        set_clip(0, 0, unsigned(w - 1), unsigned(h - 1));
                        clipped = false;
                    }
                    if (cg_slot_ == 13 && live_pass_) {   // (B3VITA_GPU_CRASHSPLIT: a measurement)
                        if (cg_vonly_) cg_vonly_draw(fp, it, ld);   // (B3VITA_GPU_CRASHSPLIT_VONLY)
                        continue;
                    }
                    draw_item(fp, it, ld);
                }
                if (clipped) set_clip(0, 0, unsigned(w - 1), unsigned(h - 1));
                continue;
            }
            if (phase == 5 && hr) {   // B3NATIVE_FX_HALFRES: scene A to the run, the layer's scene, scene B from the composite on
                hr_phase5(fp, items, ld, rt, cs, sync, w, h, phase1 ? ov_z : any_ztest_overlay(items));
                continue;
            }
            if (fast_) for (const std::uint32_t& i : bucket_[phase]) {
                rd_pf(items, bucket_[phase], i);   // B3VITA_GXM_REC_DEDUP: walk-order prefetch
                q_draw(fp, items[i], ld);
                if (msf_scene_) msf_tick();
            }
            else for (const DrawItem& it : items) if (in_phase(it, phase)) draw_item(fp, it, ld);   // (B3VITA_GXM_FAST=0: a walk per phase)
        }
        q_flush(fp, ld);
        rd_scope_ = false;
        dpt = dsp_add(kDspPLoop, dpt);
        msf_scene_ = false;
        if (ub_scene) ub_scene_end();
        if ((mode == 3 || mode == 4) && probe3_ != 4 && !cg_skip_pass(22)) present_blend(merge_k);   // (measurement windows left out)
        rm_scene.to(b3rmark::kEndScene);
        ta_kick(true);   // B3VITA_GPU_TA_GATE: the frame's first kick waits for the frame before
        if (gpu_notify_ && gnote_ && live_pass_) {   // this scene's own fragment time (by kind: 0 whole, 1 3D, 2 2D, 3 present, 5 one-scene frame)
            // B3VITA_GPU_VNOTE (default 1): a scene with 3D also carries a vertex notification (kind 4), splitting its time into
            // the vertex tail and the fragment work
            const bool vn_on = vnote_ && !two_d;
            const std::uint64_t kv = vn_on ? ++g_submitted_n_ : 0;
            SceGxmNotification vn;
            vn.address = gnote_ + (kv % kNotes);
            vn.value = unsigned(kv);
            const std::uint64_t k = ++g_submitted_n_;
            SceGxmNotification n;
            n.address = gnote_ + (k % kNotes);
            n.value = unsigned(k);
            gt_kick(true);   // (B3VITA_GPU_TRUE)
            sceGxmEndScene(ctx_, vn_on ? &vn : nullptr, &n);
            if (mode == 3 || mode == 4) present_k_[frames_ % 4] = k;   // (B3VITA_GPU_WAITPREV)
            if (mode == 3 || mode == 4 || reproj_draw_) ta_present(k);   // B3VITA_GPU_TA_GATE: the frame's present notification
            {
                const std::uint64_t t = now_ns();
                std::lock_guard<std::mutex> lk(gmu_);
                if (vn_on) {
                    Pending v{kv, t, 0, 4, -1};
                    v.ab = std::uint8_t(ab_par_);   // (B3VITA_GPU_AB)
                    g_pending_.push_back(v);
                }
                Pending f{k, t, reproj_draw_ ? t : mode == 3 ? scene3d_end_ns_ : mode == 4 ? t : 0,
                          reproj_draw_ ? 7 : mode == 1 ? 1 : mode == 2 ? 2 : mode == 3 ? 3 : mode == 4 ? 5 : 0, p4_slot_};   // (7: reprojected)
                f.vfrag = vn_on;
                f.fk = b3rmark::g_kind;   // the frame's kind
                f.cg = reproj_draw_ ? std::int8_t(-1) : cg_tag_;
                f.cgw = cg_win_;   // (B3VITA_GPU_CRASHSPLIT_GV)
                f.gc = gtrue_ && b3live::audio_scene::crash().load(std::memory_order_relaxed);   // the crash row
                f.zb = zbf_frame_ && !reproj_draw_;
                f.tg = ta_engaged_ && ta_frame_ == frames_;   // a gated frame
                f.ab = std::uint8_t(ab_par_);   // (B3VITA_GPU_AB): the frame's parity and number
                f.fr = std::uint32_t(frames_);
                if ((mode == 3 || mode == 4) && !reproj_draw_) f.buf = std::int8_t(back_);   // into the display buffer
                f.pre = gt_pre_ns_;   // (B3VITA_GPU_TRUE; 0 while off)
                gt_pre_ns_ = 0;
                if (reproj_draw_ || mode == 3 || mode == 4) {   // (the frame's present: its first kick, the next frame's anew)
                    f.kick = gt_kick_ns_;
                    gt_kick_ns_ = 0;
                }
                g_pending_.push_back(f);
            }
            gcv_.notify_one();
        } else sceGxmEndScene(ctx_, nullptr, nullptr);
        if (mode < 2) scene3d_end_ns_ = now_ns();   // the GPU timing's start (the 3D's fragment work follows)
        dsp_add(kDspPEnd, dpt);
    }

    // The frame's 3D at the low size (a frame with depth-tested 2D, the World Tour globe, draws at full size)
    bool low_ok(const Items& items) const {
        if (!low_.ok) return false;
        for (const DrawItem& it : items) if (it.overlay && it.overlay_ztest) return false;
        return true;
    }
    // B3VITA_GPU_MERGE (default 1): in low-size frames the 2D + upscale scene and the present are one scene into the
    // display buffer (present_blend scales in the tile). Needs 0 < k <= 2. B3VITA_GXM_SELFTEST compares with the 3-scene path.
    const int merge_ = [] { const char* e = std::getenv("B3VITA_GPU_MERGE"); return e && *e ? std::atoi(e) : 1; }();
    std::uint64_t merged_frames_ = 0;
    unsigned merge_runs_ = 0, merge_bad_ = 0, gpu5_runs_ = 0, gpu5_bad_ = 0, gpu6_runs_ = 0, gpu6_bad_ = 0;
    bool merge_ok(const FrameParams& fp) const { return merge_ > 0 && fp.present_scale > 0.0f && fp.present_scale <= 2.0f; }

    // ---- The 60 FPS mode's present path: skip 2D draws that cannot change a pixel ------------------------------------
    // (1) B3VITA_GPU_2DCULL (default 1): no-op blends, alpha-0 draws, and anything under the stage's last opaque full-screen
    //     draw (unless a later draw reads the frame alpha or any 2D draw tests depth). Gated on B3VITA_GXM_FAST.
    // (2) B3VITA_GPU_2DNODS (default 1): the 2D-only scene without a depth surface.
    // B3VITA_GXM_SELFTEST checks both; B3VITA_GXM_PROBE=3 cycles measurement windows (the picture changes).
    const int cull2d_ = [] { const char* e = std::getenv("B3VITA_GPU_2DCULL"); return e && *e ? std::atoi(e) : 1; }();
    const int nods2d_ = [] { const char* e = std::getenv("B3VITA_GPU_2DNODS"); return e && *e ? std::atoi(e) : 1; }();
    // The 720 present: B3VITA_GPU_O5COPY_POINT (default 1) point-samples the copy (a 1:1 bilinear copy is not exactly the
    // texel); B3VITA_GPU_O5DS (default 1) keeps its depth surface so the layers draw in the same kind of scene.
    const int o5pt_ = [] { const char* e = std::getenv("B3VITA_GPU_O5COPY_POINT"); return e && *e ? std::atoi(e) : 1; }();
    const int o5ds_ = [] { const char* e = std::getenv("B3VITA_GPU_O5DS"); return e && *e ? std::atoi(e) : 1; }();
    int o5_force_old_ = 0;   // the REPROJ_CHECK's old path (both off for a pass)
    bool o5pt_on() const { return o5pt_ > 0 && !o5_force_old_; }
    bool o5ds_on() const { return o5ds_ > 0 && !o5_force_old_; }
    bool o5_present(int mode, const SceGxmTexture* under, int w, int h) const {
        return mode == 3 && under == &low_.tex && w == low_.w && h == low_.h;
    }
    bool gpu5_off_ = false;   // the self-test's reference
    int probe3_ = 0;          // B3VITA_GXM_PROBE=3's window (0 normal)
    std::vector<std::uint8_t> o2d_;   // per 2D draw in list order: 0 drawn, 1 no-op, 2 hidden
    std::vector<float> o2d_area_;
    std::vector<float> o2d_cover_;               // per 2D draw, its triangles' area in screens
    std::vector<std::array<float, 4>> o2d_box_;  // its box in pixels (the 2D log)
    bool under_hidden_ = false;
    std::uint64_t s2d_draws_ = 0, s2d_noop_ = 0, s2d_hidden_ = 0, s2d_under_ = 0, s2d_scenes_ = 0, s2d_sampled_ = 0, s2d_bad_ = 0;
    double s2d_area_ = 0, s2d_area_all_ = 0;
    // ---- The 60 FPS mode's 2D stage by layer ------------------------------------------------------------------------
    // (1) B3VITA_GPU_2DLOG=<n> (default 900; 0 off): every n-th frame one line per 2D draw.
    // (2) B3VITA_GPU_2DLOW (default 1): in a merged frame, the leading run of large layers (>= B3VITA_GPU_2DLOW_MIN percent
    //     of the screen, default 25) is drawn at 720 before the upscale; the HUD after it stays at 960. Not exact.
    const int low2d_ = [] { const char* e = std::getenv("B3VITA_GPU_2DLOW"); return e && *e ? std::atoi(e) : 1; }();
    const float low2d_min_ = [] { const char* e = std::getenv("B3VITA_GPU_2DLOW_MIN"); return (e && *e ? float(std::atof(e)) : 25.0f) / 100.0f; }();
    const int log2d_ = [] { const char* e = std::getenv("B3VITA_GPU_2DLOG"); return e && *e ? std::max(0, std::atoi(e)) : 900; }();
    bool prep2d_ = false;        // the 2D classified for the frame (draw_frame), not per scene
    std::size_t low2d_n_ = 0;    // this frame's leading 2D draws drawn in the 720 3D scene
    std::uint64_t s2d_low_ = 0;
    double s2d_cover_ = 0, s2d_low_cover_ = 0;
    std::size_t low2d_count() const {
        if (under_hidden_) return 0;
        std::size_t last = 0;
        for (std::size_t k = 0; k < o2d_cover_.size(); ++k) {
            if (o2d_cover_[k] >= low2d_min_) last = k + 1;
            else if (!(k < o2d_.size() && o2d_[k]) && low2d_ < 2) break;
        }
        return last;
    }
    void log2d(const Items& items) {
        std::size_t k = 0;
        const std::size_t n = o2d_cover_.size();
        for (const DrawItem& it : items) {
            if (!it.overlay || k >= n) continue;
            const Tex* t = it.texture < textures_.size() ? &textures_[it.texture] : nullptr;
            const bool sc = !no_scissor(it);
            const auto& b = o2d_box_[k];
            const std::string tn = !it.textured ? "none" : t ? std::to_string(it.texture) : "white";
            std::printf("[b3gfx] 2D item (gpu6) frame %llu #%zu/%zu: covers %.3f (box %.0f,%.0f-%.0f,%.0f = %.3f); blend 0x%02X abe %d aonly %d fix %.2f "
                        "inst %.0f; tex %s %dx%d%s%s; %u idx; scissor %s%.2f,%.2f-%.2f,%.2f; atest %d sharp %d point %d; culled %d; at 720 %d\n",
                        (unsigned long long)frames_, k, n, o2d_cover_[k], b[0], b[1], b[2], b[3], o2d_area_[k], unsigned(it.gs_alpha),
                        int(it.overlay_blend), int(it.alpha_only), it.blend_fix, it.instance[3],
                        tn.c_str(), t ? t->w : 0, t ? t->h : 0,
                        t && t->pal ? " P8" : "", t && t->amin == 255 ? " opaque" : "", unsigned(it.index_count), sc ? "" : "none ",
                        it.scissor[0], it.scissor[1], it.scissor[2], it.scissor[3], int(overlay_atest(it)), int(it.sharp_alpha),
                        int(it.point_sample), k < o2d_.size() ? int(o2d_[k]) : 0, int(k < low2d_n_));
            ++k;
        }
    }
    static bool any_ztest_overlay(const Items& items) {
        for (const DrawItem& it : items) if (it.overlay && (it.overlay_ztest || it.overlay_zwrite)) return true;
        return false;
    }
    // A 2D draw's blend as item_blend makes it: 0 other, 1 writes RGB without reading the frame (opaque), 2 a no-op when
    // the source alpha is 0, 3 always a no-op; *reads_ad: the frame alpha is a factor
    static int blend_class(const DrawItem& it, bool* reads_ad) {
        const int key = it.gs_alpha;
        const int a = key & 3, b = (key >> 2) & 3, c = (key >> 4) & 3, d = (key >> 6) & 3;
        *reads_ad = false;
        if (it.alpha_only) { *reads_ad = it.overlay_blend && c == 1 && a != b; return 0; }
        if (!it.overlay_blend || (a == 2 && b == 2 && d == 0)) return 1;
        if (a == b) return d == 1 ? 3 : 1;
        *reads_ad = c == 1;
        if (c == 1) return 0;
        if (a == 0 && b == 2 && d == 2) return 1;   // Cs x As + 0
        return 2;                                   // the other cases: Cs x As + Cd x (1 or 1 - As), or Cd - Cs x As
    }
    // the TEST_1 alpha test of the 2D draw (the track model, as draw_item decides the variant) can drop a pixel
    static bool overlay_atest(const DrawItem& it) {
        const unsigned t = it.gs_test;
        return (t & 1u) && ((t >> 12) & 3u) == 0 && ((t >> 1) & 7u) != 1;
    }
    // Reads the draw's vertices (uncached: only where needed): the largest alpha byte, the clipped pixel box (*area in
    // screens), *cover (the triangles' summed area) and whether it is a full-target rectangle. false: not readable
    bool overlay_read(const DrawItem& it, bool want_rect, int* amax, double* area, bool* full, double* cover = nullptr, float* box = nullptr) {
        *amax = 255;
        *area = 0;
        *full = false;
        if (cover) *cover = 0;
        if (!it.index_count || it.index_count > 16384 || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return false;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return false;
        // the bytes from the buffers' CPU copies (shadow_bytes; GPU memory only past their limits)
        const std::uint32_t* idx = reinterpret_cast<const std::uint32_t*>(shadow_bytes(it.indices)) + it.first_index;
        const std::uint8_t* vbytes = shadow_bytes(it.vertices);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        const float* m = it.model;
        const float W = float(cur_w_), H = float(cur_h_);
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        bool rect = want_rect && it.index_count == 6;
        float xs[2] = {}, ys[2] = {}, px[6] = {}, py[6] = {};
        int nx = 0, ny = 0, am = 0;
        float tx[3] = {}, ty[3] = {};
        double tri_sum = 0;
        for (std::uint32_t j = 0; j < it.index_count; ++j) {
            const std::uint32_t v = idx[j];
            if (v >= nv) return false;
            const std::uint8_t* p = vbytes + std::size_t(v) * sizeof(Vertex);
            am = std::max(am, int(p[offsetof(Vertex, rgba) + 3]));
            float pos[3];
            std::memcpy(pos, p, sizeof pos);
            const float cx = m[0] * pos[0] + m[4] * pos[1] + m[8] * pos[2] + m[12];
            const float cy = m[1] * pos[0] + m[5] * pos[1] + m[9] * pos[2] + m[13];
            const float cw = m[3] * pos[0] + m[7] * pos[1] + m[11] * pos[2] + m[15];
            if (!(cw > 0.0f)) return false;
            const float sx = (cx / cw * 0.5f + 0.5f) * W, sy = (0.5f - cy / cw * 0.5f) * H;
            x0 = std::min(x0, sx); x1 = std::max(x1, sx); y0 = std::min(y0, sy); y1 = std::max(y1, sy);
            tx[j % 3] = sx;
            ty[j % 3] = sy;
            if (j % 3 == 2) tri_sum += std::fabs(double(tx[1] - tx[0]) * double(ty[2] - ty[0]) - double(tx[2] - tx[0]) * double(ty[1] - ty[0])) * 0.5;
            if (rect) {
                auto add = [](float* set, int& n, float val) {
                    for (int k = 0; k < n; ++k) if (std::fabs(set[k] - val) < 1e-3f) return true;
                    if (n == 2) return false;
                    set[n++] = val;
                    return true;
                };
                if (std::fabs(cw - 1.0f) > 1e-6f || !add(xs, nx, sx) || !add(ys, ny, sy)) rect = false;
                px[j] = sx;
                py[j] = sy;
            }
        }
        *amax = am;
        if (rect && nx == 2 && ny == 2) {   // the two triangles' areas sum to the rectangle's: they tile it
            auto tri = [&](int k) { return std::fabs((px[k + 1] - px[k]) * (py[k + 2] - py[k]) - (px[k + 2] - px[k]) * (py[k + 1] - py[k])) * 0.5f; };
            const float ra = (x1 - x0) * (y1 - y0), t0 = tri(0), t1 = tri(3);
            *full = ra > 0 && t0 > 0.25f * ra && t1 > 0.25f * ra && std::fabs(t0 + t1 - ra) < 1e-3f * ra && x0 <= 0.25f && y0 <= 0.25f &&
                    x1 >= W - 0.25f && y1 >= H - 0.25f;
        }
        float cx0 = 0, cy0 = 0, cx1 = W, cy1 = H;
        if (it.scissor[2] > it.scissor[0] && it.scissor[3] > it.scissor[1]) {
            cx0 = it.scissor[0] * W; cy0 = it.scissor[1] * H; cx1 = it.scissor[2] * W; cy1 = it.scissor[3] * H;
        }
        const float w = std::min(x1, cx1) - std::max(x0, cx0), h = std::min(y1, cy1) - std::max(y0, cy0);
        *area = w > 0 && h > 0 ? double(w) * double(h) / (double(W) * double(H)) : 0.0;
        if (cover) *cover = std::min(*area, tri_sum / (double(W) * double(H)));
        if (box) { box[0] = x0; box[1] = y0; box[2] = x1; box[3] = y1; }
        return true;
    }
    static bool no_scissor(const DrawItem& it) {
        return !(it.scissor[2] > it.scissor[0] && it.scissor[3] > it.scissor[1]) ||
               (it.scissor[0] <= 0.0f && it.scissor[1] <= 0.0f && it.scissor[2] >= 1.0f && it.scissor[3] >= 1.0f);
    }
    // ---- The 2D classify's memo (B3VITA_GXM_2DMEMO, default 1; under B3VITA_GXM_FAST) --------------------------------
    // overlay_read's result keyed by the buffers' write serials, first index, count, model matrix, scissor, target size and
    // want_rect: unchanged HUD draws read no vertex. B3VITA_GXM_2DMEMO_CHECK=<n> re-reads every n-th frame's hits.
    const bool memo2d_on_ = [] { const char* e = std::getenv("B3VITA_GXM_2DMEMO"); return !(e && *e == '0'); }();
    const int memo2d_check_ = [] { const char* e = std::getenv("B3VITA_GXM_2DMEMO_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 600; }();
    std::uint64_t buf_serial_ = 0;
    struct Memo2d {
        std::uint32_t vb = 0, ib = 0, first = 0, count = 0;
        std::uint64_t vver = 0, iver = 0, used = 0;
        float model[16] = {}, scissor[4] = {}, wh[2] = {};
        bool want_rect = false;
        // the result
        bool ok = false, full = false;
        int amax = 255;
        double area = 0, cover = 0;
        float box[4] = {};
    };
    std::vector<Memo2d> memo2d_;
    std::vector<std::uint32_t> ov_idx_;   // cull2d_prepare's overlay draws (B3VITA_GXM_2DSCAN)
    bool memo2d_dead_ = false;
    std::uint64_t memo2d_hit_ = 0, memo2d_miss_ = 0, memo2d_checked_ = 0, memo2d_checks_ = 0, memo2d_frames_ = 0;
    bool overlay_read_memo(const DrawItem& it, bool want_rect, int* amax, double* area, bool* full, double* cover, float* box, bool check) {
        if (!memo2d_on_ || memo2d_dead_ || !fast_ || !live_pass_ || it.vertices >= buffers_.size() || it.indices >= buffers_.size())
            return overlay_read(it, want_rect, amax, area, full, cover, box);
        const float wh[2] = {float(cur_w_), float(cur_h_)};
        const std::uint64_t vver = buffers_[it.vertices].ver, iver = buffers_[it.indices].ver;
        for (Memo2d& m : memo2d_) {
            if (m.vb != it.vertices || m.ib != it.indices || m.first != it.first_index || m.count != it.index_count || m.vver != vver ||
                m.iver != iver || m.want_rect != want_rect || std::memcmp(m.wh, wh, sizeof wh) != 0 ||
                std::memcmp(m.model, it.model, sizeof m.model) != 0 || std::memcmp(m.scissor, it.scissor, sizeof m.scissor) != 0)
                continue;
            m.used = frames_;
            ++memo2d_hit_;
            if (check) {   // read again: the same bytes, or the memo goes off
                int a2 = 255;
                double ar2 = 0, c2 = 0;
                bool f2 = false;
                float b2[4] = {};
                const bool ok2 = overlay_read(it, want_rect, &a2, &ar2, &f2, &c2, b2);
                ++memo2d_checked_;
                if (ok2 != m.ok || a2 != m.amax || f2 != m.full || std::memcmp(&ar2, &m.area, sizeof ar2) != 0 || std::memcmp(&c2, &m.cover, sizeof c2) != 0 ||
                    std::memcmp(b2, m.box, sizeof b2) != 0) {
                    memo2d_dead_ = true;
                    std::printf("[b3gfx] WP-H 2D memo (B3VITA_GXM_2DMEMO_CHECK) frame %llu: a remembered read DIFFERS from a new one "
                                "(ok %d/%d amax %d/%d full %d/%d): the 2D memo off\n",
                                (unsigned long long)frames_, int(m.ok), int(ok2), m.amax, a2, int(m.full), int(f2));
                    *amax = a2; *area = ar2; *full = f2;
                    if (cover) *cover = c2;
                    if (box) std::memcpy(box, b2, sizeof b2);
                    return ok2;
                }
            }
            *amax = m.amax; *area = m.area; *full = m.full;
            if (cover) *cover = m.cover;
            if (box) std::memcpy(box, m.box, sizeof m.box);
            return m.ok;
        }
        ++memo2d_miss_;
        Memo2d m;
        m.vb = it.vertices; m.ib = it.indices; m.first = it.first_index; m.count = it.index_count;
        m.vver = vver; m.iver = iver; m.want_rect = want_rect; m.used = frames_;
        std::memcpy(m.wh, wh, sizeof wh);
        std::memcpy(m.model, it.model, sizeof m.model);
        std::memcpy(m.scissor, it.scissor, sizeof m.scissor);
        double cv = 0;
        float bx[4] = {};
        m.ok = overlay_read(it, want_rect, &m.amax, &m.area, &m.full, &cv, bx);
        m.cover = cv;
        std::memcpy(m.box, bx, sizeof bx);
        *amax = m.amax; *area = m.area; *full = m.full;
        if (cover) *cover = m.cover;
        if (box) std::memcpy(box, m.box, sizeof m.box);
        memo2d_.push_back(m);
        return m.ok;
    }
    // ---- The 2D classify's cull-only reads (B3VITA_GXM_2DFAST, default 1; under B3VITA_GXM_FAST) ---------------------
    // When only the cull decision is needed, overlay_alpha0 stops at the first vertex with alpha > 0 and want_rect reads only
    // 6-index draws; their area / cover / box are then 0. B3VITA_GXM_2DFAST_CHECK=<n> re-reads in full and compares.
    const bool c2d_fast_on_ = [] { const char* e = std::getenv("B3VITA_GXM_2DFAST"); return !(e && *e == '0'); }();
    const int c2d_fast_check_ = [] { const char* e = std::getenv("B3VITA_GXM_2DFAST_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::uint64_t c2d_fast_alpha_ = 0, c2d_fast_skip_ = 0, c2d_fast_full_ = 0, c2d_fast_checked_ = 0, c2d_fast_bad_ = 0, c2d_fast_frames_ = 0;
    // B3VITA_GXM_2D_LAZY=1: draw_frame asks for area reads only on lowd or log frames, so a full-size frame classifies
    // cull-only (same cull results; area / cover / box are 0 and unread). Proof: B3VITA_GXM_2DFAST_CHECK.
    const bool c2d_lazy_ = [] { const char* e = std::getenv("B3VITA_GXM_2D_LAZY"); return e && *e && *e != '0'; }();
    // B3VITA_GXM_2D_STATS_OFF=1: no drawn-area statistics frame (every 30th frame read every 2D draw in full only for the
    // "2D stage" log line)
    const bool s2d_stats_off_ = [] { const char* e = std::getenv("B3VITA_GXM_2D_STATS_OFF"); return e && *e == '1'; }();
    std::uint64_t c2d_lazy_frames_ = 0;
    // true iff overlay_read(it, ...) would return true with *amax == 0 (the same index / w rules, the same expressions)
    bool overlay_alpha0(const DrawItem& it) {
        if (!it.index_count || it.index_count > 16384 || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return false;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return false;
        const std::uint32_t* idx = reinterpret_cast<const std::uint32_t*>(shadow_bytes(it.indices)) + it.first_index;
        const std::uint8_t* vbytes = shadow_bytes(it.vertices);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        const float* m = it.model;
        for (std::uint32_t j = 0; j < it.index_count; ++j) {
            const std::uint32_t v = idx[j];
            if (v >= nv) return false;
            const std::uint8_t* p = vbytes + std::size_t(v) * sizeof(Vertex);
            if (p[offsetof(Vertex, rgba) + 3] != 0) return false;   // amax > 0: not culled (overlay_read: read, amax > 0)
            float pos[3];
            std::memcpy(pos, p, sizeof pos);
            const float cw = m[3] * pos[0] + m[7] * pos[1] + m[11] * pos[2] + m[15];
            if (!(cw > 0.0f)) return false;
        }
        return true;
    }
    void memo2d_frame() {   // once a live classify: entries unused for 4 frames dropped; the log
        if (!memo2d_on_ || memo2d_dead_) return;
        if (memo2d_.size() > 48)
            memo2d_.erase(std::remove_if(memo2d_.begin(), memo2d_.end(), [&](const Memo2d& m) { return m.used + 4 < frames_; }), memo2d_.end());
        if (memo2d_.size() > 256) memo2d_.clear();
        if (++memo2d_frames_ % 1800 == 0) {
            const double n = double(memo2d_frames_ >= 1800 ? 1800 : memo2d_frames_);
            std::printf("[b3gfx] WP-H 2D memo (B3VITA_GXM_2DMEMO 1) a frame: %.1f reads from the memo, %.1f read; %zu entries; checks %llu "
                        "(%llu reads compared): identical\n",
                        double(memo2d_hit_) / n, double(memo2d_miss_) / n, memo2d_.size(), (unsigned long long)memo2d_checks_,
                        (unsigned long long)memo2d_checked_);
            memo2d_hit_ = memo2d_miss_ = 0;
        }
    }
    // B3VITA_GXM_2DPREFIX (default 1): the full read only on the leading 2D draws low2d_count can take; later draws take
    // the cull-only reads. B3VITA_GXM_2DPREFIX_CHECK=<n>: every n-th prefix classify redone in full and compared.
    const bool c2dpre_on_ = [] { const char* e = std::getenv("B3VITA_GXM_2DPREFIX"); return !(e && *e == '0'); }();
    const int c2dpre_check_ = [] { const char* e = std::getenv("B3VITA_GXM_2DPREFIX_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::uint64_t c2dpre_full_ = 0, c2dpre_fast_ = 0, c2dpre_frames_ = 0, c2dpre_checked_ = 0, c2dpre_bad_ = 0;
    std::vector<std::uint8_t> c2dpre_o2d_;
    void c2dpre_verify(const Items& items, bool two_d) {
        const std::vector<std::uint8_t> cull = o2d_;
        const bool uh = under_hidden_;
        const std::size_t n = low2d_count();
        auto area = o2d_area_;
        auto cover = o2d_cover_;
        auto box = o2d_box_;
        const bool lp = live_pass_;
        live_pass_ = false;
        cull2d_prepare(items, two_d, true, false);
        live_pass_ = lp;
        const std::size_t n2 = low2d_count();
        const bool same = cull == o2d_ && uh == under_hidden_ && n == n2;
        ++c2dpre_checked_;
        c2dpre_bad_ += !same;
        if (!same || c2dpre_checked_ % 300 == 1) {
            std::printf("[b3gfx] WP-GPU 2D prefix check (B3VITA_GXM_2DPREFIX_CHECK %d) frame %llu: %s (low2d %zu / %zu, under %d / %d, %zu / %zu "
                        "draws); %llu checks, %llu differ\n", c2dpre_check_, (unsigned long long)frames_, same ? "identical" : "DIFFERS", n, n2,
                        int(uh), int(under_hidden_), cull.size(), o2d_.size(), (unsigned long long)c2dpre_checked_, (unsigned long long)c2dpre_bad_);
            std::fflush(stdout);
        }
        o2d_ = cull;   // (the prefix classify's results kept: the frame as without the check)
        under_hidden_ = uh;
        o2d_area_.swap(area);
        o2d_cover_.swap(cover);
        o2d_box_.swap(box);
    }
    void c2dpre_line() {
        if (++c2dpre_frames_ % 1800 != 0) return;
        std::printf("[b3gfx] WP-GPU 2D prefix (B3VITA_GXM_2DPREFIX %d) in 1800 frames: %.1f full reads, %.1f fast a frame; check %llu compared, "
                    "%llu differ\n", int(c2dpre_on_), double(c2dpre_full_) / 1800.0, double(c2dpre_fast_) / 1800.0,
                    (unsigned long long)c2dpre_checked_, (unsigned long long)c2dpre_bad_);
        c2dpre_full_ = c2dpre_fast_ = 0;
    }
    void cull2d_prepare(const Items& items, bool two_d, bool want_area = false, bool prefix = false) {
        o2d_.clear();
        o2d_area_.clear();
        o2d_cover_.clear();
        o2d_box_.clear();
        under_hidden_ = false;
        const bool on = cull2d_ > 0 && fast_ && !gpu5_off_;
        const bool stats = live_pass_ && !s2d_stats_off_ && frames_ % 30 == 0;   // the drawn area: sampled (not with B3VITA_GXM_2D_STATS_OFF)
        if (!on && !live_pass_ && !want_area) return;
        // B3VITA_GXM_2DSCAN (default 1): the list walked once for its overlay draws (and whether one tests or writes depth),
        // then only those; the same draws in the same order
        static const bool scan1 = [] { const char* e = std::getenv("B3VITA_GXM_2DSCAN"); return !(e && *e == '0'); }();
        b3rmark::M rm_c2d(b3rmark::kC2dScan);
        bool ztest = false;
        if (scan1) {
            ov_idx_.clear();
            items.each([&](std::size_t k, const DrawItem& it) {   // (both spans, in list order)
                if (it.overlay) {
                    ov_idx_.push_back(std::uint32_t(k));
                    ztest = ztest || it.overlay_ztest || it.overlay_zwrite;
                }
            });
        } else ztest = any_ztest_overlay(items);
        rm_c2d.to(b3rmark::kC2dRead);
        int last_opaque = -1, n = 0;
        bool ad_after = false;   // a draw after the candidate reads the frame alpha
        const bool mcheck = memo2d_check_ > 0 && live_pass_ && frames_ % std::uint64_t(memo2d_check_) == std::uint64_t(memo2d_check_ / 3);
        memo2d_checks_ += mcheck && memo2d_on_ && !memo2d_dead_;
        const std::size_t nov = scan1 ? ov_idx_.size() : items.size();
        const bool fastr = c2d_fast_on_ && fast_ && live_pass_;   // (B3VITA_GXM_2DFAST)
        const bool fcheck = fastr && c2d_fast_check_ > 0 && c2d_fast_frames_ % std::uint64_t(c2d_fast_check_) == 0;
        if (fastr && ++c2d_fast_frames_ % 1800 == 0)
            std::printf("[b3gfx] WP-L 2D fast reads (B3VITA_GXM_2DFAST 1) in 1800 classifies: %llu alpha-only reads, %llu rect reads (6 indices), "
                        "%llu reads skipped; check %llu compared, %llu differ\n", (unsigned long long)c2d_fast_alpha_, (unsigned long long)c2d_fast_full_,
                        (unsigned long long)c2d_fast_skip_, (unsigned long long)c2d_fast_checked_, (unsigned long long)c2d_fast_bad_);
        if (fastr && c2d_fast_frames_ % 1800 == 0) c2d_fast_alpha_ = c2d_fast_full_ = c2d_fast_skip_ = 0;
        bool pre_open = true;   // still in the prefix low2d_count can take (full read)
        const bool pfx = prefix && want_area && low2d_ < 2;
        for (std::size_t j = 0; j < nov; ++j) {
            const DrawItem& it = scan1 ? items[ov_idx_[j]] : items[j];
            if (!it.overlay) continue;
            const bool want_area_ = want_area && !(pfx && !pre_open);
            c2dpre_full_ += pfx && pre_open;
            c2dpre_fast_ += pfx && !pre_open;
            bool reads_ad = false;
            const int cls = blend_class(it, &reads_ad);
            std::uint8_t cull = 0;
            const bool game = it.shading == Shading::kTrack && it.instance[3] < 0.0f && !it.overlay_ztest && !it.overlay_zwrite;
            int amax = 255;
            double area = 0;
            bool full = false, read = false;
            double cover = 0;
            std::array<float, 4> box{};
            const bool want_rect = on && game && cls == 1 && !overlay_atest(it) && no_scissor(it) && !ztest;
            const bool want_a0 = on && game && cls == 2 && it.blend_fix < 0.0f;
            if (fastr && !stats && !want_area_ && (want_a0 || want_rect)) {   // the cull decision only
                if (want_a0) {
                    read = overlay_alpha0(it);
                    amax = read ? 0 : 255;
                    ++c2d_fast_alpha_;
                } else if (it.index_count == 6) {
                    read = overlay_read_memo(it, want_rect, &amax, &area, &full, &cover, box.data(), mcheck);
                    ++c2d_fast_full_;
                } else
                    ++c2d_fast_skip_;
                if (fcheck) {   // B3VITA_GXM_2DFAST_CHECK: the full read's decision
                    int a2 = 255;
                    double ar2 = 0, c2 = 0;
                    bool f2 = false;
                    float b2[4] = {};
                    const bool r2 = overlay_read(it, want_rect, &a2, &ar2, &f2, &c2, b2);
                    ++c2d_fast_checked_;
                    const bool cull_fast = want_a0 && read && amax == 0, cull_full = want_a0 && r2 && a2 == 0;
                    const bool rect_fast = want_rect && read && full, rect_full = want_rect && r2 && f2;
                    if (cull_fast != cull_full || rect_fast != rect_full) {
                        ++c2d_fast_bad_;
                        std::printf("[b3gfx] WP-L 2D fast read (B3VITA_GXM_2DFAST_CHECK) frame %llu draw %zu: DIFFERS (cull %d/%d, full rect %d/%d, "
                                    "%u indices)\n", (unsigned long long)frames_, j, int(cull_fast), int(cull_full), int(rect_fast), int(rect_full),
                                    unsigned(it.index_count));
                    }
                }
            } else if (stats || want_area_ || want_a0 || want_rect) {
                read = overlay_read_memo(it, want_rect, &amax, &area, &full, &cover, box.data(), mcheck);   // the memo
                if (!read && stats) ++s2d_bad_;
            }
            if (on && game) {
                if (cls == 3) cull = 1;
                else if (cls == 2 && (it.blend_fix >= 0.0f ? it.blend_fix == 0.0f : read && amax == 0)) cull = 1;
            }
            if (reads_ad) ad_after = true;
            if (want_rect && read && full) {
                last_opaque = n;
                ad_after = false;
            }
            if (pfx && pre_open && !(float(cover) >= low2d_min_) && cull == 0) pre_open = false;   // (low2d_count stops here)
            o2d_.push_back(cull);
            o2d_area_.push_back(float(area));
            o2d_cover_.push_back(float(cover));
            o2d_box_.push_back(box);
            ++n;
        }
        if (on && last_opaque >= 0 && !ad_after) {
            for (int k = 0; k < last_opaque; ++k) if (!o2d_[k]) o2d_[k] = 2;
            under_hidden_ = two_d;
        }
        if (live_pass_) {
            ++s2d_scenes_;
            s2d_draws_ += std::uint64_t(n);
            for (const std::uint8_t c : o2d_) { s2d_noop_ += c == 1; s2d_hidden_ += c == 2; }
            s2d_under_ += under_hidden_;
            if (stats) {
                ++s2d_sampled_;
                for (std::size_t k = 0; k < o2d_.size(); ++k) {
                    s2d_area_all_ += o2d_area_[k];
                    if (!o2d_[k]) s2d_area_ += o2d_area_[k];
                }
            }
        }
        if (!on) o2d_.clear();
        if (live_pass_ && stats) s2d_cover_ += std::accumulate(o2d_cover_.begin(), o2d_cover_.end(), 0.0);
        if (live_pass_) memo2d_frame();
    }
    // The present's x k on what the scene drew so far (the GS frame's bytes, in the tile): k >= 1: Cs = k - 1 (DST_COLOR,
    // ONE); k < 1: Cd x k (ZERO, SRC_COLOR). Alpha 1, as the present shader writes. Full target, no depth, no probe.
    void present_blend(float k) {   // the constant as probed, or method 3's two passes (b3gfx_gxm_full.inc)
        if (pb2_on(k)) present_blend2(pb2_form_, pb2_a_, pb2_c_);
        else present_blend_v(k, pbx_v(k));
    }
    void present_blend_v(float k, float v) {
        const bool up = k >= 1.0f;
        const float c[4] = {v, v, v, 1.0f};
        const BlendKey b = up ? blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_DST_COLOR, SCE_GXM_BLEND_FACTOR_ONE,
                                      SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO)
                              : blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_SRC_COLOR,
                                      SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO);
        const bool was = in_scene_;
        in_scene_ = false;
        set_full_viewport();
        in_scene_ = was;
        clear(c, b);
    }
    // B3VITA_GPU_PBLEND_EXACT 3: x k as two fixed-function layers, exact where one layer is not.
    // Both forms give v = 255 - (255 - a - x)(255 + c) / 255; alpha ends 1, as present_f writes.
    void present_blend2(int form, int a, int c) {
        const bool was = in_scene_;
        in_scene_ = false;
        set_full_viewport();
        in_scene_ = was;
        const float fa = float(a) / 255.0f, fb = float(255 - a) / 255.0f, fc = float(c) / 255.0f;
        if (form == 1) {
            const float c1[4] = {fa, fa, fa, 1.0f};
            clear(c1, blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD,
                            SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO));
            const float c2[4] = {fc, fc, fc, 1.0f};
            clear(c2, blend(SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT, SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR, SCE_GXM_BLEND_FACTOR_ONE,
                            SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO));
        } else {
            const float c1[4] = {fb, fb, fb, 1.0f};
            clear(c1, blend(SCE_GXM_BLEND_FUNC_SUBTRACT, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD,
                            SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO));
            const float c2[4] = {1.0f, 1.0f, 1.0f, fc};
            clear(c2, blend(SCE_GXM_BLEND_FUNC_SUBTRACT, SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR, SCE_GXM_BLEND_FACTOR_SRC_ALPHA,
                            SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE));
        }
    }

    bool draw_frame(const FrameParams& fp, const std::vector<DrawItem>& items, int* w, int* h) override { return draw_frame_items(fp, Items(items), w, h); }
    // B3VITA_GXM_SPANS (default 1): the two spans drawn in place as one list. B3VITA_GXM_SPANS_CHECK=<n>: every n-th span
    // frame also drawn offscreen from the spans and from the joined vector, compared byte for byte.
    const bool spans_on_ = [] { const char* e = std::getenv("B3VITA_GXM_SPANS"); return !(e && *e == '0'); }();
    const int spans_check_ = [] { const char* e = std::getenv("B3VITA_GXM_SPANS_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::uint64_t spans_frames_ = 0, spans_checked_ = 0, spans_bad_ = 0;
    bool draw_frame_spans(const FrameParams& fp, const DrawItem* a, std::size_t na, const DrawItem* b, std::size_t nb, int* w, int* h) override {
        upq_claim();
        upq_run();
        if (!spans_on_) return Device::draw_frame_spans(fp, a, na, b, nb, w, h);
        const Items items(a, na, b, nb);
        if (spans_check_ > 0 && ++spans_frames_ % std::uint64_t(spans_check_) == 0 && fp.reproj.kind != 2) {
            const std::vector<DrawItem> joined = items.joined();
            std::vector<std::uint8_t> s0, s1;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            const bool d = draw_offscreen(kW, kH, fp, joined, s1);
            std::size_t differ = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) differ += s0[i] != s1[i];
            ++spans_checked_;
            spans_bad_ += !(c && d) || differ || s0.size() != s1.size();
            std::printf("[b3gfx] WP-GPU spans check (B3VITA_GXM_SPANS_CHECK %d) frame %llu: %s (%zu bytes differ; %zu + %zu items); "
                        "%llu checks, %llu bad\n", spans_check_, (unsigned long long)frames_,
                        !(c && d) ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, na, nb,
                        (unsigned long long)spans_checked_, (unsigned long long)spans_bad_);
            std::fflush(stdout);
        }
        return draw_frame_items(fp, items, w, h);
    }
    bool draw_frame_items(const FrameParams& fp, const Items& items, int* w, int* h) {
        const std::uint64_t lf_in = lf_now();   // (B3VITA_LONGFRAME: 0 while off)
        const std::uint64_t ss_in = ss_on_ ? now_ns() : 0;   // (B3VITA_GXM_SUBSTAMP: 0 while off)
        hvs_begin();   // (B3VITA_GXM_HVSUB)
        upq_claim();
        upq_run();   // the queued upload jobs first
        mc_run();
        b3rmark::M rm_frame(b3rmark::kFrameTop);
        const std::uint64_t lf_a = lf_now();   // the queued uploads done
        const std::uint64_t rp_e0 = now_ns();   // the frame's parts by kind (reproj_line)
        if (w) *w = kW;
        if (h) *h = kH;
        // B3VITA_GPU_TIME=<n> (with B3_PERF_LOG): every n-th frame drains the GPU first so the time after the last EndScene is
        // this frame's alone. A measurement: the drain costs that frame up to two VBlanks.
        const bool gpu_sample = gpu_every_ > 0 && b3perf::on() && frames_ % std::uint64_t(gpu_every_) == 0;
        std::uint64_t gpu_this = 0;
        if (gpu_sample) {
            B3PERF_SCOPE(kFence);
            sceGxmFinish(ctx_);
            sceGxmDisplayQueueFinish();
        }
        if (waitprev_ && gpu_notify_ && gnote_ && frames_ >= 2) {   // frame N-2's present done before N is recorded
            const std::uint64_t k = present_k_[(frames_ - 2) % 4];
            volatile unsigned int* a = gnote_ + (k % kNotes);
            if (k && *a != unsigned(k) && !(*a > unsigned(k))) {   // (a later value: overwritten, so long done)
                B3PERF_SCOPE(kFence);
                SceGxmNotification n;
                n.address = a;
                n.value = unsigned(k);
                sceGxmNotificationWait(&n);
            }
        }
        const std::uint64_t lf_b = lf_now();   // the fences done (the checks / self-tests from here to t0)
        if (selftest_ > 0 && fast_ && fp.reproj.kind != 2 && frames_ % std::uint64_t(selftest_) == std::uint64_t(selftest_ / 2)) selftest(fp, items);
        if (picdiff_ > 0 && fast_ && fp.reproj.kind != 2) gpu960_picdiff(fp, items);   // (b3gfx_gxm_gpu960.inc)
        if (zc_on_) {   // the images the GPU is done with let go of; the check; the line
            zc_release();
            zc::trim();   // idle heap blocks back to the heap
            if (zc::check_every() > 0 && zc_refs_ && fp.reproj.kind != 2) {
                const bool r0 = upq_running_;
                upq_running_ = true;   // (queued jobs keep their place: run at the next device call, as without the check)
                zc_check(fp, items);
                upq_running_ = r0;
            }
            zc_line();
        }
        if (dbench_reps_ > 0 && fast_ && dbench_due(fp, items)) draw_bench(fp, items);
        if (inst_verify_ == 1 && inst_on_ && fast_ && variants_) inst_verify(fp, items);
        fxnd_frame(fp, items);   // (B3VITA_GPU_FXNODISC_VERIFY)
        vx_draw_frame(fp, items);   // (B3VITA_GPU_VCENSUS's frames, B3VITA_GPU_CARZ0_VERIFY)
        rl5_frame(fp, items);    // (B3VITA_GPU_AMASK_VERIFY)
        dtrg_frame(fp, items);   // (B3VITA_GPU_SPEC_CENSUS, B3VITA_GPU_SPEC_DEPTH_VERIFY)
        fxtrim_frame(fp, items);   // (B3VITA_FX_TRIM_VERIFY)
        rd_verify(fp, items);      // (B3VITA_GXM_REC_DEDUP_VERIFY)
        hudtrim_verify(fp, items);   // (B3VITA_GPU_HUDTRIM_VERIFY)
        hudtrim_frame();
        if (pre_verify_ == 1) pre_verify(fp, items);
        if (cp_verify_ == 1) cp_verify(fp, items);
        if (msf_n_ > 0 && msf_verify_ > 0 && fast_ && msf_state_ != 2 && !frameub_ && frames_ >= msf_next_ &&
            (msf_state_ == 0 || (msf_verify_ > 1 && frames_ % std::uint64_t(msf_verify_) == 0)))
            msf_check(fp, items);
        if (caras_verify_ == 1 && caras_ && aopq2_ && caropq_ && fast_) caras_verify(fp, items);
        ats_verify(fp, items);   // (B3VITA_GPU_ATSPLIT_VERIFY)
        hv_verify(fp, items);    // (B3VITA_GPU_HVARY_VERIFY)
        cvenv_verify(fp, items); // (B3VITA_GPU_CARVENV_VERIFY)
        sh_verify(fp, items);    // (B3VITA_GPU_SHCUT_VERIFY)
        if (shadow_check_ > 0 && frames_ % std::uint64_t(shadow_check_) == std::uint64_t(shadow_check_ / 3)) shadow_check(items);
        const std::uint64_t t0 = now_ns();
        gpu960_frame();   // the frame's A/B parity and the switches it picks (before probe 4's window)
        probe_mode_ = probe_ ? int((frames_ / 300) % 4) : 0;
        if (probe_lvl_ == 2) {   // one 3D phase left out per 300-frame window (a measurement)
            const int win = int((frames_ / 300) % 6);
            static const int kSkip[6] = {-1, 0, 2, 3, 4, 5};
            skip_phase_ = kSkip[win];
            probe_mode_ = win ? 4 + win : 0;
        }
        probe3_ = probe_lvl_ == 3 ? int((frames_ / 300) % 6) : 0;   // the present path's parts, one left out per window
        {
            B3PERF_SCOPE(kGfxLog);   // the measurement logs' share of the frame
            if (probe_lvl_ == 4 || classlog_ > 0) scene_sign(fp, items);   // scene_repeat_
            if (probe_lvl_ == 4) probe4_frame(fp, items);   // race-aware windows (probe_mode_, skip_phase_, p4_filter_, p4_win_)
            if (classlog_ > 0) class_log(fp, items);   // draws / triangles / vertices by class
        }
        const std::uint64_t p4_d0 = draws_, p4_t0 = tris_;
        std::uint64_t lf_adopt = 0;
        {
            B3PERF_SCOPE(kGfxAdopt);
            const std::uint64_t lf_c = lf_now();
            adopt_compiled();
            if (lf_c) lf_adopt = now_ns() - lf_c;
        }
        vmin_budget_ = 200000;   // the vertex-alpha bounds read this frame at most (indices)
        g19_frame();   // the dynamic boxes' budget
        ats_frame();   // the split's grid budget for this frame
        // B3VITA_3D_SCALE (60 FPS mode only): the 3D into the low_w_ x low_h_ target, upscaled, + the 2D stage at 960 x 544;
        // a frame with depth-tested 2D (the World Tour globe) draws at full size
        res3d_frame(fp);   // the per-frame 3D size (b3gfx_gxm_full.inc)
        const bool low0 = low_ok(items);
        const bool merged0 = low0 && merge_ok(fp);
        const int rk = reproj_kind(fp, low0, merged0);   // 1 a tick frame kept, 2 an in-between frame reprojected
        bool zbf = zb_frame(fp, rk);   // a whole frame with the game's zoom blur: the two-scene path (the 3D stored)
        if (cg_frame(zbf) && zbf) zbf = zb_.on = false;   // (B3VITA_GPU_CRASHSPLIT: this frame without its blur, a measurement)
        zbf_frame_ = zbf;   // the frame's present Pending tagged (kept out of the dynres statistics)
        const bool blf = bl_frame(fp, rk);   // FX-1: the game's bloom this frame (the two-scene path: the 3D stored)
        // B3VITA_GXM_ZOOMBLUR_HOLD 2: a held blurred frame needs no stored 3D (one scene, the held blur blended in scene_pass)
        zb_hold_one_ = zbf && zb_hold_env_ == 2 && !blf && full3d_ && zb_.on && zb_hold_take();
        const bool st3d = (zbf && !zb_hold_one_) || blf;   // the frame needs the stored 3D
        sun_frame(fp);                       // FX-1: the sun corona's sprites and occlusion query for this frame
        const bool low = low0 && (!full_plain(rk) || st3d);   // a full-size frame not kept: no low-size scenes
        const bool merged = low && merged0;
        disp_small_[back_] = false;   // (set when this frame's present is drawn at 720 x 408)
        ub_mode_ = frameub_ && fast_ ? (replay_ ? 2 : 1) : 0;   // the live scene (offscreen passes: off)
        const bool full1 = full_want(low0, merged0, rk, items) && !st3d;   // may go as one scene at 960 (not with a blur or the bloom)
        live_pass_ = true;   // the live scenes' notifications
        struct LiveOff { bool& f; ~LiveOff() { f = false; } } live_off{live_pass_};
        {   // the 2D classified once for the frame: the 2D log, and the leading large layers drawn at 720
            const bool lowd = merged && low2d_ > 0 && fast_ && rk == 0 && !st3d;   // (the kept 3D without 2D; nor under a blur / the bloom)
            const bool want_log = log2d_ > 0 && frames_ % std::uint64_t(log2d_) == std::uint64_t(log2d_ / 2);
            low2d_n_ = 0;
            prep2d_ = false;
            if (lowd || want_log || full1) {   // (the one scene at 960 draws with this classify)
                B3PERF_SCOPE(kGfx2d);   // the 60 mode's 2D classify
                cur_w_ = kW;
                cur_h_ = kH;
                const bool pfx = lowd && !want_log && c2dpre_on_ && low2d_ < 2;
                // B3VITA_GXM_2D_LAZY=1: the area reads only where something reads the area (low2d_count, log2d)
                const bool lazy = c2d_lazy_ && !lowd && !want_log;
                cull2d_prepare(items, low, !lazy, pfx);
                if (lazy && ++c2d_lazy_frames_ % 1800 == 0)
                    std::printf("[b3gfx] FE-60 WP-4 2D lazy classify (B3VITA_GXM_2D_LAZY 1): %llu frames classified without the area reads "
                                "(full1 %d, low %d)\n", (unsigned long long)c2d_lazy_frames_, int(full1), int(low));
                if (lowd) low2d_n_ = low2d_count();
                if (pfx && c2dpre_check_ > 0 && frames_ % std::uint64_t(c2dpre_check_) == 0) c2dpre_verify(items, low);
                if (lowd) c2dpre_line();
                prep2d_ = true;
                s2d_low_ += low2d_n_;
                if (!s2d_stats_off_ && frames_ % 30 == 0)   // (the statistics frame)
                    for (std::size_t k = 0; k < low2d_n_ && k < o2d_cover_.size(); ++k)
                        if (!(k < o2d_.size() && o2d_[k])) s2d_low_cover_ += o2d_cover_[k];
                if (want_log) log2d(items);
            }
        }
        struct Prep2d { bool& p; std::size_t& n; ~Prep2d() { p = false; n = 0; } } prep_off{prep2d_, low2d_n_};
        if (rk == 1 && rpc_every_ > 0 && ub_mode_ == 0) reproj_check(fp, items);   // the kept tick frame vs the ordinary frame
        // B3VITA_GPU_O5ONE: a 720 frame as one scene into the display buffer (mode 4), once the start check
        // (B3VITA_GPU_O5ONE_VERIFY) found it byte-identical to the two-scene path
        bool one = rk == 0 && low && merged && o5_on() && o5one_ > 0 && o5one_state_ != 2 && prep2d_ && ub_mode_ == 0 && !st3d;
        if (one && (o5one_state_ == 0 || (o5one_verify_ > 1 && frames_ % std::uint64_t(o5one_verify_) == 0)))
            one = o5one_check(fp, items);
        const bool mdone = md_draw(fp, items, rk);   // FX-1: the map's zoom blur (stored picture, blur, present; b3gfx_gxm_mapblur.inc)
        const bool fdone = !mdone && full1 && full_go(fp, items);   // the 960 frame as one scene into the display buffer
        bool msb_frame = false;   // (B3VITA_MSAA_BLUR: this blurred frame's 3D went multisampled)
        if (mdone) {
        } else if (fdone) {
            full_draw(fp, items);
            ++low_frames_;
        } else if (one) {
            scene_pass(o5_rt_, &o5_surf_[back_], &low_.ds, low_.w, low_.h, fp, items, 4, nullptr, sync_[back_], fp.present_scale);
            sceGxmPadHeartbeat(&o5_surf_[back_], sync_[back_]);
            cur_w_ = kW;
            cur_h_ = kH;
            disp_small_[back_] = true;
            ++merged_frames_;
            ++o5_frames_;
            ++o5one_frames_;
            ++low_frames_;
        } else if (low && !blf && bo_want(zbf, merged, rk) && bo_go(fp, items)) {   // BLURONE (b3gfx_gxm_gpu16.inc; not with the bloom)
            bo_draw(fp, items);
            ++low_frames_;
        } else if (low) {
            // (2 draws no 3D; BLUR-4 B3VITA_MSAA_BLUR: a blurred frame's 3D multisampled, b3gfx_gxm_msaa.inc)
            if (rk != 2 && !(msb_frame = msb_scene(st3d, rk, fp, items)))
                scene_pass(low_.rt, &low_.surf, rk == 1 ? &rp_.ds : &low_.ds, low_.w, low_.h, fp, items, 1);
            if (zbf && low0 && low_.ok) zb_chain();   // the blur's passes from the stored 3D (zb_draw_ for the present scene)
            if (blf && low0 && low_.ok) bl_chain();   // FX-1: the bloom's Q and P from the stored 3D (the add in the present's copy)
            reproj_draw_ = rk == 2;
            cur_w_ = kW;
            cur_h_ = kH;
            if (merged && o5_on()) {   // the 2D stage and the present at 720 x 408 in a display buffer the display scales up
                B3PERF_SCOPE(kCmdPresent);
                b3perf::count(b3perf::kPasses);
                scene_pass(o5_rt_, &o5_surf_[back_], &low_.ds, low_.w, low_.h, fp, items, 3, &low_.tex, sync_[back_], fp.present_scale);
                sceGxmPadHeartbeat(&o5_surf_[back_], sync_[back_]);
                disp_small_[back_] = true;
                ++merged_frames_;
                ++o5_frames_;
            } else if (merged) {   // the upscale, the 2D stage and the present in the display buffer's own scene
                B3PERF_SCOPE(kCmdPresent);
                b3perf::count(b3perf::kPasses);
                scene_pass(rt_, &disp_surf_[back_], &ds_, kW, kH, fp, items, 3, &low_.tex, sync_[back_], fp.present_scale);
                sceGxmPadHeartbeat(&disp_surf_[back_], sync_[back_]);
                ++merged_frames_;
            } else scene_pass(rt_, &scene_surf_, &ds_, kW, kH, fp, items, 2, &low_.tex);
            reproj_draw_ = false;
            zb_draw_ = false;
            bl_draw_ = false;
            if (rk == 1) reproj_kept(fp);
            ++low_frames_;
        } else scene_pass(rt_, &scene_surf_, &ds_, kW, kH, fp, items);
        if (zb_hold_one_) {   // (B3VITA_GXM_ZOOMBLUR_HOLD 2: the frame's statistics as the held two-scene frame's)
            zb_hold_one_n_ += fdone;
            ++zb_n_[zb_.radial ? 0 : 1];
            zb_amount_sum_ += zb_.amount;
            zb_zoom_sum_ += 0.5 * double(zb_.zoom[0][0] + zb_.zoom[0][1]);
            zb_hold_one_ = false;
        }
        ub_mode_ = 0;
        cur_w_ = kW;
        cur_h_ = kH;
        if (!merged && !fdone && !mdone) {   // (the one scene ends with the present's x k)
            B3PERF_SCOPE(kCmdPresent);
            b3perf::count(b3perf::kPasses);
            // the present: the GS frame x present_scale (clamped) into the display buffer
            sceGxmBeginScene(ctx_, 0, rt_, nullptr, nullptr, sync_[back_], &disp_surf_[back_], &ds_);
            sc_meta(kScPresentSep, rt_, &disp_surf_[back_], &ds_, kW, kH);
            state_forget();
            set_full_viewport();
            const float sc[4] = {fp.present_scale, 0, 0, 0};
            fullscreen(present_f_, BlendKey{}, "scale", sc, &scene_tex_, false);
            ta_kick(true);   // (B3VITA_GPU_TA_GATE; the frame's kick came earlier: nothing)
            if (gpu_notify_) {   // the GPU writes the frame's number when the present's fragments are done
                const std::uint64_t k = ++g_submitted_n_;
                SceGxmNotification n;
                n.address = gnote_ + (k % kNotes);
                n.value = unsigned(k);
                gt_kick(true);   // (B3VITA_GPU_TRUE)
                sceGxmEndScene(ctx_, nullptr, &n);
                present_k_[frames_ % 4] = k;   // (B3VITA_GPU_WAITPREV)
                ta_present(k);
                {
                    std::lock_guard<std::mutex> lk(gmu_);
                    Pending f{k, now_ns(), scene3d_end_ns_, 3, p4_slot_};
                    f.fk = b3rmark::g_kind;   // the frame's kind
                    f.cg = cg_tag_;
                    f.cgw = cg_win_;   // (B3VITA_GPU_CRASHSPLIT_GV)
                    f.gc = gtrue_ && b3live::audio_scene::crash().load(std::memory_order_relaxed);
                    f.zb = zbf_frame_;
                    f.ab = std::uint8_t(ab_par_);
                    f.fr = std::uint32_t(frames_);
                    f.buf = std::int8_t(back_);
                    f.sl = std::int8_t(kScPresentSep);
                    f.tg = ta_engaged_ && ta_frame_ == frames_;
                    f.pre = gt_pre_ns_;   // (B3VITA_GPU_TRUE; 0 while off)
                    f.kick = gt_kick_ns_;
                    gt_pre_ns_ = gt_kick_ns_ = 0;
                    g_pending_.push_back(f);
                }
                gcv_.notify_one();
            } else sceGxmEndScene(ctx_, nullptr, nullptr);
            sceGxmPadHeartbeat(&disp_surf_[back_], sync_[back_]);
        }
        ms_frame(fdone, msb_frame);   // (B3VITA_MSAA only): frames by path
        dyn_after(fp, items, rk, low0, fdone ? 1 : one ? 2 : low ? 3 : 0, merged);   // frames by 3D size, the check after a switch
        zbf_frame_ = false;
        for (std::uint64_t g; gpu_done_.pop(g);) {   // the notification thread's measurements, as gpu_frame samples
            b3perf::sample(b3perf::kGpuFrame, g);
            gnote_ns_ += g;
            ++gnote_n_;
        }
        if (gpu_sample) {
            const std::uint64_t g0 = now_ns();
            sceGxmFinish(ctx_);
            const std::uint64_t g = now_ns() - g0;
            b3perf::sample(b3perf::kGpuFrame, g);
            gpu_ns_ += g;
            gpu_this = g;
            ++gpu_n_;
        }
        if (p4_slot_ >= 0) {   // probe 4: the window's CPU-side counts
            p4_draws_[p4_slot_] += draws_ - p4_d0;
            p4_tris_[p4_slot_] += tris_ - p4_t0;
            ++p4_frames_[p4_slot_];
            p4_rep_[p4_slot_] += scene_repeat_;
        }
        p4_slot_ = -1;
        rm_frame.to(b3rmark::kFrameStats);
        const std::uint64_t rp_e2 = now_ns();
        draw_check_frame();
        ++frames_;
        b3perf::count(b3perf::kDraws, draws_ - last_draws_);   // once a frame (not per draw: the count's thread check)
        frame_draws_ += draws_ - last_draws_;
        if (ss_on_) ss_note(ss_in, draws_ - last_draws_);
        hvs_end(draws_ - last_draws_);   // (B3VITA_GXM_HVSUB)
        last_draws_ = draws_;
        // B3VITA_STATS_DEFER (b3gfx_gxm_rlimit.inc): the 300-frame block as a lambda, run here (0; 2: timed) or after the
        // frame's display queue entry at the end of this call (1)
        auto stats300 = [&] {
            ta_line(false);  // (B3VITA_GPU_TA_GATE)
            reproj_line();
            play4_line();
            bl_line();
            sun_line();
            md_line();
            full_line();
            char gpu_txt[64] = "";   // B3VITA_GPU_TIME's samples in the window
            if (gpu_n_) std::snprintf(gpu_txt, sizeof gpu_txt, "; GPU %.2f ms a frame (%u samples)", double(gpu_ns_) / double(gpu_n_) / 1e6, gpu_n_);
            else if (gnote_n_)   // from the notifications (the time after the 3D's EndScene to the present's end)
                std::snprintf(gpu_txt, sizeof gpu_txt, "; GPU %.2f ms a frame (notified, %u)", double(gnote_ns_) / double(gnote_n_) / 1e6, gnote_n_);
            if (gnote_n_) {   // the split by scene (+ the vertex tail and the fragment work after it)
                char part[kParts][96];
                static const char* const names[kParts] = {"whole scene", "3D", "2D + upscale", "present", "vertex tail after a 3D EndScene",
                                                          "O5 one scene", "3D fragment after its vertex end", "reprojected in-between frame (WP-R)"};
                for (int i = 0; i < kParts; ++i) {
                    const std::uint64_t ns = gpart_[i].ns.exchange(0), n = gpart_[i].n.exchange(0), mx = gpart_[i].max.exchange(0);
                    if (n) std::snprintf(part[i], sizeof part[i], " %s %.2f ms (max %.1f, %u)", names[i], double(ns) / double(n) / 1e6, double(mx) / 1e6,
                                         unsigned(n));
                    else part[i][0] = 0;
                }
                const std::uint64_t vl = vnote_late_.exchange(0);
                std::printf("[b3gfx] GPU by scene, after each EndScene (gpu1):%s%s%s%s%s; WP-A split:%s%s (vertex ends already passed when looked at: %llu, "
                            "their times upper bounds)\n",
                            part[0], part[1], part[2], part[3], part[5], part[4], part[6], (unsigned long long)vl);
                char kt[4][112];   // by frame kind
                static const char* const knames[4] = {"other", "tick", "in-between (whole)", "reprojected"};
                for (int i = 0; i < 4; ++i) {
                    const std::uint64_t ns = gkind_[i][0].ns.exchange(0), n = gkind_[i][0].n.exchange(0), mx = gkind_[i][0].max.exchange(0);
                    const std::uint64_t sc = gkind_[i][1].ns.exchange(0);
                    if (n) std::snprintf(kt[i], sizeof kt[i], " %s %u frames: %.2f ms a frame (max %.1f), scenes %.2f ms;", knames[i], unsigned(n),
                                         double(ns) / double(n) / 1e6, double(mx) / 1e6, double(sc) / double(n) / 1e6);
                    else kt[i][0] = 0;
                }
                std::printf("[b3gfx] WP-GPU GPU by frame kind (b3rmark::g_kind, notified):%s%s%s%s\n", kt[1], kt[2], kt[3], kt[0]);
                gbusy_line();
                gtrue_line();   // (B3VITA_GPU_TRUE)
                sc_line();      // (B3VITA_GPU_SCENETIME)
                cg_line();      // (B3VITA_GPU_CRASHSPLIT)
                fxnd_line();    // (B3VITA_GPU_FXNODISC)
                vx_line();      // (B3VITA_GPU_VEXPOSE / VCENSUS / CARZ0 / MSFLUSH_PHASE)
            }
            if (s2d_scenes_) {   // the 2D stage
                const double sc = double(s2d_scenes_);
                std::printf("[b3gfx] 2D stage (gpu5, B3VITA_GPU_2DCULL %d, 2DNODS %d): %.1f draws a scene, culled %.1f no-op + %.1f hidden; upscale hidden "
                            "in %llu of %llu scenes; area %.2f screens drawn of %.2f (%llu sampled, %llu unread draws); covered %.2f; "
                            "gpu6 2DLOW %d: %.1f draws a frame at 720, %.2f screens covered%s\n",
                            cull2d_, nods2d_, double(s2d_draws_) / sc, double(s2d_noop_) / sc, double(s2d_hidden_) / sc,
                            (unsigned long long)s2d_under_, (unsigned long long)s2d_scenes_,
                            s2d_sampled_ ? s2d_area_ / double(s2d_sampled_) : 0.0, s2d_sampled_ ? s2d_area_all_ / double(s2d_sampled_) : 0.0,
                            (unsigned long long)s2d_sampled_, (unsigned long long)s2d_bad_,
                            s2d_sampled_ ? s2d_cover_ / double(s2d_sampled_) : 0.0, low2d_, double(s2d_low_) / sc,
                            s2d_sampled_ ? s2d_low_cover_ / double(s2d_sampled_) : 0.0,
                            s2d_stats_off_ ? "; area sampling off (B3VITA_GXM_2D_STATS_OFF 1)" : "");
                if (shadow_on_)
                    std::printf("[b3gfx] 2D shadow (r9A, B3VITA_GPU_2DSHADOW 1): %zu copies, %.1f KB; in the window %llu taken (%.1f KB read "
                                "from GPU memory), %.1f KB written alongside, %llu dropped, %llu reads from GPU memory (over the limits)\n",
                                std::size_t(std::count_if(shadow_.begin(), shadow_.end(), [](const auto& c) { return !c.empty(); })),
                                double(shadow_total_) / 1024.0, (unsigned long long)shadow_fills_, double(shadow_fill_bytes_) / 1024.0,
                                double(shadow_mirror_bytes_) / 1024.0, (unsigned long long)shadow_drops_, (unsigned long long)shadow_direct_);
                shadow_fills_ = shadow_fill_bytes_ = shadow_mirror_bytes_ = shadow_drops_ = shadow_direct_ = 0;
                s2d_draws_ = s2d_noop_ = s2d_hidden_ = s2d_under_ = s2d_scenes_ = s2d_sampled_ = s2d_bad_ = s2d_low_ = 0;
                s2d_area_ = s2d_area_all_ = s2d_cover_ = s2d_low_cover_ = 0;
            }
            gpu_ns_ = 0;
            gpu_n_ = 0;
            gnote_ns_ = 0;
            gnote_n_ = 0;
            if (low_.ok) {
                std::printf("[b3gfx] 3D at %dx%d (sixty R5): %llu of 300 frames; merged present (gpu4, B3VITA_GPU_MERGE): %llu\n", low_.w, low_.h,
                            (unsigned long long)low_frames_, (unsigned long long)merged_frames_);
                if (o5_ready_ || (o5_ && low_.ok))
                    std::printf("[b3gfx] S84 O5 (B3VITA_GPU_O5 %d): %llu of 300 frames presented at %dx%d, scaled by the display%s\n", o5_ ? 1 : 0,
                                (unsigned long long)o5_frames_, low_.w, low_.h,
                                g_o5_refused.load() ? " (the display REFUSED it: the 960 merged present instead)" : o5_ready_ ? "" : " (not set up)");
                o5_frames_ = 0;
                low_frames_ = 0;
                merged_frames_ = 0;
            }
            flip_line();
            pace_line();
            b1_line();
            inst_line();
            pre_line();
            cp_line();
            cs_line();
            hvpf_line();
            hvs_line();
            rd_line();     // (B3VITA_GXM_REC_DEDUP)
            pg_line();     // (B3NATIVE_POPCORN_GPU)
            cvu_line();
            csl_line();
            uni_line();
            wp5_line();
            rl5_line();
            sd_line();     // (B3VITA_GPU_SPEC_DEPTH)
            upq_line();
            su_line();     // (B3VITA_GXM_SAMEUP)
            wpa_line();
            if (frames_ == 300) std::printf("[b3gfx] uniforms: %u written directly, %u through sceGxmSetUniformDataF (natperf R3); state cache %s\n",
                                            direct_yes_, direct_no_, fast_ ? "on" : "off");
            // The pool's blocks by location, the bytes handed out since the last release, the releases; the live texture / buffer
            // counts (mip-mapped: a running total since the start)
            std::printf("[b3gfx] frame %llu (VBlank %llu)%s: %.0f draws a frame, %u fragment programs, %.1f MB of pool blocks (CDRAM %.1f, "
                        "arena %.1f, user %.1f; %.1f MB handed out, %u releases), %zu live textures, %zu buffers (%llu mip-mapped made since "
                        "the start), %.0f k triangles a frame; draw_frame CPU %.2f ms, display-queue wait %.2f ms a frame%s\n",
                        (unsigned long long)frames_, (unsigned long long)b3vita_vblank(),
                        probe_lvl_ == 2 ? probe2_text() : probe_lvl_ == 3 ? probe3_text() : !probe_ ? "" : probe_mode_ == 0 ? " [probe: normal]" : probe_mode_ == 1 ? " [probe: quarter area]" : probe_mode_ == 2 ? " [probe: no fog]" : " [probe: white textures]",
                        double(frame_draws_) / 300.0,
                        unsigned(fprogs_.size()), double(pool_.bytes()) / 1048576.0, double(pool_.bytes_where(1)) / 1048576.0,
                        double(pool_.bytes_where(2)) / 1048576.0, double(pool_.bytes_where(3)) / 1048576.0,
                        double(g_pool_stat.used.load(std::memory_order_relaxed)) / 1048576.0, g_pool_stat.releases.load(std::memory_order_relaxed),
                        textures_.size(), buffers_.size(), (unsigned long long)mipmapped_, double(tris_) / 300e3,
                        double(cpu_ns_) / 300e6, double(wait_ns_) / 300e6, gpu_txt);
            if (aopq_ || caropq_)
                std::printf("[b3gfx] gpu2: alpha test %.1f draws a frame with discard, %.1f proved to pass (no discard; %zu ranges known); "
                            "car parts %.1f of %.1f a frame unblended\n",
                            double(atest_n_) / 300.0, double(aopq_n_) / 300.0, vmin_.size(), double(caropq_n_) / 300.0, double(car_n_) / 300.0);
            atest_n_ = aopq_n_ = caropq_n_ = car_n_ = 0;
            if (skylate_ > 0 && sky_scenes_) {
                const double sc = double(sky_scenes_);
                std::printf("[b3gfx] sky late (gpu7, B3VITA_GPU_SKYLATE %d): %.1f sky draws a scene drawn after %.0f of %.0f opaque-phase draws "
                            "(%llu scenes)\n",
                            skylate_, double(sky_moved_) / sc, double(sky_run_) / sc, double(sky_p1_) / sc, (unsigned long long)sky_scenes_);
            }
            sky_moved_ = sky_run_ = sky_p1_ = sky_scenes_ = 0;
            if (alate_ > 0 || carvar_)
                std::printf("[b3gfx] gpu8: alpha-tested draws late (B3VITA_GPU_ALATE %d) %.1f a scene (%llu scenes); car parts through "
                            "variants (B3VITA_GPU_CARVAR %d, CARSHARE %d) %.1f a frame\n",
                            alate_, alate_scenes_ ? double(alate_moved_) / double(alate_scenes_) : 0.0, (unsigned long long)alate_scenes_,
                            carvar_ ? 1 : 0, carshare_ ? 1 : 0, double(carvar_n_) / 300.0);
            alate_moved_ = alate_scenes_ = carvar_n_ = 0;
            g2_line();   // (b3gfx_gxm_punch.inc)
            ats_line();  // (b3gfx_gxm_atsplit.inc)
            hv_line();   // (b3gfx_gxm_gpu14.inc)
            gpu16_line();   // (b3gfx_gxm_gpu16.inc)
            br_line();      // (b3gfx_gxm_blurring.inc)
            sh_line();      // (b3gfx_gxm_gpu18.inc)
            g19_line();     // (b3gfx_gxm_gpu19.inc)
            pc_line();      // (b3gfx_gxm_propcard.inc)
            g15_line();  // (b3gfx_gxm_gpu15.inc)
            gpu960_line();   // (b3gfx_gxm_gpu960.inc)
            if (fogalu_) std::printf("[b3gfx] gpu12: fogged mesh draws on the ALU (B3VITA_GPU_FOGALU 1, no fog table read) %.1f a frame\n",
                                     double(fogalu_n_) / 300.0);
            fogalu_n_ = 0;
            if (swz_on_ && frames_ % 3000 == 0) std::printf("[b3gfx] swizzled mip chains (gpu2): %llu made\n", (unsigned long long)swz_n_);
            if (pal_ > 0 && frames_ % 3000 == 0)
                std::printf("[b3gfx] paletted textures (gpu1): %llu made P8, %.1f MB fewer bytes than RGBA\n", (unsigned long long)pal_n_,
                            double(pal_saved_) / 1048576.0);
            wpb_line();
            if (ureuse_) std::printf("[b3gfx] uniform buffers reused (natfps R4): %.0f vertex, %.0f fragment a frame\n",
                                     double(ureused_v_) / 300.0, double(ureused_f_) / 300.0);
            ureused_v_ = ureused_f_ = 0;
            if (frameub_ && arena_state_ != 0)
                std::printf("[b3gfx] gxmub: %.0f draws replayed, %.0f written, %.1f copied forward, %.1f in ring buffers (arena full) a frame\n",
                            double(ub_hits_) / 300.0, double(ub_built_) / 300.0, double(ub_copied_) / 300.0, double(ub_full_) / 300.0);
            ub_hits_ = ub_built_ = ub_copied_ = ub_full_ = 0;
            if (carub_)
                std::printf("[b3gfx] carub: %.1f car draws through %.1f car blocks a frame (%.1f ring full; variants %s / %s)\n",
                            double(carub_draws_) / 300.0, double(carub_blocks_) / 300.0, double(carub_full_) / 300.0,
                            carub_vv_ ? "v ready" : "v not ready", carub_ == 2 ? "f as before" : carub_fv_ ? "f ready" : "f not ready");
            carub_draws_ = carub_blocks_ = carub_full_ = 0;
            cb_line();
            cpu_ns_ = wait_ns_ = 0;
            tris_ = 0;
            std::fflush(stdout);
            frame_draws_ = 0;
        };
        const bool stats_due = frames_ % 300 == 0;
        if (stats_due && !rl6_defer()) rl6_run(stats300);
        if (const unsigned n = g_shot_request.exchange(0, std::memory_order_acq_rel)) {   // n frames from now
            const unsigned long now = static_cast<unsigned long>(b3vita_vblank());
            for (unsigned k = 0; k < n; ++k) shots_.push_back(now + k);
            std::sort(shots_.begin(), shots_.end());
            shots_.erase(std::unique(shots_.begin(), shots_.end()), shots_.end());
        }
        if (!shots_.empty() && b3vita_vblank() >= shots_.front()) {
            sceGxmFinish(ctx_);
            // B3VITA_SHOT_TAG=<tag> names them logs/shot_<tag>_<VBlank>.raw
            static const std::string tag = [] { const char* t = std::getenv("B3VITA_SHOT_TAG"); return t && *t ? std::string(t) + "_" : std::string(); }();
            const std::string path = "ux0:data/burnout3/logs/shot_" + tag + std::to_string(shots_.front()) + ".raw";
            const unsigned shot_bytes = disp_small_[back_] ? 4u * kO5Pitch * unsigned(low_.h) : 4u * kStride * kH;   // (720 x 408, pitch 768)
            // B3VITA_SHOT_ASYNC (default 1): the frame's bytes copied now and written to the card by a writer thread
            static const bool shot_async = [] { const char* e = std::getenv("B3VITA_SHOT_ASYNC"); return !(e && *e == '0'); }();
            // The bytes come over by DMA (sceDmacMemcpy in 256 KB pieces: a CPU read of the uncached CDRAM buffer is slow; a refused
            // piece is copied by the CPU) and one writer thread takes the shots from a queue (drained in the destructor)
            char shot_note[96] = "";
            if (shot_async) {
                // At most 4 shots wait for the writer (else the heap runs out); another waits here for room
                if (!shot_th_.empty()) {
                    std::unique_lock<std::mutex> lk(shot_mu_);
                    shot_cv_.wait(lk, [this] { return shot_q_.size() < 4; });
                }
                const std::uint64_t c0 = now_ns();
                std::vector<std::uint8_t> px(shot_bytes);
                const std::uint8_t* src = static_cast<const std::uint8_t*>(disp_[back_].base);
                unsigned done = 0;
                int derr = shot_dma_bad_ ? -1 : 0;
                while (!derr && done < shot_bytes) {
                    const unsigned k = std::min(shot_bytes - done, 256u * 1024u);
                    if (const int r = sceDmacMemcpy(px.data() + done, src + done, k); r < 0) { derr = r; break; }
                    done += k;
                }
                if (done < shot_bytes) std::memcpy(px.data() + done, src + done, shot_bytes - done);
                if (derr && !shot_dma_bad_) {
                    shot_dma_bad_ = true;
                    std::printf("[b3gfx] FE-12 shot: sceDmacMemcpy refused (0x%08X): the CPU copies\n", unsigned(derr));
                } else if (!derr && !shot_dma_checked_) {   // the first DMA copy against the CPU's (the bytes must be the same)
                    shot_dma_checked_ = true;
                    const bool same = std::memcmp(px.data(), src, shot_bytes) == 0;
                    std::printf("[b3gfx] FE-12 shot: the first DMA copy %s the CPU's view of the display buffer%s\n", same ? "equals" : "DIFFERS FROM",
                                same ? "" : ": the CPU copies from now on (this one too)");
                    if (!same) {
                        shot_dma_bad_ = true;
                        derr = -1;
                        std::memcpy(px.data(), src, shot_bytes);
                    }
                }
                std::snprintf(shot_note, sizeof shot_note, " (async, copied in %.1f ms by %s)", double(now_ns() - c0) / 1e6, derr ? "the CPU" : "DMA");
                {
                    std::lock_guard<std::mutex> lk(shot_mu_);
                    shot_q_.emplace_back(path, std::move(px));
                }
                shot_cv_.notify_all();
                if (shot_th_.empty())
                    shot_th_.emplace_back([this] {
                        for (;;) {
                            std::pair<std::string, std::vector<std::uint8_t>> job;
                            {
                                std::unique_lock<std::mutex> lk(shot_mu_);
                                shot_cv_.wait(lk, [this] { return shot_quit_ || !shot_q_.empty(); });
                                if (shot_q_.empty()) return;   // (quit, every shot written)
                                job = std::move(shot_q_.front());
                                shot_q_.pop_front();
                            }
                            shot_cv_.notify_all();   // (a shot waiting for room)
                            const SceUID fd = sceIoOpen(job.first.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                            if (fd >= 0) {
                                sceIoWrite(fd, job.second.data(), job.second.size());
                                sceIoClose(fd);
                            }
                        }
                    });
            } else {
                const SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (fd >= 0) {
                    sceIoWrite(fd, disp_[back_].base, shot_bytes);
                    sceIoClose(fd);
                }
            }
            std::printf("[b3gfx] shot at VBlank %llu%s: %s\n", (unsigned long long)b3vita_vblank(), shot_note, path.c_str());
            std::fflush(stdout);
            shots_.erase(shots_.begin());
        }
        rm_frame.to(b3rmark::kDisplayQueue);
        const std::uint64_t t1 = now_ns();
        const FlipData flip{disp_[back_].base, frames_, t1, disp_small_[back_] ? unsigned(low_.w) : unsigned(kW),
                            disp_small_[back_] ? unsigned(low_.h) : unsigned(kH), disp_small_[back_] ? kO5Pitch : unsigned(kStride),
                            front_, next_target_, next_min_};   // (the buffer let go of; its VBlank)
        next_target_ = 0;
        next_min_ = 1;
        {
            B3PERF_SCOPE(kAcquire);   // the display-queue wait (a GPU- or display-bound frame waits here)
            sceGxmDisplayQueueAddEntry(sync_[front_], sync_[back_], &flip);
        }
        queue_wait_all_ += now_ns() - t1;   // (display_info)
        rm_frame.to(b3rmark::kFrameTail);
        if (rl6_mode_) {   // flip_drain's time (the flips file's lines, formatted on this thread)
            const std::uint64_t fd0 = now_ns();
            flip_drain();
            rl6_fd(now_ns() - fd0);
        } else flip_drain();
        const std::uint64_t t2 = now_ns();
        if (rp_.ok) {   // before the scenes (waits, checks), the scenes, the stats / logs / shots, the display queue
            auto& k = rp_.part[rk];
            k[0] += t0 - rp_e0;
            k[1] += rp_e2 - t0;
            k[2] += t1 - rp_e2;
            k[3] += t2 - t1;
            ++rp_.part_n[rk];
        }
        cpu_ns_ += t1 - t0 - gpu_this;
        if (ab_on_) {   // draw_frame CPU by parity
            ab_cpu_[ab_par_] += t1 - t0 - gpu_this;
            ++ab_cpu_n_[ab_par_];
        }
        wait_ns_ += t2 - t1;
        lf_frame(lf_in, lf_a, lf_b, t0, lf_adopt, gpu_this, rp_e2, t1, t2);   // (B3VITA_LONGFRAME)
        pl_frame(t1 - t0 - gpu_this, t2 - t1);   // (B3VITA_PLAYLOG: the stamps above, no clock read but its own)
        if (stats_due && rl6_defer()) rl6_run(stats300);   // the frame queued first
        front_ = back_;
        back_ = (back_ + 1) % nbufs_;
        return true;
    }

    // ---- The flips (display_callback) ------------------------------------------------------------------------------
    // B3VITA_FLIP_LOG=<file>: a line a flip ("flip <frame> vc <VBlank> int <VBlanks since last> held <VBlanks waited>
    // q <queue us> f <flip us>"), written here from the display thread's ring (lost lines counted)
    static int hold_default() {
        // (the 60 mode only; the 30 mode's hold stays opt-in, default 0)
        if (const char* e = std::getenv("B3VITA_GPU_HOLD"); e && *e) return std::clamp(std::atoi(e), 0, 4);
        return 0;
    }
    // Written by its own thread (b3live/async_file.h): synchronous card writes stalled the render thread
    b3live::AsyncFile* flip_log_ = [] { const char* e = std::getenv("B3VITA_FLIP_LOG"); return e && *e ? b3live::AsyncFile::open(e) : nullptr; }();
    unsigned flip_tail_ = 0;
    std::uint64_t flip_lost_ = 0, flip_hist_last_[5] = {}, flip_held_last_ = 0, flip_heldvb_last_ = 0;
    void flip_drain() {
        lf_scan();   // (B3VITA_LONGFRAME)
        lfl_scan();   // (B3VITA_LONGFLIP)
        const unsigned head = g_flip_head.load(std::memory_order_acquire);
        if (!flip_log_) {
            flip_tail_ = head;
            return;
        }
        if (head - flip_tail_ > kFlipRing) {
            flip_lost_ += head - flip_tail_ - kFlipRing;
            flip_tail_ = head - kFlipRing;
        }
        // "gv <game VBlank>" appended: vc is the display's VBlank count, which runs ahead of the game's through loads
        const unsigned long long gv = (unsigned long long)b3vita_vblank();
        for (; flip_tail_ != head; ++flip_tail_) {
            const FlipRec r = g_flip_ring[flip_tail_ % kFlipRing];
            // " gd <us>" the GPU's present done (0: not stamped); with B3VITA_GXM_SUBSTAMP=1 also " sj sd fw fn dr" (the submitter's
            // run_jobs start, draw_frame start, dynbuf fence waits, the frame's draws). Appended after gv.
            const unsigned gi = unsigned(r.frame % kFlipRing);
            const std::uint64_t gd = r.frame && g_gpu_done_fr[gi].load(std::memory_order_acquire) == r.frame
                                         ? g_gpu_done_ns[gi].load(std::memory_order_relaxed) / 1000u : 0;
            if (ss_on_) {
                SubRec sr;
                if (!ss_ring_.empty() && r.frame && ss_ring_[gi].frame == r.frame) sr = ss_ring_[gi];
                flip_log_->printf("flip %llu vc %u int %u held %u q %llu f %llu gv %llu gd %llu sj %llu sd %llu fw %llu fn %llu dr %llu\n",
                                  (unsigned long long)r.frame, r.vcount, r.interval, r.held, (unsigned long long)(r.submit_ns / 1000u),
                                  (unsigned long long)(r.flip_ns / 1000u), gv, (unsigned long long)gd, (unsigned long long)(sr.jobs / 1000u),
                                  (unsigned long long)(sr.df / 1000u), (unsigned long long)(sr.fw / 1000u), (unsigned long long)sr.fn,
                                  (unsigned long long)sr.draws);
            } else
                flip_log_->printf("flip %llu vc %u int %u held %u q %llu f %llu gv %llu gd %llu\n", (unsigned long long)r.frame, r.vcount, r.interval,
                                  r.held, (unsigned long long)(r.submit_ns / 1000u), (unsigned long long)(r.flip_ns / 1000u), gv, (unsigned long long)gd);
        }
        if (frames_ % 300 == flip_flush_phase_) flip_log_->flush();   // (the writer thread writes; this thread does not wait)
    }
    // Submitter stamps (b3live/substamp.h, B3VITA_GXM_SUBSTAMP=1): kept by frame number until flip_drain writes that
    // flip's line (render thread both sides). The ring is made once at the first frame with the switch on.
    const bool ss_on_ = b3live::substamp_on();
    struct SubRec {
        std::uint64_t frame = 0, jobs = 0, df = 0, fw = 0, fn = 0, draws = 0;   // jobs / df: substamp_now_ns (0: none); fw ns
    };
    std::vector<SubRec> ss_ring_;
    std::uint64_t ss_fw0_ = 0, ss_fn0_ = 0;
    // draw_frame_items after ++frames_: df_in its start, draws the frame's draws
    void ss_note(std::uint64_t df_in, std::uint64_t draws) {
        if (ss_ring_.empty()) ss_ring_.resize(kFlipRing);
        SubRec& r = ss_ring_[frames_ % kFlipRing];
        r.frame = frames_;
        r.jobs = b3live::g_sub_jobs_ns.exchange(0, std::memory_order_relaxed);   // (the pipe's submitter: this thread, before draw_frame)
        r.df = df_in;
        r.fw = lf_dyn_ns_ - ss_fw0_;   // (db_fence's waits since the start, kept with LONGFRAME off too)
        r.fn = lf_dyn_n_ - ss_fn0_;
        ss_fw0_ = lf_dyn_ns_;
        ss_fn0_ = lf_dyn_n_;
        r.draws = draws;
    }
    // the 300-frame line: the window's flip intervals and the totals since the start
    void flip_line() {
        std::uint64_t h[5], w[5], all = 0, wall = 0;
        for (int i = 0; i < 5; ++i) {
            h[i] = g_flip_hist[i].load(std::memory_order_relaxed);
            w[i] = h[i] - flip_hist_last_[i];
            flip_hist_last_[i] = h[i];
            all += h[i];
            wall += w[i];
        }
        const std::uint64_t hf = g_held_flips.load(std::memory_order_relaxed), hv = g_held_vblanks.load(std::memory_order_relaxed);
        // The window's worst 1 s (fewest frames shown in any 60 VBlanks; vita/tools/play_fps.py)
        const unsigned w1 = g_flip_w1s_min.exchange(~0u, std::memory_order_relaxed);
        char w1s[48] = "";
        if (w1 != ~0u) std::snprintf(w1s, sizeof w1s, "; worst 1 s %u frames", w1);
        std::printf("[b3gfx] flips (S84 A0, B3VITA_GPU_HOLD %d): window %llu: 1 VBlank %llu, 2 %llu, 3 %llu, 4 %llu, 5+ %llu; held %llu (%llu VBlanks); "
                    "since start %llu: %llu / %llu / %llu / %llu / %llu, held %llu (%llu VBlanks)%s%s\n",
                    g_hold.load(std::memory_order_relaxed), (unsigned long long)wall, (unsigned long long)w[0], (unsigned long long)w[1],
                    (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4], (unsigned long long)(hf - flip_held_last_),
                    (unsigned long long)(hv - flip_heldvb_last_), (unsigned long long)all, (unsigned long long)h[0], (unsigned long long)h[1],
                    (unsigned long long)h[2], (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)hf, (unsigned long long)hv,
                    flip_lost_ ? "; flip log lines lost" : "", w1s);
        if (wall)   // the window's shares of 1-, 2- and 3+-VBlank frames
            std::printf("[b3gfx] GPU-14 flip shares (window %llu frames): 1 VBlank %.1f%%, 2 VBlanks %.1f%%, 3+ VBlanks %.1f%%\n",
                        (unsigned long long)wall, 100.0 * double(w[0]) / double(wall), 100.0 * double(w[1]) / double(wall),
                        100.0 * double(w[2] + w[3] + w[4]) / double(wall));
        flip_held_last_ = hf;
        flip_heldvb_last_ = hv;
    }

    // ---- The display's VBlank clock, the frames' target VBlanks, the flips (src/b3replay/pace1.h) ----
    std::uint64_t next_target_ = 0, queue_wait_all_ = 0;
    int next_min_ = 1;
    unsigned pace_tail_ = 0;
    bool pace_tail_set_ = false;
    std::uint64_t pf0_vc_ = 0, pf0_ns_ = 0;   // the first flip seen: the period's base
    bool display_info(DisplayInfo& d) override {
        d.vcount = vc_now64();
        d.queued = frames_;
        d.shown = g_frame_shown.load(std::memory_order_acquire);
        d.queue_wait_ns = queue_wait_all_;
        d.gpu_p90_ms = pg_p90_ms();
        d.period_ns = 1e9 / 59.94;
        d.vblank_ns = 0;
        std::uint64_t vc = 0, ns = 0;
        if (last_flip_load(vc, ns)) {
            if (!pf0_vc_ || vc < pf0_vc_) { pf0_vc_ = vc; pf0_ns_ = ns; }
            if (vc >= pf0_vc_ + 600 && ns > pf0_ns_) {   // the period from the flips 10 s and more apart (a sane range only)
                const double p = double(ns - pf0_ns_) / double(vc - pf0_vc_);
                if (p > 16.2e6 && p < 17.2e6) d.period_ns = p;
            }
            d.vblank_ns = ns + std::uint64_t(double(d.vcount >= vc ? d.vcount - vc : 0) * d.period_ns);
        }
        return true;
    }
    // B3NATIVE_PACE_GPU: each frame's GPU busy (present done minus the later of its start and the previous frame's, less the
    // display wait) in a ring of 32; the p90 of the newest 20 (0: fewer)
    std::atomic<std::uint32_t> pg_ring_[32] = {};
    std::atomic<unsigned> pg_head_{0};
    void pg_note(std::uint64_t ns) {
        const unsigned h = pg_head_.load(std::memory_order_relaxed);
        pg_ring_[h % 32].store(std::uint32_t(std::min<std::uint64_t>(ns / 1000u, 0xFFFFFFFFu)), std::memory_order_relaxed);
        pg_head_.store(h + 1, std::memory_order_release);
    }
    double pg_p90_ms() const {
        const unsigned h = pg_head_.load(std::memory_order_acquire);
        if (h < 20) return 0.0;
        std::uint32_t v[20];
        for (unsigned i = 0; i < 20; ++i) v[i] = pg_ring_[(h - 1 - i) % 32].load(std::memory_order_relaxed);
        std::nth_element(v, v + 17, v + 20);   // the 18th of 20 (p90)
        return double(v[17]) * 1e-3;
    }
    void display_target(std::uint64_t vcount, int min_interval) override {
        next_target_ = vcount;
        next_min_ = std::clamp(min_interval, 1, 4);
    }
    void set_front_hold(int vblanks) override { g_front_hold.store(std::clamp(vblanks, 0, 4), std::memory_order_relaxed); }
    void set_cadence45(bool on) override { g_cadence45.store(on, std::memory_order_relaxed); }
    std::size_t take_flips(FlipInfo* out, std::size_t max) override {
        const unsigned head = g_flip_head.load(std::memory_order_acquire);
        if (!pace_tail_set_) { pace_tail_ = head; pace_tail_set_ = true; }   // (from the first call on)
        if (head - pace_tail_ > kFlipRing) pace_tail_ = head - kFlipRing;
        std::size_t n = 0;
        for (; pace_tail_ != head && n < max; ++pace_tail_, ++n) {
            const FlipRec& r = g_flip_ring[pace_tail_ % kFlipRing];
            FlipInfo& f = out[n];
            f.frame = r.frame;
            f.vcount = r.vc64;
            f.target = r.target;
            f.queued_ns = r.submit_ns ? b3live::clock_ns() - (now_ns() - r.submit_ns) : 0;   // (draw_frame's stamp on the loop's clock)
            f.ready_ns = r.ready_ns;
            f.flip_ns = r.flip_ns_live;
            f.interval = r.interval;
        }
        return n;
    }
    void pace_line() {   // every 300 frames with the flips line, when targets are in use
        const std::uint64_t n = g_target_frames.load(std::memory_order_relaxed);
        if (!n) return;
        std::printf("[b3gfx] PACE-1 display targets: %llu frames with a target VBlank, %llu held for it (%llu VBlanks)\n", (unsigned long long)n,
                    (unsigned long long)g_target_held.load(std::memory_order_relaxed), (unsigned long long)g_target_held_vb.load(std::memory_order_relaxed));
    }

    // B3VITA_GXM_SELFTEST=<n>: every n-th frame also drawn offscreen with the fast paths off and on, compared byte for byte
    // (~4 MB more memory, a slow frame)
    void selftest(const FrameParams& fp, const Items& items) {
        wpb_selftest(fp, items);   // (VFOG: both sides of the checks below alike; the car variants' pair without it)
        std::vector<std::uint8_t> off, on;
        carub_live_ = false;   // checked on its own below
        cb_force_off_ = true;  // checked on its own below
        const bool al0 = alate_force_off_, cv0 = carvar_force_off_;
        alate_force_off_ = carvar_force_off_ = true;   // checked on their own below (ALATE may differ at ties)
        const bool cp0 = cp_force_off_;
        cp_force_off_ = true;   // checked on its own (cp_selftest)
        fast_ = false;
        const bool a = draw_offscreen(kW, kH, fp, items, off);
        fast_ = true;
        const bool b = draw_offscreen(kW, kH, fp, items, on);
        alate_force_off_ = al0;
        carvar_force_off_ = cv0;
        cp_force_off_ = cp0;
        carub_live_ = true;
        cb_force_off_ = false;
        std::size_t differ = 0;
        for (std::size_t i = 0; a && b && i < off.size() && i < on.size(); ++i) differ += off[i] != on[i];
        ++selftest_runs_;
        if (differ) ++selftest_bad_;
        std::printf("[b3gfx] selftest frame %llu: %zu items, fast paths %s (%zu bytes differ; %u of %u checks differed)\n",
                    (unsigned long long)frames_, items.size(), !a || !b ? "NOT CHECKED (no offscreen target)" : differ ? "DIFFER" : "identical", differ,
                    selftest_bad_, selftest_runs_);
        if (carub_) {
            // The frame with the car blocks (fast paths on) against `on` (the same without them), byte for byte
            std::vector<std::uint8_t> cu;
            const std::uint64_t d0 = carub_draws_, k0 = carub_blocks_;
            const bool c = draw_offscreen(kW, kH, fp, items, cu);
            std::size_t cd = 0;
            for (std::size_t i = 0; b && c && i < on.size() && i < cu.size(); ++i) cd += on[i] != cu[i];
            ++carub_runs_;
            if (cd || !b || !c) ++carub_bad_;
            std::printf("[b3gfx] selftest frame %llu (carub %d): %llu car draws through %llu car blocks: %s (%zu bytes differ; %u of %u checks bad)\n",
                        (unsigned long long)frames_, carub_, (unsigned long long)(carub_draws_ - d0), (unsigned long long)(carub_blocks_ - k0),
                        !b || !c ? "NOT CHECKED" : cd ? "DIFFER" : "identical", cd, carub_bad_, carub_runs_);
        }
        cb_selftest(fp, items);   // (b3gfx_gxm_carblk.inc)
        if (merge_ > 0 && low_ok(items) && merge_ok(fp) && !full3d_) merge_selftest(fp, items);   // (at 960 the full-size check)
        if (skylate_ > 0) {   // the frame with the sky first and after the opaque run, byte for byte
            std::vector<std::uint8_t> s0, s1;
            const bool pe = p4_sky_early_;
            p4_sky_early_ = false;
            sky_force_off_ = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            sky_force_off_ = false;
            const std::uint64_t r0 = sky_run_, p0 = sky_p1_, m0 = sky_moved_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            p4_sky_early_ = pe;
            std::size_t sd = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) sd += s0[i] != s1[i];
            ++sky_runs_;
            if (sd || !c || !d) ++sky_bad_;
            std::printf("[b3gfx] selftest frame %llu (sky after the opaque world, gpu7): %llu sky draws after %llu of %llu opaque-phase draws: %s "
                        "(%zu bytes differ; %u of %u checks bad)\n",
                        (unsigned long long)frames_, (unsigned long long)(sky_moved_ - m0), (unsigned long long)(sky_run_ - r0),
                        (unsigned long long)(sky_p1_ - p0), !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd, sky_bad_, sky_runs_);
        }
        if (alate_ > 0) {   // the frame with the alpha-tested draws in list order and late (ties may differ: counted)
            std::vector<std::uint8_t> s0, s1;
            const bool keep = alate_force_off_;
            alate_force_off_ = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            alate_force_off_ = false;
            const std::uint64_t m0 = alate_moved_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            alate_force_off_ = keep;
            std::size_t sd = 0, px = 0;
            for (std::size_t i = 0; c && d && i + 3 < s0.size() && i + 3 < s1.size(); i += 4) {
                const std::size_t n = (s0[i] != s1[i]) + (s0[i + 1] != s1[i + 1]) + (s0[i + 2] != s1[i + 2]) + (s0[i + 3] != s1[i + 3]);
                sd += n;
                px += n != 0;
            }
            ++alate_runs_;
            if (sd || !c || !d) ++alate_bad_;
            std::printf("[b3gfx] selftest frame %llu (alpha-tested draws late, gpu8): %llu draws moved: %s (%zu bytes / %zu pixels differ: "
                        "coplanar ties; %u of %u checks not identical)\n",
                        (unsigned long long)frames_, (unsigned long long)(alate_moved_ - m0), !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical",
                        sd, px, alate_bad_, alate_runs_);
        }
        g2_selftest(fp, items);   // (b3gfx_gxm_punch.inc)
        if (carvar_) {   // the car parts through the uber shader and through the variants, byte for byte
            std::vector<std::uint8_t> s0, s1;
            const bool keep = carvar_force_off_, vf = vfog_force_off_;
            vfog_force_off_ = true;   // the uber shader has no per-vertex fog
            carvar_force_off_ = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            carvar_force_off_ = false;
            const std::uint64_t v0 = carvar_n_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            carvar_force_off_ = keep;
            vfog_force_off_ = vf;
            std::size_t sd = 0, big = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) {
                sd += s0[i] != s1[i];
                big += std::abs(int(s0[i]) - int(s1[i])) > 2;
            }
            ++carvar_runs_;
            if (sd || !c || !d) ++carvar_bad_;
            std::printf("[b3gfx] selftest frame %llu (car variants, gpu8, CARSHARE %d): %llu car parts through variants: %s (%zu bytes differ, "
                        "%zu by more than 2; %u of %u checks bad)\n",
                        (unsigned long long)frames_, carshare_ ? 1 : 0, (unsigned long long)(carvar_n_ - v0),
                        !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd, big, carvar_bad_, carvar_runs_);
        }
        // Each switch off and on with the rest live (fast paths on), byte for byte (all exact)
        auto s84_check = [&](const char* what, bool& flag, bool off_value, std::uint64_t* used, unsigned& runs, unsigned& bad) {
            std::vector<std::uint8_t> s0, s1;
            const bool keep = flag;
            flag = off_value;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            flag = !off_value;
            const std::uint64_t u0 = used ? *used : 0;
            const B1Count k0 = b1c_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            const std::uint64_t un = used ? *used - u0 : b1c_.car_vreuse - k0.car_vreuse + b1c_.car_freuse - k0.car_freuse;
            flag = keep;
            std::size_t sd = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) sd += s0[i] != s1[i];
            ++runs;
            if (sd || !c || !d) ++bad;
            std::printf("[b3gfx] selftest frame %llu (%s): %llu %s: %s (%zu bytes differ; %u of %u checks bad)\n", (unsigned long long)frames_, what,
                        (unsigned long long)un, used ? "draws through it" : "car buffers reused", !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical",
                        sd, bad, runs);
        };
        if (b1_) s84_check("S84 B1 draw cache", b1_, false, nullptr, b1_runs_, b1_bad_);
        if (carslim_) s84_check("WP-A CARSLIM car uniforms", carslim_, false, &csl_n_, csl_runs_, csl_bad_);
        uni_selftest(s84_check);   // the uniform images and the flush state keep, off and on
        wp5_selftest(s84_check);   // CARHOIST off and on
        if (vtrim_) s84_check("S84 A4 mesh vertex trim, B3VITA_GPU_VTRIM", vtrim_force_off_, true, &vtrim_n_, vtrim_runs_, vtrim_bad_);
        if (inst_on_) {   // without the instanced runs and with them (the record ring's slot rewound for each pass)
            std::size_t sd = 0;
            std::uint64_t un = 0;
            const bool ok = inst_compare(fp, items, &sd, &un);
            ++inst_runs_;
            if (sd || !ok) ++inst_bad_;
            std::printf("[b3gfx] selftest frame %llu (WP4 instanced runs, B3VITA_GXM_INST): %llu draws through it: %s (%zu bytes differ; %u of "
                        "%u checks bad)\n", (unsigned long long)frames_, (unsigned long long)un, !ok ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd,
                        inst_bad_, inst_runs_);
        }
        if (carvv_) s84_check("S84 A4 car vertex variants, B3VITA_GPU_CARVV", carvv_force_off_, true, &carvv_n_, carvv_runs_, carvv_bad_);
        if (carvar_ && carfast_) {   // the variants with CF_FAST and without (bytes off by 1-2 at most)
            std::vector<std::uint8_t> s0, s1;
            const bool keep = carfast_force_off_;
            carfast_force_off_ = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            carfast_force_off_ = false;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            carfast_force_off_ = keep;
            std::size_t sd = 0, big = 0;
            int mx = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) {
                const int df = std::abs(int(s0[i]) - int(s1[i]));
                sd += df != 0;
                big += df > 2;
                mx = std::max(mx, df);
            }
            ++carfast_runs_;
            if (big || !c || !d) ++carfast_bad_;
            std::printf("[b3gfx] selftest frame %llu (car env polynomial, gpu11 CARFAST): %s (%zu bytes differ, %zu by more than 2, max %d; "
                        "%u of %u checks bad)\n",
                        (unsigned long long)frames_, !c || !d ? "NOT CHECKED" : big ? "DIFFER" : sd ? "equivalent" : "identical", sd, big, mx,
                        carfast_bad_, carfast_runs_);
        }
        if (fogalu_) {   // the fogged mesh variants by the table and on the ALU (a 1/128 step flips now and then)
            std::vector<std::uint8_t> s0, s1;
            const bool keep = fogalu_force_off_;
            fogalu_force_off_ = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            fogalu_force_off_ = false;
            const std::uint64_t n0 = fogalu_n_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            fogalu_force_off_ = keep;
            std::size_t sd = 0, big = 0;
            int mx = 0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) {
                const int df = std::abs(int(s0[i]) - int(s1[i]));
                sd += df != 0;
                big += df > 2;
                mx = std::max(mx, df);
            }
            ++fogalu_runs_;
            if (big || !c || !d) ++fogalu_bad_;
            std::printf("[b3gfx] selftest frame %llu (fog on the ALU, gpu12 FOGALU): %llu draws: %s (%zu bytes differ, %zu by more than 2, "
                        "max %d; %u of %u checks bad)\n",
                        (unsigned long long)frames_, (unsigned long long)(fogalu_n_ - n0),
                        !c || !d ? "NOT CHECKED" : big ? "DIFFER" : sd ? "equivalent" : "identical", sd, big, mx, fogalu_bad_, fogalu_runs_);
        }
        if (frameub_ && ub_arena_ok()) {
            // The frame the usual way and with the camera buffer + the replay of the last live scene's records, compared byte for byte
            const int sw = rec_ok_ ? rec_key_.i[0] : kW, sh = rec_ok_ ? rec_key_.i[1] : kH;
            std::vector<std::uint8_t> u0, u1;
            const bool c = draw_offscreen(sw, sh, fp, items, u0);
            const std::uint64_t h0 = ub_hits_, b0 = ub_built_;
            ub_mode_ = 3;
            const bool d = draw_offscreen(sw, sh, fp, items, u1);
            ub_mode_ = 0;
            std::size_t ud = 0;
            for (std::size_t i = 0; c && d && i < u0.size() && i < u1.size(); ++i) ud += u0[i] != u1[i];
            ++ub_runs_;
            if (ud || !c || !d) ++ub_bad_;
            std::printf("[b3gfx] selftest frame %llu (gxmub, %dx%d): %llu draws replayed, %llu written: %s (%zu bytes differ; %u of %u checks bad)\n",
                        (unsigned long long)frames_, sw, sh, (unsigned long long)(ub_hits_ - h0), (unsigned long long)(ub_built_ - b0),
                        !c || !d ? "NOT CHECKED" : ud ? "DIFFER" : "identical", ud, ub_bad_, ub_runs_);
        }
        pre_selftest(fp, items);
        cp_selftest(fp, items);
        std::fflush(stdout);
    }
    // The low-size frame through the three scenes and through the merged present, byte for byte, at 960 x 544 offscreen
    void merge_selftest(const FrameParams& fp, const Items& items) {
        Off* o = offscreen_target(kW, kH);
        if (!o) return;
        auto read = [&](std::vector<std::uint8_t>& out) {
            out.resize(std::size_t(kW) * kH * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < kH; ++y) std::memcpy(out.data() + std::size_t(y) * kW * 4, src + std::size_t(y) * o->stride * 4, std::size_t(kW) * 4);
        };
        std::vector<std::uint8_t> ref, got;
        scene_pass(low_.rt, &low_.surf, &low_.ds, low_.w, low_.h, fp, items, 1);
        scene_pass(o->rt, &o->scene_surf, &o->ds, kW, kH, fp, items, 2, &low_.tex);
        sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
        state_forget();
        cur_w_ = kW;
        cur_h_ = kH;
        set_full_viewport();
        const float sc[4] = {fp.present_scale, 0, 0, 0};
        fullscreen(present_f_, BlendKey{}, "scale", sc, &o->scene_tex, false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        sceGxmFinish(ctx_);
        read(ref);
        std::memset(o->out.base, 0x5A, std::size_t(o->stride) * kH * 4);   // (a merged scene that wrote nothing cannot match)
        scene_pass(low_.rt, &low_.surf, &low_.ds, low_.w, low_.h, fp, items, 1);
        scene_pass(o->rt, &o->out_surf, &o->ds, kW, kH, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        cur_w_ = kW;
        cur_h_ = kH;
        read(got);
        std::size_t differ = 0, over2 = 0;
        int maxd = 0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            const int d = std::abs(int(ref[i]) - int(got[i]));
            differ += d != 0;
            over2 += d > 2;
            maxd = std::max(maxd, d);
        }
        // The merged present with the 2D culling and the depth-less 2D scene off (reference) and on, byte for byte
        if (cull2d_ > 0 || nods2d_ > 0) {
            std::vector<std::uint8_t> r5, g5;
            std::uint64_t culled = 0;
            for (int pass = 0; pass < 2; ++pass) {
                std::memset(o->out.base, 0x5A, std::size_t(o->stride) * kH * 4);
                gpu5_off_ = pass == 0;
                scene_pass(low_.rt, &low_.surf, &low_.ds, low_.w, low_.h, fp, items, 1);
                scene_pass(o->rt, &o->out_surf, &o->ds, kW, kH, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
                if (pass) for (const std::uint8_t c : o2d_) culled += c != 0;
                const bool uh = under_hidden_;
                gpu5_off_ = false;
                sceGxmFinish(ctx_);
                read(pass ? g5 : r5);
                if (pass) culled += uh ? 1000 : 0;
            }
            cur_w_ = kW;
            cur_h_ = kH;
            std::size_t d5 = 0;
            for (std::size_t i = 0; i < r5.size() && i < g5.size(); ++i) d5 += r5[i] != g5[i];
            ++gpu5_runs_;
            if (d5) ++gpu5_bad_;
            std::printf("[b3gfx] selftest frame %llu (2D culling + no depth, gpu5): %s (%zu bytes differ; %llu 2D draws culled%s; %u of %u checks differed)\n",
                        (unsigned long long)frames_, d5 ? "DIFFER" : "identical", d5, (unsigned long long)(culled % 1000),
                        culled >= 1000 ? ", upscale hidden" : "", gpu5_bad_, gpu5_runs_);
        }
        // The merged present with the leading large 2D layers at 720 (B3VITA_GPU_2DLOW) against `got` (all at 960): differs by
        // design when layers move
        if (low2d_ > 0) {
            std::vector<std::uint8_t> g6;
            std::memset(o->out.base, 0x5A, std::size_t(o->stride) * kH * 4);
            cur_w_ = kW;
            cur_h_ = kH;
            cull2d_prepare(items, true, true);
            low2d_n_ = low2d_count();
            double moved = 0;
            for (std::size_t k = 0; k < low2d_n_ && k < o2d_cover_.size(); ++k) moved += o2d_cover_[k];
            const std::size_t nlow = low2d_n_;
            prep2d_ = true;
            scene_pass(low_.rt, &low_.surf, &low_.ds, low_.w, low_.h, fp, items, 1);
            scene_pass(o->rt, &o->out_surf, &o->ds, kW, kH, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
            prep2d_ = false;
            low2d_n_ = 0;
            sceGxmFinish(ctx_);
            cur_w_ = kW;
            cur_h_ = kH;
            read(g6);
            std::size_t d6 = 0, o8 = 0;
            int m6 = 0;
            double sum = 0;
            for (std::size_t i = 0; i < g6.size() && i < got.size(); ++i) {
                if ((i & 3) == 3) continue;   // RGB only (the display's alpha is 1 either way)
                const int d = std::abs(int(g6[i]) - int(got[i]));
                d6 += d != 0;
                o8 += d > 8;
                m6 = std::max(m6, d);
                sum += d;
            }
            ++gpu6_runs_;
            if (nlow == 0 && d6) ++gpu6_bad_;
            std::printf("[b3gfx] selftest frame %llu (2D layers at 720, gpu6): %zu draws moved (%.2f screens); %s (%zu RGB bytes differ, %zu by more than 8, "
                        "max %d, mean %.3f a byte; %u of %u checks with none moved differed)\n",
                        (unsigned long long)frames_, nlow, moved, nlow == 0 ? (d6 ? "DIFFER" : "identical") : "changed (expected)", d6, o8, m6,
                        sum / double(std::size_t(kW) * kH * 3), gpu6_bad_, gpu6_runs_);
        }
        ++merge_runs_;
        if (differ) ++merge_bad_;
        std::printf("[b3gfx] selftest frame %llu (merged present, gpu4): %s (%zu bytes differ, %zu by more than 2, max %d; %u of %u checks differed)\n",
                    (unsigned long long)frames_, differ ? "DIFFER" : "identical", differ, over2, maxd, merge_bad_, merge_runs_);
    }
    unsigned ub_runs_ = 0, ub_bad_ = 0, carub_runs_ = 0, carub_bad_ = 0;
    const int selftest_ = [] { const char* e = std::getenv("B3VITA_GXM_SELFTEST"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    unsigned selftest_runs_ = 0, selftest_bad_ = 0;
    unsigned csl_runs_ = 0, csl_bad_ = 0;
    unsigned b1_runs_ = 0, b1_bad_ = 0, vtrim_runs_ = 0, vtrim_bad_ = 0, carvv_runs_ = 0, carvv_bad_ = 0;

    // ---- B3VITA_DRAW_BENCH=<reps> (a measurement): per-draw CPU of this backend against a bare GXM loop ---------------
    // One live race frame's list replayed offscreen: ours cold / warm, by class, split, and a GXM floor (F0 draw alone,
    // F1 + uniforms, F2 + full state). Starts at B3VITA_DRAW_BENCH_FROM (600), every B3VITA_DRAW_BENCH_EVERY (1800), 6 times.
    const int dbench_reps_ = [] { const char* e = std::getenv("B3VITA_DRAW_BENCH"); return e && *e ? std::clamp(std::atoi(e), 0, 64) : 0; }();
    const std::uint64_t dbench_from_ = [] { const char* e = std::getenv("B3VITA_DRAW_BENCH_FROM"); return std::uint64_t(e && *e ? std::max(0, std::atoi(e)) : 600); }();
    const std::uint64_t dbench_every_ = [] { const char* e = std::getenv("B3VITA_DRAW_BENCH_EVERY"); return std::uint64_t(e && *e ? std::max(1, std::atoi(e)) : 1800); }();
    std::uint64_t dbench_next_ = 0;
    int dbench_runs_ = 0;
    bool dbench_on_ = false, dbench_split_ = false;   // PreScope / dsp_t time the bench's passes (b3gfx_gxm_pre.inc)
    std::uint64_t dbench_us_[9] = {}, dbench_n_[9] = {};
    bool dbench_due(const FrameParams& fp, const Items& items) {
        if (dbench_reps_ <= 0 || dbench_runs_ >= 6 || fp.reproj.kind == 2 || frames_ < dbench_from_ || frames_ < dbench_next_) return false;
        std::size_t n3 = 0;
        items.each([&](std::size_t, const DrawItem& it) { n3 += !it.overlay; });
        return n3 >= 300;
    }
    template <class C> static std::uint64_t b1_calls(const C& c) { return c.vres + c.fres + c.vprog + c.fprog + c.tex + c.stream + c.depth + c.cull; }
    void draw_bench(const FrameParams& fp, const Items& items) {
        ++dbench_runs_;
        dbench_next_ = frames_ + dbench_every_;
        upq_run();
        Off* o = offscreen_target(kW, kH);
        if (!o) return;
        sceGxmFinish(ctx_);
        auto clk = [] { return std::uint64_t(sceKernelGetProcessTimeWide()); };
        auto pass = [&](std::uint64_t* calls) {   // one scene pass of the list: CPU us (the GPU drained after), draws
            const std::uint64_t d0 = draws_, c0 = b1_calls(b1c_), t0 = clk();
            scene_pass(o->rt, &o->scene_surf, &o->ds, kW, kH, fp, items);
            const std::uint64_t us = clk() - t0;
            if (calls) *calls += b1_calls(b1c_) - c0;
            sceGxmFinish(ctx_);
            pre_offscreen_done();
            cur_w_ = kW;
            cur_h_ = kH;
            return std::pair<std::uint64_t, std::uint64_t>(us, draws_ - d0);
        };
        const auto keep_b1 = b1c_;
        const std::uint64_t keep_stats = stats_.draws, keep_draws = draws_, keep_tris = tris_;
        std::uint64_t calls = 0, warm_us = 0, warm_n = 0;
        const auto cold = pass(&calls);
        for (int r = 1; r < dbench_reps_; ++r) {
            const auto w = pass(&calls);
            warm_us += w.first;
            warm_n += w.second;
        }
        // by class (PreScope's clock) and split (dsp_t's clocks): the live accumulators kept aside
        std::memset(dbench_us_, 0, sizeof dbench_us_);
        std::memset(dbench_n_, 0, sizeof dbench_n_);
        dbench_on_ = true;
        const int keep_depth = prof_depth_;
        prof_depth_ = 0;
        const auto cls = pass(nullptr);
        std::uint64_t cus[9], cn[9];   // (the split pass below adds to the class sums too: kept apart here)
        std::memcpy(cus, dbench_us_, sizeof cus);
        std::memcpy(cn, dbench_n_, sizeof cn);
        std::uint64_t keep_dus[kDspN], keep_dn[kDspN];
        std::memcpy(keep_dus, dsp_us_, sizeof keep_dus);
        std::memcpy(keep_dn, dsp_n_, sizeof keep_dn);
        std::memset(dsp_us_, 0, sizeof dsp_us_);
        std::memset(dsp_n_, 0, sizeof dsp_n_);
        dbench_split_ = true;
        const auto spl = pass(nullptr);
        dbench_split_ = false;
        dbench_on_ = false;
        prof_depth_ = keep_depth;
        std::uint64_t sus[kDspN], sn[kDspN];
        std::memcpy(sus, dsp_us_, sizeof sus);
        std::memcpy(sn, dsp_n_, sizeof sn);
        std::memcpy(dsp_us_, keep_dus, sizeof keep_dus);
        std::memcpy(dsp_n_, keep_dn, sizeof keep_dn);
        // the GXM floor: n draws of one small triangle (fullscreen()'s programs and stream) into an 8x8 clip
        const std::uint64_t n = std::max<std::uint64_t>(1, cold.second);
        double floor_us[3] = {0, 0, 0};
        SceGxmFragmentProgram* ffp = fragment_program(copy_f_, fsq_v_, BlendKey{});
        if (ffp) {
            for (int v = 0; v < 3; ++v) {
                sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->scene_surf, &o->ds);
                state_forget();
                set_full_viewport();
                sceGxmSetRegionClip(ctx_, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, 7, 7);
                clip_ok_ = false;
                sceGxmSetVertexProgram(ctx_, fsq_vp_);
                sceGxmSetFragmentProgram(ctx_, ffp);
                sceGxmSetVertexStream(ctx_, 0, corners_);
                const Prog::Param* tq = copy_f_.slot("scene");
                const unsigned unit = tq->p ? unsigned(tq->res) : 0u;
                sceGxmSetFragmentTexture(ctx_, unit, &o->scene_tex);
                Prog::Param* sq = copy_f_.slot("scale");
                const int direct = sq->p ? direct_offset(sq->p, 4) : -1;
                void* fb = nullptr;
                sceGxmReserveFragmentDefaultUniformBuffer(ctx_, &fb);
                const float sc[4] = {1, 0, 0, 0};
                if (fb && direct >= 0) std::memcpy(static_cast<float*>(fb) + direct, sc, sizeof sc);
                const std::uint64_t t0 = clk();
                for (std::uint64_t k = 0; k < n; ++k) {
                    if (v == 2) {
                        sceGxmSetVertexProgram(ctx_, fsq_vp_);
                        sceGxmSetFragmentProgram(ctx_, ffp);
                        sceGxmSetFragmentTexture(ctx_, unit, &o->scene_tex);
                        sceGxmSetFrontDepthFunc(ctx_, SCE_GXM_DEPTH_FUNC_ALWAYS);
                        sceGxmSetCullMode(ctx_, SCE_GXM_CULL_NONE);
                    }
                    if (v >= 1) {
                        sceGxmReserveFragmentDefaultUniformBuffer(ctx_, &fb);
                        if (fb && direct >= 0) std::memcpy(static_cast<float*>(fb) + direct, sc, sizeof sc);
                    }
                    sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
                }
                floor_us[v] = double(clk() - t0) / double(n);
                sceGxmEndScene(ctx_, nullptr, nullptr);
                sceGxmFinish(ctx_);
            }
            state_forget();
        }
        b1c_ = keep_b1;   // (the live 300-frame counters as without the bench)
        stats_.draws = keep_stats;
        draws_ = keep_draws;
        tris_ = keep_tris;
        // the line
        static const char* const kCls[9] = {"track", "lines", "sky", "props / simple", "cars", "effects", "post-fog", "2D", "instanced runs"};
        static const char* const kSpl[kDspN] = {"state", "uniforms", "draw call", "car state", "car uniforms", "car draw call"};
        char buf[1400];
        int at = 0;
        std::uint64_t cls_us = 0;
        for (int i = 0; i < 9 && at < int(sizeof buf) - 80; ++i)
            if (cn[i]) {
                cls_us += cus[i];
                at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " %s %llu x %.2f us;", kCls[i], (unsigned long long)cn[i],
                                    double(cus[i]) / double(cn[i]));
            }
        at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " (pass %.2f ms, in draw_item %.2f ms); split:", double(cls.first) / 1000.0,
                            double(cls_us) / 1000.0);
        for (int k = 0; k < kDspN && at < int(sizeof buf) - 80; ++k)
            if (sn[k]) at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " %s %llu x %.2f us;", kSpl[k], (unsigned long long)sn[k],
                                           double(sus[k]) / double(sn[k]));
        if (prof_clock_us_ < 0) {
            const std::uint64_t a = clk();
            for (int k = 0; k < 255; ++k) (void)clk();
            prof_clock_us_ = double(clk() - a) / 256.0;
        }
        const double cold_d = double(cold.first) / double(n), warm_d = warm_n ? double(warm_us) / double(warm_n) : cold_d;
        std::printf("[b3gfx] PL-1 draw bench frame %llu (B3VITA_DRAW_BENCH %d, VBlank %llu; %zu items, %llu draws a pass): ours cold %.2f / warm "
                    "%.2f us a draw (%.1f GXM calls a draw); by class (the clock %.2f us a call in each):%s (split pass %.2f ms); GXM floor: F0 "
                    "draw %.2f / F1 + uniforms %.2f / F2 + state %.2f us a draw; ours warm above F2: %.2f us a draw = %.2f ms a pass\n",
                    (unsigned long long)frames_, dbench_reps_, (unsigned long long)b3vita_vblank(), items.size(), (unsigned long long)cold.second,
                    cold_d, warm_d, double(calls) / double(n * std::uint64_t(dbench_reps_)), prof_clock_us_, buf, double(spl.first) / 1000.0,
                    floor_us[0], floor_us[1], floor_us[2], warm_d - floor_us[2], (warm_d - floor_us[2]) * double(n) / 1000.0);
        std::fflush(stdout);
    }

    // An offscreen frame (the renderer's car environment maps, shots): the scene and the present pass into targets of
    // w x h (made on first use per size and kept), then read back as RGBA rows, top row first
    bool draw_offscreen(int w, int h, const FrameParams& fp, const std::vector<DrawItem>& items, std::vector<std::uint8_t>& rgba) override {
        return draw_offscreen(w, h, fp, Items(items), rgba);
    }
    // copy_out false: the picture stays in the offscreen target's out surface (read in place after sceGxmFinish);
    // rgba untouched. Not for reproj (kind 2).
    bool draw_offscreen(int w, int h, const FrameParams& fp, const Items& items, std::vector<std::uint8_t>& rgba, bool copy_out = true) {
        upq_run();
        if (fp.reproj.kind == 2) return reproj_offscreen(fp, items, rgba);   // the kept tick frame warped (its own size; reproj.inc)
        if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return false;
        Off* o = offscreen_target(w, h);
        if (!o) return false;
        scene_pass(o->rt, &o->scene_surf, &o->ds, w, h, fp, items);
        sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
        state_forget();
        set_full_viewport();
        const float sc[4] = {fp.present_scale, 0, 0, 0};
        fullscreen(present_f_, BlendKey{}, "scale", sc, &o->scene_tex, false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        sceGxmFinish(ctx_);
        pre_offscreen_done();
        cur_w_ = kW;
        cur_h_ = kH;
        if (!copy_out) return true;
        rgba.resize(std::size_t(w) * std::size_t(h) * 4);
        const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
        for (int y = 0; y < h; ++y) std::memcpy(rgba.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        return true;
    }
    bool draw_views(const std::vector<ViewPass>&, const FrameParams&, const std::vector<DrawItem>&, int* w, int* h) override {
        if (w) *w = kW;
        if (h) *h = kH;
        return false;
    }
    bool draw_views_offscreen(int, int, const std::vector<ViewPass>&, const FrameParams&, const std::vector<DrawItem>&,
                              std::vector<std::uint8_t>&) override { return false; }

private:
    struct Off {
        int w = 0, h = 0;
        unsigned stride = 0;   // pixels
        SceGxmRenderTarget* rt = nullptr;
        Block scene, out, depth;
        SceGxmColorSurface scene_surf{}, out_surf{};
        SceGxmDepthStencilSurface ds{};
        SceGxmTexture scene_tex{};
    };
    Off* offscreen_target(int w, int h) {
        for (auto& o : offs_)
            if (o->w == w && o->h == h) return o.get();
        auto o = std::make_unique<Off>();
        o->w = w;
        o->h = h;
        o->stride = align_up(unsigned(w), 8u);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(w);
        rp.height = std::uint16_t(h);
        rp.scenesPerFrame = 2;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        if (sceGxmCreateRenderTarget(&rp, &o->rt) < 0) return nullptr;
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, bytes = 4u * o->stride * unsigned(h);
        const unsigned dw = align_up(unsigned(w), SCE_GXM_TILE_SIZEX), dh = align_up(unsigned(h), SCE_GXM_TILE_SIZEY);
        GpuTag gt_mem1_offscreen(kGpuTagOffscreen);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, o->scene) ||
            !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, o->out) ||
            !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * dw * dh, RW, o->depth)) {
            std::printf("[b3gfx] offscreen %dx%d: no memory\n", w, h);
            return nullptr;
        }
        sceGxmColorSurfaceInit(&o->scene_surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), o->stride, o->scene.base);
        sceGxmColorSurfaceInit(&o->out_surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), o->stride, o->out.base);
        sceGxmTextureInitLinear(&o->scene_tex, o->scene.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 0);
        sceGxmTextureSetMinFilter(&o->scene_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&o->scene_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&o->scene_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&o->scene_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        ds_init(&o->ds, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, dh, o->depth.base, false, st_want_ ? &st_blk_off_.emplace_back() : nullptr);
        std::printf("[b3gfx] offscreen target %dx%d made\n", w, h);
        std::fflush(stdout);
        offs_.push_back(std::move(o));
        return offs_.back().get();
    }
    // A one-off check gives its offscreen target back (after its sceGxmFinish) so it does not hold memory through a race;
    // a later user makes it again. Not with the stencil (st_blk_off_ keeps a block per target).
    void release_offscreen(int w, int h) {
        if (st_want_) return;
        for (auto it = offs_.begin(); it != offs_.end(); ++it) {
            Off* o = it->get();
            if (o->w != w || o->h != h) continue;
            if (o->rt) sceGxmDestroyRenderTarget(o->rt);
            gpu_free(o->scene);
            gpu_free(o->out);
            gpu_free(o->depth);
            offs_.erase(it);
            std::printf("[b3gfx] offscreen target %dx%d given back (S196)\n", w, h);
            std::fflush(stdout);
            return;
        }
    }
    // The start's self-tests leave offscreen targets (~7 MB in the phycont arena); the race's first 720 frame gives them
    // all back once so the race's GPU blocks find room.
    void release_all_offscreen() {
        if (st_want_) return;
        std::size_t n = 0, kb = 0;
        for (auto& o : offs_) {
            kb += (o->scene.size + o->out.size + o->depth.size) >> 10;
            if (o->rt) sceGxmDestroyRenderTarget(o->rt);
            gpu_free(o->scene);
            gpu_free(o->out);
            gpu_free(o->depth);
            ++n;
        }
        offs_.clear();
        std::printf("[b3gfx] S198: %zu offscreen targets given back (%zu KB)\n", n, kb);
        std::fflush(stdout);
    }
    std::vector<std::unique_ptr<Off>> offs_;
    int cur_w_ = kW, cur_h_ = kH;   // the target the scene pass draws into

    // ---- resources ----
    void* pool_fixed(unsigned bytes) { return pool_.alloc(bytes, 16); }

    // B3VITA_GPU_2DSHADOW (default 1): the 2D classify reads indices and vertices from a CPU copy of each buffer instead of
    // uncached GPU memory. update_buf keeps the copy equal; a moved buffer drops it. Buffers over 1 MB or past 4 MB of copies
    // read GPU memory. B3VITA_GPU_2DSHADOW_CHECK=<n>: every n-th frame classifies both ways and compares.
    const bool shadow_on_ = [] { const char* e = std::getenv("B3VITA_GPU_2DSHADOW"); return !(e && *e == '0'); }();
    const int shadow_check_ = [] {
        const char* e = std::getenv("B3VITA_GPU_2DSHADOW_CHECK");
        if (e && *e) return std::max(0, std::atoi(e));
        const char* t = std::getenv("B3VITA_GXM_SELFTEST");
        return t && *t ? std::max(0, std::atoi(t)) : 0;
    }();
    static constexpr std::size_t kShadowMaxBuf = 1u << 20, kShadowMaxAll = 4u << 20;
    std::vector<std::vector<std::uint8_t>> shadow_;   // by BufferId; empty: no copy
    std::size_t shadow_total_ = 0;
    bool shadow_bypass_ = false;   // the check's other way: the GPU memory
    std::uint64_t shadow_fills_ = 0, shadow_fill_bytes_ = 0, shadow_mirror_bytes_ = 0, shadow_drops_ = 0, shadow_direct_ = 0;
    unsigned shadow_runs_ = 0, shadow_bad_ = 0;
    // buffer `id`'s bytes for a CPU read (cap bytes): its copy (taken now if none), or its GPU memory
    const std::uint8_t* shadow_bytes(BufferId id) {
        const Buf& b = buffers_[id];
        const std::uint8_t* gpu = static_cast<const std::uint8_t*>(b.mem);
        if (!shadow_on_ || shadow_bypass_) return gpu;
        if (id < shadow_.size() && shadow_[id].size() == b.cap) return shadow_[id].data();
        if (b.cap == 0 || b.cap > kShadowMaxBuf || shadow_total_ + b.cap > kShadowMaxAll) {
            ++shadow_direct_;
            return gpu;
        }
        if (id >= shadow_.size()) shadow_.resize(buffers_.size());
        std::vector<std::uint8_t>& c = shadow_[id];
        shadow_total_ -= c.size();
        c.assign(gpu, gpu + b.cap);
        shadow_total_ += b.cap;
        ++shadow_fills_;
        shadow_fill_bytes_ += b.cap;
        return c.data();
    }
    void shadow_drop(BufferId id) {
        if (id >= shadow_.size() || shadow_[id].empty()) return;
        shadow_total_ -= shadow_[id].size();
        std::vector<std::uint8_t>().swap(shadow_[id]);
        ++shadow_drops_;
    }
    // the check (see above): the 2D classify's outputs from the copies against those from the GPU memory, and every copy
    // against its buffer; o2d_* are made again by the frame's own classify after this
    void shadow_check(const Items& items) {
        if (!shadow_on_) return;
        struct Out {
            std::vector<std::uint8_t> o2d;
            std::vector<float> area, cover;
            std::vector<std::array<float, 4>> box;
            bool under = false;
            std::size_t low = 0;
        } r[2];
        const int w0 = cur_w_, h0 = cur_h_;
        cur_w_ = kW;
        cur_h_ = kH;
        for (int k = 0; k < 2; ++k) {
            shadow_bypass_ = k == 1;
            cull2d_prepare(items, true, true);
            r[k].o2d = o2d_;
            r[k].area = o2d_area_;
            r[k].cover = o2d_cover_;
            r[k].box = o2d_box_;
            r[k].under = under_hidden_;
            r[k].low = low2d_count();
        }
        shadow_bypass_ = false;
        cur_w_ = w0;
        cur_h_ = h0;
        auto bits = [](const auto& a, const auto& b) {
            return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof a[0]) == 0);
        };
        const bool same = r[0].o2d == r[1].o2d && bits(r[0].area, r[1].area) && bits(r[0].cover, r[1].cover) && bits(r[0].box, r[1].box) &&
                          r[0].under == r[1].under && r[0].low == r[1].low;
        std::size_t bufs = 0, bad = 0;
        for (std::size_t id = 0; id < shadow_.size() && id < buffers_.size(); ++id) {
            if (shadow_[id].empty()) continue;
            ++bufs;
            if (shadow_[id].size() != buffers_[id].cap || std::memcmp(shadow_[id].data(), buffers_[id].mem, shadow_[id].size()) != 0) ++bad;
        }
        ++shadow_runs_;
        if (!same || bad) ++shadow_bad_;
        std::printf("[b3gfx] 2D shadow check frame %llu (r9A): %s (%zu 2D draws, %zu at 720, under hidden %d; decisions %s; %zu copies, %zu differ; "
                    "%u of %u checks differed)\n",
                    (unsigned long long)frames_, same && !bad ? "identical" : "DIFFER", r[0].area.size(), r[0].low, int(r[0].under),
                    same ? "same" : "DIFFER", bufs, bad, shadow_bad_, shadow_runs_);
    }
    BufferId make_buf(const void* data, std::size_t bytes) {
        Buf b;
        b.mem = pool_.alloc(unsigned(bytes), 16);
        if (!b.mem) return kNone;
        b.own = b.mem;
        b.cap = bytes;
        if (data && bytes) std::memcpy(b.mem, data, bytes);
        b.ver = ++buf_serial_;
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += bytes;
        b3perf::count(b3perf::kUploadBytes, bytes);
        buffers_.push_back(b);
        db_made(BufferId(buffers_.size() - 1), b);   // its memory written for this frame
        return BufferId(buffers_.size() - 1);
    }
    // In place when it fits (the GPU may still read the previous contents for the frame in flight: a frame of tearing
    // in dynamic effect geometry at worst), else a new allocation in the same slot.
    void update_buf(BufferId& id, const void* data, std::size_t bytes) {
        if (id != kNone && id < buffers_.size() && buffers_[id].cap >= bytes) {
            const std::uint64_t su_t = su_mode_ ? now_ns() : 0;   // (b3gfx_gxm_rcpu.inc, B3VITA_GXM_SAMEUP)
            if (su_mode_ && su_same(false, id, data, bytes)) {
                su_[0].ns += now_ns() - su_t;
                return;   // (the same bytes: nothing written)
            }
            dr_write(id, buffers_[id], data, bytes);   // in place, or a copy after the frame fence (B3VITA_GXM_DYNBUF)
            buffers_[id].ver = ++buf_serial_;
            if (bytes && id < shadow_.size() && !shadow_[id].empty()) {   // its CPU copy written the same
                std::memcpy(shadow_[id].data(), data, bytes);
                shadow_mirror_bytes_ += bytes;
            }
            buffers_[id].dyn = true;
            ++stats_.uploads;
            b3perf::count(b3perf::kUploads);
            stats_.upload_bytes += bytes;
            b3perf::count(b3perf::kUploadBytes, bytes);
            if (su_t) su_[0].ns += now_ns() - su_t;
            return;
        }
        if (id != kNone) su_drop(false, id);   // a new allocation (its kept copy goes)
        const std::size_t cap = std::max<std::size_t>(bytes, 4096) * 3 / 2;
        Buf b;
        b.mem = pool_.alloc(unsigned(cap), 16);
        if (!b.mem) return;
        b.own = b.mem;
        b.cap = cap;
        if (bytes) std::memcpy(b.mem, data, bytes);
        b.dyn = true;
        b.ver = ++buf_serial_;
        ++stats_.buffer_grows;
        if (id != kNone) shadow_drop(id);   // a new allocation: its copy taken again when next read
        if (id != kNone && id < buffers_.size()) buffers_[id] = b;
        else {
            buffers_.push_back(b);
            id = BufferId(buffers_.size() - 1);
        }
        db_made(id, b);   // new memory, written for this frame
        if (db_copy_at_make_ && db_n_ > 0) db_copies(db_[id]);   // the copies now, not at its first in-place write
    }
    bool make_tex(Tex& t, int w, int h, const std::uint8_t* rgba) {
        t.var_made = 0;   // its sampler variants made again from the new descriptor
        t.car_made = false;
        t.w = w;
        t.h = h;
        t.stride = align_up(unsigned(w), 8u);
        t.mem = static_cast<std::uint8_t*>(pool_.alloc(4u * t.stride * unsigned(h), 128));
        if (!t.mem) return false;
        if (sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), 0) < 0) return false;
        sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        t.pal = t.swz = false;
        t.amin = 255;   // upload_tex takes the texels' minimum
        t.ag.reset();   // single-level textures keep the whole-texture bound
        upload_tex(t, rgba);
        return true;
    }
    // A mip-mapped texture (power-of-two sizes): the given levels when they form the whole chain, else 2 x 2 box averages.
    // GXM linear layout: levels one after the other, rows padded to 8 texels. B3VITA_GPU_MIPGIVEN: only the given levels,
    // as the PC makes it (sampling past the last clamps to it, as the PS2). False: make a single-level texture.
    bool make_tex_mips(Tex& t, const std::vector<TextureLevel>& levels) {
        t.var_made = 0;
        t.car_made = false;
        const int w = levels[0].w, h = levels[0].h;
        if (w < 2 || h < 2 || (w & (w - 1)) || (h & (h - 1)) || w > 4096 || h > 4096) return false;
        int n = 1;
        while ((w >> n) >= 1 && (h >> n) >= 1 && ((w >> n) > 1 || (h >> n) > 1)) ++n;
        n = std::min(n + 1, 13);   // down to 1 x 1 (GXM: at most 13 levels)
        // the given levels (the prefix of the chain in the right sizes)
        int ng = 1;
        while (ng < n && std::size_t(ng) < levels.size() && levels[std::size_t(ng)].w == std::max(1, w >> ng) &&
               levels[std::size_t(ng)].h == std::max(1, h >> ng) && levels[std::size_t(ng)].rgba)
            ++ng;
        const int nfull = n;
        if (mipgiven_ && levels.size() > 1 && std::size_t(ng) == levels.size()) n = ng;
        if (mip1_ && levels.size() == 1) {   // (B3VITA_GPU_MIP1): the one level given, as the PS2 sampled it (MXL 0)
            n = 1;
            ++mip1_n_;
        }
        const bool car1 = car_one(levels);   // (B3VITA_GPU_CARP8): a car atlas at its one level
        if (car1) n = 1;
        // the chain's RGBA levels: the given ones where they fit, generated below
        std::vector<std::vector<std::uint8_t>> made;
        std::vector<const std::uint8_t*> src(std::size_t(n), nullptr);
        src[0] = levels[0].rgba;
        for (int k = 1; k < n; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            if (std::size_t(k) < levels.size() && levels[k].w == lw && levels[k].h == lh && levels[k].rgba) { src[k] = levels[k].rgba; continue; }
            const int pw = std::max(1, w >> (k - 1)), ph = std::max(1, h >> (k - 1));
            made.emplace_back(std::size_t(lw) * lh * 4);
            std::uint8_t* d = made.back().data();
            const std::uint8_t* q = src[k - 1];
            for (int y = 0; y < lh; ++y)
                for (int x = 0; x < lw; ++x) {
                    const int x0 = std::min(2 * x, pw - 1), x1 = std::min(2 * x + 1, pw - 1), y0 = std::min(2 * y, ph - 1), y1 = std::min(2 * y + 1, ph - 1);
                    for (int c = 0; c < 4; ++c) {
                        const unsigned sum = q[(std::size_t(y0) * pw + x0) * 4 + c] + q[(std::size_t(y0) * pw + x1) * 4 + c] +
                                             q[(std::size_t(y1) * pw + x0) * 4 + c] + q[(std::size_t(y1) * pw + x1) * 4 + c];
                        d[(std::size_t(y) * lw + x) * 4 + c] = std::uint8_t((sum + 2) / 4);
                    }
                }
            src[k] = d;
        }
        palmip_snap(src, w, h, n, ng);   // (B3VITA_GPU_PALMIP): the generated levels in the given levels' palette
        std::uint8_t amin = 255;   // the chain's smallest alpha byte
        for (int k = 0; k < n; ++k) amin = std::min(amin, alpha_min(src[k], std::size_t(std::max(1, w >> k)) * std::max(1, h >> k)));
        // the per-block alpha bounds (only where the alpha is not all 255)
        std::shared_ptr<const Tex::AlphaGrid> ag = amin < 255 && aopq2_ ? alpha_grid(src, w, h, n) : nullptr;
        // the chain's counters (levels given / made, colours, the format and why)
        ++tc_.chains;
        tc_.given += unsigned(ng);
        tc_.levels += unsigned(n);
        tc_.partial += ng < nfull;
        pal_fail_lv_ = -1;
        if (make_pal(t, src, w, h, n, car1)) {   // the whole chain in <= 256 colours: P8
            t.amin = amin;
            t.ag = ag;
            ++mipmapped_;
            ++tc_.p8;
            tc_.col_given += unsigned(pal_cols_[std::min(ng, n) - 1]);
            tc_.col_chain += unsigned(pal_cols_[n - 1]);
            return true;
        }
        if (pal_fail_lv_ < 0) ++tc_.pal_other;
        else if (pal_fail_lv_ < ng) ++tc_.over_given;
        else ++tc_.over_gen;   // (only the generated levels made it RGBA: with B3VITA_GPU_MIPGIVEN it would be P8)
        if (swz_on_) {   // the chain swizzled (the same texels)
            std::size_t bytes = 0;
            for (int k = 0; k < n; ++k) bytes += std::size_t(swz_dim(w >> k)) * swz_dim(h >> k) * 4;
            std::uint8_t* mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(bytes), 128));
            if (!mem) return false;
            if (sceGxmTextureInitSwizzled(&t.t, mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), unsigned(n)) < 0) return false;
            std::uint8_t* at = mem;
            for (int k = 0; k < n; ++k) {
                const unsigned lw = unsigned(std::max(1, w >> k)), lh = unsigned(std::max(1, h >> k)), pw = swz_dim(w >> k), ph = swz_dim(h >> k);
                swz_level(at, src[k], lw, lh, lw, pw, ph, 4, swz_order_);
                at += std::size_t(pw) * ph * 4;
            }
            sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMipFilter(&t.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
            t.mem = mem;
            t.w = w;
            t.h = h;
            t.stride = unsigned(w);
            t.pal = false;
            t.swz = true;
            t.amin = amin;
            t.ag = ag;
            ++tc_.swz;
            ++swz_n_;
            ++stats_.uploads;
            b3perf::count(b3perf::kUploads);
            stats_.upload_bytes += bytes;
            b3perf::count(b3perf::kUploadBytes, bytes);
            ++mipmapped_;
            return true;
        }
        std::size_t bytes = 0;
        for (int k = 0; k < n; ++k) bytes += std::size_t(align_up(unsigned(std::max(1, w >> k)), 8u)) * std::max(1, h >> k) * 4;
        t.w = w;
        t.h = h;
        t.stride = align_up(unsigned(w), 8u);
        t.mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(bytes), 128));
        if (!t.mem) return false;
        if (sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), unsigned(n)) < 0) return false;
        std::uint8_t* at = t.mem;
        for (int k = 0; k < n; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            const unsigned ls = align_up(unsigned(lw), 8u);
            for (int y = 0; y < lh; ++y) std::memcpy(at + std::size_t(y) * ls * 4, src[k] + std::size_t(y) * lw * 4, std::size_t(lw) * 4);
            at += std::size_t(ls) * lh * 4;
        }
        sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMipFilter(&t.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
        t.pal = t.swz = false;
        t.amin = amin;
        t.ag = ag;
        ++tc_.lin;
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += bytes;
        b3perf::count(b3perf::kUploadBytes, bytes);
        ++mipmapped_;
        return true;
    }
    // ---- PAINT-TEX (B3VITA_GPU_CARP8=1, default 0): car atlases at their one level, as the PS2 samples them (MXL 0) --------
    // A one-level texture made under b3gfx::CarAtlasScope (the car atlas: 256 x 256 PSMT8, a palette a paint) gets no generated
    // chain: P8 (P4) + its palette. Textures whose index bytes are equal share them (a paint is a palette: 1 KB, not ~349 KB
    // of RGBA chain); the bytes are compared, not only hashed. Shared until clear_resources (the pool's release).
    const bool carp8_ = [] { const char* e = std::getenv("B3VITA_GPU_CARP8"); return e && *e == '1'; }();
    bool car_one(const std::vector<TextureLevel>& levels) const { return carp8_ && b3gfx::g_car_atlas > 0 && levels.size() == 1; }
    struct CarIdx { std::uint64_t h = 0; std::size_t bytes = 0; std::uint8_t* mem = nullptr; };
    std::vector<CarIdx> car_idx_;
    std::vector<std::uint8_t> car_scratch_;
    std::uint64_t car1_n_ = 0, car1_shared_ = 0, car1_bytes_ = 0;
    // `px` = the palette's 1024 bytes then `tbytes` of indices: the palette in its own 1 KB, the indices shared or copied
    bool car_commit(const std::uint8_t* px, std::size_t tbytes, std::uint8_t*& palm, std::uint8_t*& idxm) {
        const std::uint8_t* idx = px + 1024;
        const std::uint64_t h = digest_fold(0xCBF29CE484222325ull, idx, tbytes);
        idxm = nullptr;
        for (const CarIdx& c : car_idx_)
            if (c.h == h && c.bytes == tbytes && std::memcmp(c.mem, idx, tbytes) == 0) { idxm = c.mem; break; }
        std::uint8_t* p = static_cast<std::uint8_t*>(pool_.alloc(unsigned(idxm ? 1024 : 1024 + tbytes), 128));
        if (!p) return false;
        std::memcpy(p, px, idxm ? 1024 : 1024 + tbytes);
        palm = p;
        ++car1_n_;
        if (idxm) ++car1_shared_;
        else {
            idxm = p + 1024;
            car_idx_.push_back(CarIdx{h, tbytes, idxm});
            car1_bytes_ += tbytes;
        }
        car1_bytes_ += 1024;
        if (car1_n_ <= 2 || car1_n_ % 64 == 0)
            std::printf("[b3gfx] PAINT-TEX (B3VITA_GPU_CARP8 1): %llu car atlases at one level, %llu of them sharing another's indices; "
                        "%.1f MB in all (an RGBA chain each: %.1f MB)\n", (unsigned long long)car1_n_, (unsigned long long)car1_shared_,
                        double(car1_bytes_) / 1048576.0, double(car1_n_) * 349528.0 / 1048576.0);
        return true;
    }
    // ---- Paletted textures (B3VITA_GPU_PAL, default 1) ---------------------------------------------------------------
    // A texture (with its mip chain) of at most 256 distinct RGBA values is stored as P8 + a 256-entry palette: the same
    // texels, a quarter of the bytes read. Checked once at start (pal_selftest); a difference turns it off. 2: no check.
    int pal_ = [] { const char* e = std::getenv("B3VITA_GPU_PAL"); return e && *e ? std::atoi(e) : 1; }();
    std::uint64_t pal_n_ = 0;
    std::int64_t pal_saved_ = 0;   // (signed: a small texture's P8 + palette is more bytes than its RGBA)
    int pal_fail_lv_ = -1;          // the level at which the last make_pal passed 256 colours (-1: it did not)
    int pal_cols_[13] = {};         // the colours after each level of the last make_pal
    std::vector<std::uint8_t> pal_idx_;
    bool make_pal(Tex& t, const std::vector<const std::uint8_t*>& src, int w, int h, int n, bool car1 = false) {
        if (pal_ <= 0) return false;
        const int levels = std::max(1, n);
        // the distinct colours: an open-addressed table of 1024 (at most 256 used)
        std::uint32_t key[1024];
        std::int16_t slot[1024];
        for (std::int16_t& v : slot) v = -1;
        std::uint32_t pal[256];
        int npal = 0;
        std::size_t ibytes = 0;
        for (int k = 0; k < levels; ++k) ibytes += std::size_t(align_up(unsigned(std::max(1, w >> k)), 8u)) * std::max(1, h >> k);
        pal_idx_.resize(ibytes);
        std::uint8_t* out = pal_idx_.data();
        for (int k = 0; k < levels; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            const unsigned ls = align_up(unsigned(lw), 8u);
            for (int y = 0; y < lh; ++y) {
                const std::uint8_t* row = src[std::size_t(k)] + std::size_t(y) * lw * 4;
                std::uint8_t* orow = out + std::size_t(y) * ls;
                std::uint32_t last = 0;
                int last_i = -1;
                for (int x = 0; x < lw; ++x) {
                    std::uint32_t c;
                    std::memcpy(&c, row + std::size_t(x) * 4, 4);
                    if (last_i >= 0 && c == last) { orow[x] = std::uint8_t(last_i); continue; }
                    unsigned hsh = (c * 2654435761u) >> 22;
                    while (slot[hsh] >= 0 && key[hsh] != c) hsh = (hsh + 1) & 1023u;
                    if (slot[hsh] < 0) {
                        if (npal == 256) { pal_fail_lv_ = k; return false; }
                        key[hsh] = c;
                        slot[hsh] = std::int16_t(npal);
                        pal[npal++] = c;
                    }
                    last = c;
                    last_i = slot[hsh];
                    orow[x] = std::uint8_t(last_i);
                }
                for (unsigned x = unsigned(lw); x < ls; ++x) orow[x] = 0;
            }
            out += std::size_t(ls) * lh;
            if (k < 13) pal_cols_[k] = npal;
        }
        for (int i = npal; i < 256; ++i) pal[i] = 0;
        // A mip chain's indices swizzled (B3VITA_GPU_SWZ, when the start check's P8 case matched)
        const bool sw = swz_on_ && swz_pal_ok_ && (n > 1 || ((mip1_ || car1) && n == 1)) && !(w & (w - 1)) && !(h & (h - 1));   // (MIP1 / CARP8: one level too)
        std::size_t sbytes = 0;
        if (sw)
            for (int k = 0; k < levels; ++k) sbytes += std::size_t(swz_dim(w >> k)) * swz_dim(h >> k);
        const std::size_t tbytes = sw ? sbytes : ibytes;
        if (car1) car_scratch_.assign(1024 + tbytes, 0);   // (CARP8: built here first, then shared or copied: car_commit)
        std::uint8_t* mem = car1 ? car_scratch_.data() : static_cast<std::uint8_t*>(pool_.alloc(unsigned(1024 + tbytes), 128));
        if (!mem) return false;
        std::memcpy(mem, pal, 1024);   // the palette first (SCE_GXM_PALETTE_ALIGNMENT 64), the indices after it (128-aligned)
        if (sw) {
            std::uint8_t* at = mem + 1024;
            const std::uint8_t* from = pal_idx_.data();
            for (int k = 0; k < levels; ++k) {
                const unsigned lw = unsigned(std::max(1, w >> k)), lh = unsigned(std::max(1, h >> k)), pw = swz_dim(w >> k), ph = swz_dim(h >> k);
                const unsigned ls = align_up(lw, 8u);
                swz_level(at, from, lw, lh, ls, pw, ph, 1, swz_order_);
                at += std::size_t(pw) * ph;
                from += std::size_t(ls) * lh;
            }
        } else std::memcpy(mem + 1024, pal_idx_.data(), ibytes);
        const bool p4 = sw && pf4_pack(pal_idx_.data(), w, h, levels, npal, mem + 1024, tbytes);
        pf4_note(npal, sw, p4, tbytes, w, h, levels);
        Tex nt;
        std::uint8_t* idxm = mem + 1024;
        if (car1 && !car_commit(mem, tbytes, mem, idxm)) return false;
        const int ir = sw ? sceGxmTextureInitSwizzled(&nt.t, idxm, p4 ? SCE_GXM_TEXTURE_FORMAT_P4_ABGR : SCE_GXM_TEXTURE_FORMAT_P8_ABGR, unsigned(w), unsigned(h), unsigned(n))
                          : sceGxmTextureInitLinear(&nt.t, idxm, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, unsigned(w), unsigned(h), unsigned(n));
        if (ir < 0 || sceGxmTextureSetPalette(&nt.t, mem) < 0)
            return false;   // (the pool's bytes stay allocated until the next release)
        nt.swz = sw;
        if (sw) ++swz_n_;
        nt.amin = 255;
        for (int i = 0; i < npal; ++i) nt.amin = std::min(nt.amin, std::uint8_t(pal[i] >> 24));
        sceGxmTextureSetMinFilter(&nt.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&nt.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        if (n > 1) sceGxmTextureSetMipFilter(&nt.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
        nt.mem = idxm;
        nt.palm = idxm == mem + 1024 ? nullptr : mem;
        nt.w = w;
        nt.h = h;
        nt.stride = align_up(unsigned(w), 8u);
        nt.pal = true;
        t = nt;
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += 1024 + tbytes;
        b3perf::count(b3perf::kUploadBytes, 1024 + tbytes);
        ++pal_n_;
        pal_saved_ += std::int64_t(ibytes) * 3 - 1024;   // was size_t (32 bits here): wrapped below 342 index bytes
        return true;
    }

    // ==== create_texture in two halves (b3gfx.h prepare_texture / create_prepared) ====
    // prep_* make create_texture's decisions and bytes into a TexPrep without device state (any thread); put_prepared, on
    // the device's thread, allocates, copies and makes the descriptor. B3NATIVE_ROUTE_HASH compares both ways on the device.
    struct TexPrep : PreparedTexture {
        // 1 P8 chain (make_tex_mips through make_pal), 2 RGBA swizzled chain, 3 RGBA linear chain, 4 P8 one level (make_pal
        // with n 0), 5 RGBA one level (make_tex)
        int how = 0;
        int w = 0, h = 0, n = 0;
        bool sw = false;
        // 1 / 4: the pool's bytes (the palette's 1024, then the indices as laid out); 2: the swizzled levels as laid out;
        // 3 / 5: the levels' texels, packed (rows copied to the padded stride at put_prepared, as before)
        std::vector<std::uint8_t> px;
        std::uint8_t amin = 255, pal_amin = 255;
        std::shared_ptr<const Tex::AlphaGrid> ag;
        bool chain = false;   // make_tex_mips got past its size test (its chain counters)
        int ng = 0, nfull = 0;
        bool pal_tried = false;   // make_pal ran its colour count (pal_ on)
        int pal_fail_lv = -1, pal_done = 0;   // the level it passed 256 colours at; levels counted
        int pal_cols[13] = {};
        std::size_t ibytes = 0;   // P8: the linear index bytes (pal_saved_)
        bool p4 = false;   // the swizzled indices as P4 (b3gfx_gxm_full.inc), npal its colours
        int npal = 257;
        std::int16_t hb[4] = {0, 0, -1, -1};   // level 0's alpha box (B3VITA_GPU_HUDTRIM only)
        bool hb_ok = false;
        bool car1 = false;   // B3VITA_GPU_CARP8: a car atlas at its one level (its indices shared at put_pal)
    };
    static constexpr int kGxmPrep = 7;   // PreparedTexture::kind
    bool prep_pal(TexPrep& o, const std::vector<const std::uint8_t*>& src, int w, int h, int n, bool car1 = false) const {
        if (pal_ <= 0) return false;
        o.pal_tried = true;
        o.pal_fail_lv = -1;
        o.pal_done = 0;
        const int levels = std::max(1, n);
        std::uint32_t key[1024];
        std::int16_t slot[1024];
        for (std::int16_t& v : slot) v = -1;
        std::uint32_t pal[256];
        int npal = 0;
        std::size_t ibytes = 0;
        for (int k = 0; k < levels; ++k) ibytes += std::size_t(align_up(unsigned(std::max(1, w >> k)), 8u)) * std::max(1, h >> k);
        std::vector<std::uint8_t> idx(ibytes);
        std::uint8_t* out = idx.data();
        for (int k = 0; k < levels; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            const unsigned ls = align_up(unsigned(lw), 8u);
            for (int y = 0; y < lh; ++y) {
                const std::uint8_t* row = src[std::size_t(k)] + std::size_t(y) * lw * 4;
                std::uint8_t* orow = out + std::size_t(y) * ls;
                std::uint32_t last = 0;
                int last_i = -1;
                for (int x = 0; x < lw; ++x) {
                    std::uint32_t c;
                    std::memcpy(&c, row + std::size_t(x) * 4, 4);
                    if (last_i >= 0 && c == last) { orow[x] = std::uint8_t(last_i); continue; }
                    unsigned hsh = (c * 2654435761u) >> 22;
                    while (slot[hsh] >= 0 && key[hsh] != c) hsh = (hsh + 1) & 1023u;
                    if (slot[hsh] < 0) {
                        if (npal == 256) { o.pal_fail_lv = k; return false; }
                        key[hsh] = c;
                        slot[hsh] = std::int16_t(npal);
                        pal[npal++] = c;
                    }
                    last = c;
                    last_i = slot[hsh];
                    orow[x] = std::uint8_t(last_i);
                }
                for (unsigned x = unsigned(lw); x < ls; ++x) orow[x] = 0;
            }
            out += std::size_t(ls) * lh;
            if (k < 13) o.pal_cols[k] = npal;
            o.pal_done = k + 1;
        }
        for (int i = npal; i < 256; ++i) pal[i] = 0;
        const bool sw = swz_on_ && swz_pal_ok_ && (n > 1 || ((mip1_ || car1) && n == 1)) && !(w & (w - 1)) && !(h & (h - 1));   // (MIP1 / CARP8: one level too)
        std::size_t sbytes = 0;
        if (sw)
            for (int k = 0; k < levels; ++k) sbytes += std::size_t(swz_dim(w >> k)) * swz_dim(h >> k);
        const std::size_t tbytes = sw ? sbytes : ibytes;
        o.car1 = car1;
        o.px.resize(1024 + tbytes);
        std::memcpy(o.px.data(), pal, 1024);
        if (sw) {
            std::uint8_t* at = o.px.data() + 1024;
            std::vector<std::uint32_t> zx, zy;
            const std::uint8_t* from = idx.data();
            for (int k = 0; k < levels; ++k) {
                const unsigned lw = unsigned(std::max(1, w >> k)), lh = unsigned(std::max(1, h >> k)), pw = swz_dim(w >> k), ph = swz_dim(h >> k);
                const unsigned ls = align_up(lw, 8u);
                swz_level_with(zx, zy, at, from, lw, lh, ls, pw, ph, 1, swz_order_);
                at += std::size_t(pw) * ph;
                from += std::size_t(ls) * lh;
            }
        } else std::memcpy(o.px.data() + 1024, idx.data(), ibytes);
        o.p4 = sw && pf4_pack(idx.data(), w, h, levels, npal, o.px.data() + 1024, tbytes);
        o.npal = npal;
        o.sw = sw;
        o.w = w;
        o.h = h;
        o.n = n;
        o.ibytes = ibytes;
        o.pal_amin = 255;
        for (int i = 0; i < npal; ++i) o.pal_amin = std::min(o.pal_amin, std::uint8_t(pal[i] >> 24));
        return true;
    }
    bool prep_mips(TexPrep& o, const std::vector<TextureLevel>& levels) const {
        const int w = levels[0].w, h = levels[0].h;
        if (w < 2 || h < 2 || (w & (w - 1)) || (h & (h - 1)) || w > 4096 || h > 4096) return false;
        int n = 1;
        while ((w >> n) >= 1 && (h >> n) >= 1 && ((w >> n) > 1 || (h >> n) > 1)) ++n;
        n = std::min(n + 1, 13);
        int ng = 1;
        while (ng < n && std::size_t(ng) < levels.size() && levels[std::size_t(ng)].w == std::max(1, w >> ng) &&
               levels[std::size_t(ng)].h == std::max(1, h >> ng) && levels[std::size_t(ng)].rgba)
            ++ng;
        const int nfull = n;
        if (mipgiven_ && levels.size() > 1 && std::size_t(ng) == levels.size()) n = ng;
        if (mip1_ && levels.size() == 1) n = 1;   // (B3VITA_GPU_MIP1; counted at put_prepared)
        const bool car1 = car_one(levels);   // (B3VITA_GPU_CARP8)
        if (car1) n = 1;
        std::vector<std::vector<std::uint8_t>> made;
        made.reserve(std::size_t(n));   // (pointers into it are kept below)
        std::vector<const std::uint8_t*> src(std::size_t(n), nullptr);
        src[0] = levels[0].rgba;
        for (int k = 1; k < n; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            if (std::size_t(k) < levels.size() && levels[k].w == lw && levels[k].h == lh && levels[k].rgba) { src[k] = levels[k].rgba; continue; }
            const int pw = std::max(1, w >> (k - 1)), ph = std::max(1, h >> (k - 1));
            made.emplace_back(std::size_t(lw) * lh * 4);
            std::uint8_t* d = made.back().data();
            const std::uint8_t* q = src[k - 1];
            for (int y = 0; y < lh; ++y)
                for (int x = 0; x < lw; ++x) {
                    const int x0 = std::min(2 * x, pw - 1), x1 = std::min(2 * x + 1, pw - 1), y0 = std::min(2 * y, ph - 1), y1 = std::min(2 * y + 1, ph - 1);
                    for (int c = 0; c < 4; ++c) {
                        const unsigned sum = q[(std::size_t(y0) * pw + x0) * 4 + c] + q[(std::size_t(y0) * pw + x1) * 4 + c] +
                                             q[(std::size_t(y1) * pw + x0) * 4 + c] + q[(std::size_t(y1) * pw + x1) * 4 + c];
                        d[(std::size_t(y) * lw + x) * 4 + c] = std::uint8_t((sum + 2) / 4);
                    }
                }
            src[k] = d;
        }
        palmip_snap(src, w, h, n, ng);   // (B3VITA_GPU_PALMIP)
        std::uint8_t amin = 255;
        for (int k = 0; k < n; ++k) amin = std::min(amin, alpha_min(src[k], std::size_t(std::max(1, w >> k)) * std::max(1, h >> k)));
        o.ag = amin < 255 && aopq2_ ? alpha_grid(src, w, h, n) : nullptr;
        o.amin = amin;
        o.chain = true;
        o.ng = ng;
        o.nfull = nfull;
        o.pal_fail_lv = -1;
        if (prep_pal(o, src, w, h, n, car1)) {
            o.how = 1;
            return true;
        }
        o.w = w;
        o.h = h;
        o.n = n;
        if (swz_on_) {
            std::size_t bytes = 0;
            for (int k = 0; k < n; ++k) bytes += std::size_t(swz_dim(w >> k)) * swz_dim(h >> k) * 4;
            o.px.assign(bytes, 0);
            std::vector<std::uint32_t> zx, zy;
            std::uint8_t* at = o.px.data();
            for (int k = 0; k < n; ++k) {
                const unsigned lw = unsigned(std::max(1, w >> k)), lh = unsigned(std::max(1, h >> k)), pw = swz_dim(w >> k), ph = swz_dim(h >> k);
                swz_level_with(zx, zy, at, src[k], lw, lh, lw, pw, ph, 4, swz_order_);
                at += std::size_t(pw) * ph * 4;
            }
            o.how = 2;
            return true;
        }
        std::size_t bytes = 0;
        for (int k = 0; k < n; ++k) bytes += std::size_t(std::max(1, w >> k)) * std::max(1, h >> k) * 4;
        o.px.resize(bytes);
        std::uint8_t* at = o.px.data();
        for (int k = 0; k < n; ++k) {
            const std::size_t lb = std::size_t(std::max(1, w >> k)) * std::max(1, h >> k) * 4;
            std::memcpy(at, src[k], lb);
            at += lb;
        }
        o.how = 3;
        return true;
    }
    PreparedTex prepare_texture(const std::vector<TextureLevel>& levels) const override {
        if (levels.empty() || levels[0].w <= 0 || levels[0].h <= 0 || !levels[0].rgba) return nullptr;
        auto o = std::make_shared<TexPrep>();
        o->kind = kGxmPrep;
        const int w = levels[0].w, h = levels[0].h;
        if (!prep_mips(*o, levels)) {
            if (prep_pal(*o, {levels[0].rgba}, w, h, 0)) o->how = 4;
            else {
                o->how = 5;
                o->w = w;
                o->h = h;
                o->px.assign(levels[0].rgba, levels[0].rgba + std::size_t(w) * std::size_t(h) * 4);
            }
        }
        if (hudtrim_ > 0 && w <= 4096 && h <= 4096) {   // level 0's alpha box (off the render thread, as the rest)
            hud_alpha_box(levels[0].rgba, w, h, o->hb);
            o->hb_ok = true;
        }
        o->bytes = o->px.capacity();
        return o;
    }
    // make_pal's own counters and its texture (`o` how 1 or 4)
    bool put_pal(Tex& t, const TexPrep& o) {
        const std::size_t tbytes = o.px.size() - 1024;
        std::uint8_t* mem = nullptr;
        std::uint8_t* idxm = nullptr;
        if (o.car1) {
            if (!car_commit(o.px.data(), tbytes, mem, idxm)) return false;
        } else {
            mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(o.px.size()), 128));
            if (!mem) return false;
            std::memcpy(mem, o.px.data(), o.px.size());
            idxm = mem + 1024;
        }
        Tex nt;
        pf4_note(o.npal, o.sw, o.p4, tbytes, o.w, o.h, std::max(1, o.n));
        const int ir = o.sw ? sceGxmTextureInitSwizzled(&nt.t, idxm, o.p4 ? SCE_GXM_TEXTURE_FORMAT_P4_ABGR : SCE_GXM_TEXTURE_FORMAT_P8_ABGR, unsigned(o.w), unsigned(o.h), unsigned(o.n))
                            : sceGxmTextureInitLinear(&nt.t, idxm, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, unsigned(o.w), unsigned(o.h), unsigned(o.n));
        if (ir < 0 || sceGxmTextureSetPalette(&nt.t, mem) < 0) return false;
        nt.swz = o.sw;
        if (o.sw) ++swz_n_;
        nt.amin = o.pal_amin;
        sceGxmTextureSetMinFilter(&nt.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&nt.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        if (o.n > 1) sceGxmTextureSetMipFilter(&nt.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
        nt.mem = idxm;
        nt.palm = idxm == mem + 1024 ? nullptr : mem;
        nt.w = o.w;
        nt.h = o.h;
        nt.stride = align_up(unsigned(o.w), 8u);
        nt.pal = true;
        t = nt;
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += 1024 + tbytes;
        b3perf::count(b3perf::kUploadBytes, 1024 + tbytes);
        ++pal_n_;
        pal_saved_ += std::int64_t(o.ibytes) * 3 - 1024;
        return true;
    }
    // make_pal's colour count's traces (pal_fail_lv_, pal_cols_), as its run left them
    void pal_traces(const TexPrep& o) {
        if (!o.pal_tried) return;
        for (int k = 0; k < o.pal_done && k < 13; ++k) pal_cols_[k] = o.pal_cols[k];
        if (o.pal_fail_lv >= 0) pal_fail_lv_ = o.pal_fail_lv;
    }
    bool put_prepared(Tex& t, const TexPrep& o) {
        if (o.chain && o.n == 1) ++mip1_n_;   // (B3VITA_GPU_MIP1: the only one-level chain)
        if (o.chain) {   // make_tex_mips' counters before its make_pal
            ++tc_.chains;
            tc_.given += unsigned(o.ng);
            tc_.levels += unsigned(o.n);
            tc_.partial += o.ng < o.nfull;
            pal_fail_lv_ = -1;
        }
        pal_traces(o);
        const int w = o.w, h = o.h, n = o.n;
        switch (o.how) {
        case 1:
            if (!put_pal(t, o)) return false;
            t.amin = o.amin;
            t.ag = o.ag;
            ++mipmapped_;
            ++tc_.p8;
            tc_.col_given += unsigned(pal_cols_[std::min(o.ng, n) - 1]);
            tc_.col_chain += unsigned(pal_cols_[n - 1]);
            return true;
        case 4:
            return put_pal(t, o);
        case 5:
            return make_tex(t, w, h, o.px.data());
        case 2:
        case 3:
            break;
        default:
            return false;
        }
        if (pal_fail_lv_ < 0) ++tc_.pal_other;
        else if (pal_fail_lv_ < o.ng) ++tc_.over_given;
        else ++tc_.over_gen;
        t.var_made = 0;
        t.car_made = false;
        if (o.how == 2) {
            std::uint8_t* mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(o.px.size()), 128));
            if (!mem) return false;
            if (sceGxmTextureInitSwizzled(&t.t, mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), unsigned(n)) < 0) return false;
            std::memcpy(mem, o.px.data(), o.px.size());
            sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMipFilter(&t.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
            t.mem = mem;
            t.w = w;
            t.h = h;
            t.stride = unsigned(w);
            t.pal = false;
            t.swz = true;
            t.amin = o.amin;
            t.ag = o.ag;
            ++tc_.swz;
            ++swz_n_;
            ++stats_.uploads;
            b3perf::count(b3perf::kUploads);
            stats_.upload_bytes += o.px.size();
            b3perf::count(b3perf::kUploadBytes, o.px.size());
            ++mipmapped_;
            return true;
        }
        std::size_t bytes = 0;
        for (int k = 0; k < n; ++k) bytes += std::size_t(align_up(unsigned(std::max(1, w >> k)), 8u)) * std::max(1, h >> k) * 4;
        t.w = w;
        t.h = h;
        t.stride = align_up(unsigned(w), 8u);
        t.mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(bytes), 128));
        if (!t.mem) return false;
        if (sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), unsigned(n)) < 0) return false;
        std::uint8_t* at = t.mem;
        const std::uint8_t* from = o.px.data();
        for (int k = 0; k < n; ++k) {
            const int lw = std::max(1, w >> k), lh = std::max(1, h >> k);
            const unsigned ls = align_up(unsigned(lw), 8u);
            for (int y = 0; y < lh; ++y) std::memcpy(at + std::size_t(y) * ls * 4, from + std::size_t(y) * lw * 4, std::size_t(lw) * 4);
            at += std::size_t(ls) * lh * 4;
            from += std::size_t(lw) * lh * 4;
        }
        sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMipFilter(&t.t, SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
        t.pal = t.swz = false;
        t.amin = o.amin;
        t.ag = o.ag;
        ++tc_.lin;
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += bytes;
        b3perf::count(b3perf::kUploadBytes, bytes);
        ++mipmapped_;
        return true;
    }
    TextureId create_prepared(const PreparedTex& p) override {
        if (!p) return kNone;
        if (p->kind != kGxmPrep) return Device::create_prepared(p);
        LfRes lf_r(this);
        upq_run();   // (as create_texture)
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        Tex t;
        if (!put_prepared(t, static_cast<const TexPrep&>(*p))) return kNone;
        if (static_cast<const TexPrep&>(*p).hb_ok && hudtrim_ > 0) {
            std::memcpy(t.hb, static_cast<const TexPrep&>(*p).hb, sizeof t.hb);
            t.hb_ok = true;
            t.hb_ver = t.pre_ver;
        }
        t.given = std::uint8_t(static_cast<const TexPrep&>(*p).chain ? std::min(static_cast<const TexPrep&>(*p).ng, 255) : 1);
        textures_.push_back(t);
        return TextureId(textures_.size() - 1);
    }
    // Every texture made is pushed at the end, none removed before clear_resources (b3gfx.h texture_count)
    std::uint32_t texture_count() const override { return std::uint32_t(textures_.size()); }
    // reserve_texture (only the render pipe's queued creates, B3NATIVE_HUD_TEX_RACE 1): the slot of a failed create_prepared,
    // so later ids stay right: a 1 x 1 white texture, or white_'s descriptor with w = h = 0 when there is no memory.
    TextureId reserve_texture() override {
        LfRes lf_r(this);
        upq_run();   // (as create_prepared)
        static const std::uint8_t white[4] = {255, 255, 255, 255};
        Tex t;
        if (!make_tex(t, 1, 1, white)) {
            t = Tex{};
            t.t = white_.t;
            t.amin = white_.amin;
        }
        textures_.push_back(t);
        return TextureId(textures_.size() - 1);
    }
    // B3NATIVE_ROUTE_HASH=1: every texture's descriptor fields and texels and every buffer's bytes since clear_resources
    bool resource_digest(std::uint64_t& digest, std::size_t& textures, std::size_t& buffers) override {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_HASH"); return e && *e && *e != '0'; }();
        if (!on) return false;
        // Also an order-free digest (per-resource hashes summed): the same set made in another order gives the same sums
        std::uint64_t d = 0xCBF29CE484222325ull, tsum = 0, bsum = 0, ssum = 0;
        std::size_t ndyn = 0;
        for (const Tex& t : textures_) {
            const std::uint64_t d_before = d;
            d = 0xCBF29CE484222325ull;
            const unsigned n = std::max(1u, unsigned(sceGxmTextureGetMipmapCount(&t.t)));
            d = digest_fold_u64(d, std::uint64_t(unsigned(t.w)) << 32 | unsigned(t.h));
            d = digest_fold_u64(d, std::uint64_t(n) << 32 | std::uint64_t(sceGxmTextureGetFormat(&t.t)));
            d = digest_fold_u64(d, std::uint64_t(t.pal) | std::uint64_t(t.swz) << 1 | std::uint64_t(t.amin) << 8 | std::uint64_t(t.stride) << 16);
            if (t.ag)
                for (const auto& L : t.ag->lv) {
                    d = digest_fold(d, L.mn.data(), L.mn.size());
                    d = digest_fold(d, L.mx.data(), L.mx.size());
                }
            if (!t.mem) {   // (no memory: its description only)
            } else if (t.pal) {
                d = digest_fold(d, t.palm ? t.palm : t.mem - 1024, 1024);
                std::size_t ib = 0;
                for (unsigned k = 0; k < n; ++k)
                    ib += t.swz ? std::size_t(swz_dim(t.w >> k)) * swz_dim(t.h >> k)
                                : std::size_t(align_up(unsigned(std::max(1, t.w >> k)), 8u)) * std::max(1, t.h >> k);
                d = digest_fold(d, t.mem, ib);
            } else if (t.swz) {
                std::size_t b = 0;
                for (unsigned k = 0; k < n; ++k) b += std::size_t(swz_dim(t.w >> k)) * swz_dim(t.h >> k) * 4;
                d = digest_fold(d, t.mem, b);
            } else {
                const std::uint8_t* at = t.mem;
                for (unsigned k = 0; k < n; ++k) {
                    const int lw = std::max(1, t.w >> k), lh = std::max(1, t.h >> k);
                    const unsigned ls = k == 0 ? t.stride : align_up(unsigned(lw), 8u);
                    for (int y = 0; y < lh; ++y) d = digest_fold(d, at + std::size_t(y) * ls * 4, std::size_t(lw) * 4);
                    at += std::size_t(ls) * lh * 4;
                }
            }
            tsum += d * 0x9E3779B97F4A7C15ull + (d >> 29);
            d = digest_fold_u64(d_before, d);
        }
        for (const Buf& b : buffers_) {
            std::uint64_t e = digest_fold_u64(0xCBF29CE484222325ull, b.cap);
            if (b.mem && b.cap) e = digest_fold(e, b.mem, b.cap);
            bsum += e * 0x9E3779B97F4A7C15ull + (e >> 29);
            if (b.dyn) ++ndyn;
            else ssum += e * 0x9E3779B97F4A7C15ull + (e >> 29);
            d = digest_fold_u64(d, e);
        }
        // (dyn: buffers written again after their creation, e.g. the 2D / particle rings: their bytes are the last frame's)
        std::printf("[b3gfx] RACE-START resource digest, order-free: textures %016llx, buffers %016llx (%zu / %zu); static buffers %016llx "
                    "(%zu dyn left out)\n", (unsigned long long)tsum, (unsigned long long)bsum, textures_.size(), buffers_.size(),
                    (unsigned long long)ssum, ndyn);
        digest = d;
        textures = textures_.size();
        buffers = buffers_.size();
        return true;
    }
    // The start check: random indices into a 200-colour palette (alpha varied), RGBA vs P8 through the upscale shader
    // (copy_f: tex2D x 1) into offscreen targets: a 44 x 20 texture (row padding) magnified to 100 x 60, and a 128 x 128
    // chain (its 8 levels given) drawn at 200, 64, 16 and 5 pixels square, a 128 x 32 chain at 48 (bilinear, mip-mapped)
    void pal_selftest() {
        if (pal_ != 1) { mipgiven_selftest(); return; }
        std::uint32_t seed = 12345u;
        auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        std::uint32_t pal[200];
        for (std::uint32_t& c : pal) c = rnd() | (std::uint32_t(rnd() & 0xFF) << 24);
        auto level = [&](int lw, int lh) {
            std::vector<std::uint8_t> v(std::size_t(lw) * lh * 4);
            for (std::size_t i = 0; i < v.size(); i += 4) std::memcpy(&v[i], &pal[rnd() % 200], 4);
            return v;
        };
        struct Case { int tw, th, levels; std::vector<int> sizes; };
        const Case cases[] = {{44, 20, 1, {100}}, {128, 128, 8, {200, 64, 16, 5}}, {128, 32, 8, {48}}};
        int bad = 0, runs = 0;
        bool ok = true;
        for (const Case& c : cases) {
            std::vector<std::vector<std::uint8_t>> lv;
            std::vector<TextureLevel> tl;
            for (int k = 0; k < c.levels; ++k) lv.push_back(level(std::max(1, c.tw >> k), std::max(1, c.th >> k)));
            for (int k = 0; k < c.levels; ++k) tl.push_back({std::max(1, c.tw >> k), std::max(1, c.th >> k), lv[std::size_t(k)].data()});
            Tex a, b;
            const int keep = pal_;
            pal_ = 0;
            const bool made_a = c.levels > 1 ? make_tex_mips(a, tl) : make_tex(a, c.tw, c.th, lv[0].data());
            pal_ = keep;
            const bool made_b = (c.levels > 1 ? make_tex_mips(b, tl) : make_pal(b, {lv[0].data()}, c.tw, c.th, 0)) && b.pal;
            if (!made_a || !made_b) { ok = false; break; }
            for (const int sz : c.sizes) {
                const int tw = sz, th = c.levels > 1 ? sz : 60;
                Off* o = offscreen_target(tw, th);
                if (!o) { ok = false; break; }
                std::vector<std::uint8_t> out[2];
                for (int i = 0; i < 2; ++i) {
                    cur_w_ = tw;
                    cur_h_ = th;
                    sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
                    state_forget();
                    set_full_viewport();
                    const float one[4] = {1, 0, 0, 0};
                    fullscreen(copy_f_, BlendKey{}, "scale", one, i ? &b.t : &a.t, false);
                    sceGxmEndScene(ctx_, nullptr, nullptr);
                    sceGxmFinish(ctx_);
                    out[i].resize(std::size_t(tw) * th * 4);
                    const std::uint8_t* q = static_cast<const std::uint8_t*>(o->out.base);
                    for (int y = 0; y < th; ++y) std::memcpy(out[i].data() + std::size_t(y) * tw * 4, q + std::size_t(y) * o->stride * 4, std::size_t(tw) * 4);
                }
                cur_w_ = kW;
                cur_h_ = kH;
                ++runs;
                std::size_t diff = 0;
                for (std::size_t j = 0; j < out[0].size(); ++j) diff += out[0][j] != out[1][j];
                if (diff) {
                    ++bad;
                    std::printf("[b3gfx] palette check %dx%d (%d levels) at %dx%d: %u of %u bytes differ\n", c.tw, c.th, c.levels, tw, th,
                                unsigned(diff), unsigned(out[0].size()));
                }
            }
            if (!ok) break;
        }
        if (!ok || bad) pal_ = 0;
        std::printf("[b3gfx] paletted textures (gpu1, B3VITA_GPU_PAL): start check %s (%d of %d targets identical): %s\n",
                    !ok ? "NOT RUN" : bad ? "DIFFER" : "identical", runs - bad, runs, pal_ ? "on" : "off (RGBA)");
        mipgiven_selftest();   // (after the palette check: P8 as it will be made)
        pal_n_ = 0;
        pal_saved_ = 0;
        std::fflush(stdout);
    }
    // ---- Swizzled mip chains (B3VITA_GPU_SWZ, default 1) -------------------------------------------------------------
    // Mip chains are stored swizzled (Morton order) so minified textures fetch fewer bytes; single-level textures stay linear.
    // GXM's exact order and padding are found by the start check (swz_selftest: candidates byte-compared against linear);
    // none matches: linear. 0: off; 2: on without the check.
    const int swz_ = [] { const char* e = std::getenv("B3VITA_GPU_SWZ"); return e && *e ? std::atoi(e) : 1; }();
    bool swz_on_ = false, swz_pal_ok_ = true;
    int swz_order_ = 0, swz_pad_ = 1;
    std::uint64_t swz_n_ = 0;
    unsigned swz_dim(int v) const { return unsigned(std::max(std::max(1, v), swz_pad_)); }
    // a texture drawn through copy_f into a tw x th offscreen target, read back (false: no target)
    bool copy_out(const SceGxmTexture& t, int tw, int th, std::vector<std::uint8_t>& out) {
        Off* o = offscreen_target(tw, th);
        if (!o) return false;
        cur_w_ = tw;
        cur_h_ = th;
        sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
        state_forget();
        set_full_viewport();
        const float one[4] = {1, 0, 0, 0};
        fullscreen(copy_f_, BlendKey{}, "scale", one, &t, false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        sceGxmFinish(ctx_);
        cur_w_ = kW;
        cur_h_ = kH;
        out.resize(std::size_t(tw) * th * 4);
        const std::uint8_t* q = static_cast<const std::uint8_t*>(o->out.base);
        for (int y = 0; y < th; ++y) std::memcpy(out.data() + std::size_t(y) * tw * 4, q + std::size_t(y) * o->stride * 4, std::size_t(tw) * 4);
        return true;
    }
    void swz_selftest() {
        if (swz_ <= 0) return;
        if (swz_ == 2) {
            swz_on_ = true;
            std::printf("[b3gfx] swizzled mip chains (gpu2, B3VITA_GPU_SWZ=2): on without the start check\n");
            return;
        }
        std::uint32_t seed = 777u;
        auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        std::uint32_t pal[200];
        for (std::uint32_t& c : pal) c = rnd() | (std::uint32_t(rnd() & 0xFF) << 24);
        struct Case { int tw, th; std::vector<int> sizes; };
        const Case cases[] = {{128, 128, {200, 64, 16, 5, 2, 1}}, {128, 32, {48, 6, 2, 1}}, {32, 128, {48, 6, 2, 1}}};
        std::vector<std::vector<std::uint8_t>> lv[3];
        std::vector<TextureLevel> tl[3];
        for (int c = 0; c < 3; ++c) {
            for (int k = 0;; ++k) {
                const int lw = std::max(1, cases[c].tw >> k), lh = std::max(1, cases[c].th >> k);
                std::vector<std::uint8_t> v(std::size_t(lw) * lh * 4);
                for (std::size_t i = 0; i < v.size(); i += 4) std::memcpy(&v[i], &pal[rnd() % 200], 4);
                lv[c].push_back(std::move(v));
                if (lw == 1 && lh == 1) break;
            }
            for (std::size_t k = 0; k < lv[c].size(); ++k)
                tl[c].push_back({std::max(1, cases[c].tw >> int(k)), std::max(1, cases[c].th >> int(k)), lv[c][k].data()});
        }
        const int keep_pal = pal_;
        // the chains drawn one way (linear, or the candidate) at every size; false: a texture or a draw not made
        auto draw_all = [&](bool p8, std::vector<std::vector<std::uint8_t>>& outs) {
            outs.clear();
            pal_ = p8 ? 2 : 0;
            for (int c = 0; c < 3; ++c) {
                Tex t;
                if (!make_tex_mips(t, tl[c]) || t.pal != p8) return false;
                for (const int sz : cases[c].sizes) {
                    outs.emplace_back();
                    if (!copy_out(t.t, sz, sz, outs.back())) outs.back().clear();   // (a size without a target: not compared)
                }
            }
            return true;
        };
        static const int pads[4] = {1, 8, 4, 16};
        std::vector<std::vector<std::uint8_t>> ref, got;
        int found = -1, tried = 0;
        swz_on_ = false;
        bool ok = draw_all(false, ref);
        for (int cand = 0; ok && cand < 8 && found < 0; ++cand) {
            swz_on_ = true;
            swz_order_ = cand & 1;
            swz_pad_ = pads[cand >> 1];
            ++tried;
            if (!draw_all(false, got)) continue;
            bool same = got.size() == ref.size();
            for (std::size_t i = 0; same && i < ref.size(); ++i) same = got[i] == ref[i];
            if (same) found = cand;
        }
        int p8 = -1;   // the P8 chains: -1 not checked, 0 differ, 1 identical
        if (found >= 0 && keep_pal > 0) {
            swz_on_ = false;
            if (draw_all(true, ref)) {
                swz_on_ = true;
                swz_pal_ok_ = true;
                p8 = draw_all(true, got) && got.size() == ref.size() ? 1 : 0;
                for (std::size_t i = 0; p8 == 1 && i < ref.size(); ++i) p8 = got[i] == ref[i] ? 1 : 0;
            }
            swz_pal_ok_ = p8 == 1;
        }
        pal_ = keep_pal;
        swz_on_ = found >= 0;
        if (!swz_on_) swz_order_ = 0, swz_pad_ = 1;
        swz_n_ = 0;
        std::printf("[b3gfx] swizzled mip chains (gpu2, B3VITA_GPU_SWZ): start check %s (%d of 8 layouts tried%s; P8 %s): %s\n",
                    !ok ? "NOT RUN" : found >= 0 ? "identical" : "DIFFER", tried,
                    found >= 0 ? (swz_order_ ? ", y in bit 0" : ", x in bit 0") : "", p8 < 0 ? "not checked" : p8 ? "identical" : "DIFFER (P8 linear)",
                    swz_on_ ? "on" : "off (linear)");
        if (found >= 0) std::printf("[b3gfx] swizzled layout: sides padded to at least %d\n", swz_pad_);
        std::fflush(stdout);
    }

    // ---- Alpha tests that cannot fail (B3VITA_GPU_AOPQ, default 1) ---------------------------------------------------
    // A draw whose alpha test passes for every pixel takes the variant without the test: no discard, so hidden-surface
    // removal keeps working. Proved from the chain's smallest texel alpha and the draw's smallest vertex alpha, each one
    // byte lower for rounding. Exact. Off with B3VITA_GXM_FAST=0.
    const bool aopq_ = [] { const char* e = std::getenv("B3VITA_GPU_AOPQ"); return !(e && *e == '0'); }();
    struct VKey {
        BufferId v, i;
        std::uint32_t first, count;
        bool operator<(const VKey& o) const { return std::tie(v, i, first, count) < std::tie(o.v, o.i, o.first, o.count); }
        bool operator==(const VKey& o) const { return v == o.v && i == o.i && first == o.first && count == o.count; }
    };
    struct VKeyHash {   // vmin_ is read for every fogged draw: a hash, not a tree walk
        std::size_t operator()(const VKey& k) const {
            std::uint32_t h = k.v * 0x9E3779B1u;
            h = (h ^ k.i) * 0x85EBCA77u;
            h = (h ^ k.first) * 0xC2B2AE3Du;
            return std::size_t((h ^ k.count) * 0x27D4EB2Fu);
        }
    };
    // with the draw's position and UV boxes (draw_bounds)
    struct DB {
        std::int16_t amin = -1;   // the smallest vertex alpha byte; -1: none (a bad index)
        bool box = false;         // lo / hi / ulo / uhi valid
        float lo[3] = {}, hi[3] = {}, ulo[2] = {}, uhi[2] = {};
    };
    std::unordered_map<VKey, DB, VKeyHash> vmin_;   // the smallest vertex alpha byte; -1: none (a bad index)
    long vmin_budget_ = 0;                // indices still to read this frame
    std::uint64_t aopq_n_ = 0, atest_n_ = 0, caropq_n_ = 0, car_n_ = 0;   // draws in the log window
    // the draw's smallest vertex alpha byte (rgba's byte 3), -1: not known (yet)
    int vertex_alpha_min(const DrawItem& it) {
        const DB* d = draw_bounds(it);   // (the same reading, with the boxes)
        return d ? d->amin : -1;
    }
    // true: no pixel of the draw fails its alpha test (see above); `model` 0 simple, 1 track, 2 sky
    bool atest_passes(const DrawItem& it, int model, unsigned test, bool textured, const Tex& tx, const float tint[4], const float params[4]) {
        // (the overlay's sharp alpha rewrites t.a in mesh_f.cg: never proved)
        if ((model == 1 || model == 2) && it.overlay && it.sharp_alpha && it.sharp_level > 0.0f) return false;
        auto pass = [&](int amin) {
            const double tlo = textured || model == 0 ? std::max(0, amin - 1) / 255.0 : 1.0;   // texel alpha, 0..1
            if (model == 0) {
                if (tint[3] < 0.0f) return false;
                const int vm = vertex_alpha_min(it);
                if (vm < 0) return false;
                return double(std::max(0, vm - 1)) / 255.0 * double(tint[3]) * tlo >= double(params[0]);
            }
            if (model == 1 && (it.track_type == 1 || it.track_type == 2)) return false;   // the alpha is the specular term
            const unsigned atst = (test >> 1) & 7u, aref = (test >> 4) & 255u;
            if (atst != 5 && atst != 6) return false;
            double alo;   // the GS alpha bytes the vertex stage hands on
            if (it.instance[3] >= 0.0f) alo = double(it.instance[3]);
            else {
                const int vm = vertex_alpha_min(it);
                if (vm < 0) return false;
                alo = double(std::max(0, vm - 1));
            }
            const double a = std::floor((textured ? tlo * alo : alo) - 1e-3);   // the fragment's floor(t.a x 128 x v_color.a) at least
            return atst == 5 ? a >= double(aref) : a > double(aref);
        };
        if (pass(int(tx.amin))) return true;
        // AOPQ2: the texels of the draw's UV box only
        if (!aopq2_ || aopq2_force_off_ || !fast_ || !tx.ag || !(textured || model == 0)) return false;
        if (model == 1 && (it.track_type == 1 || it.track_type == 2)) return false;
        const DB* d = draw_bounds(it);
        if (!d) return false;
        const bool cu = it.overlay ? !it.repeat_u : ((it.effect || it.shading == Shading::kTrack) && it.clamp_uv);   // (FLAGUV: track flags)   // draw_item's sampling
        const bool cv = it.overlay ? !it.repeat_v : ((it.effect || it.shading == Shading::kTrack) && it.clamp_uv);
        const float scroll = model == 0 ? 0.0f : it.uv_scroll;   // mesh_v.cg: v_uv.x += flags.y (the game's models)
        const bool own = it.texture < textures_.size() && &tx == &textures_[it.texture];
        int lo = 0, hi = 0;
        if (!tex_box_alpha(it, *d, own ? it.texture : 0xFFFFFFFEu, tx, scroll, cu, cv, lo, hi) || lo <= int(tx.amin)) return false;
        if (!pass(lo)) return false;
        last_box_ = true;
        return true;
    }

    // ==== Draw proofs and textures ====
    // The mip chains' counters (since the start; the 300-frame log, every 3000 frames)
    struct TexCount {
        std::uint64_t chains = 0, given = 0, levels = 0, partial = 0, p8 = 0, swz = 0, lin = 0, over_given = 0, over_gen = 0, pal_other = 0,
                      col_given = 0, col_chain = 0;
    };
    TexCount tc_;
    // ---- Mip chains of only the given levels (B3VITA_GPU_MIPGIVEN: 1 default when the start check passes; 0 off; 2 on
    // without the check). mipgiven_selftest: a chain with 5 given levels, each layout, byte-compared; past the last level
    // sampling must clamp to it.
    const int mipgiven_env_ = [] { const char* e = std::getenv("B3VITA_GPU_MIPGIVEN"); return e && *e ? std::atoi(e) : 1; }();
    bool mipgiven_ = false;
    void mipgiven_selftest() {
        mipgiven_ = mipgiven_env_ == 2;
        if (mipgiven_env_ != 1) {
            std::printf("[b3gfx] WP-B mip chains of the given levels (B3VITA_GPU_MIPGIVEN=%d): %s\n", mipgiven_env_,
                        mipgiven_ ? "on without the start check" : "off (whole chains)");
            return;
        }
        std::uint32_t seed = 4242u;
        auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        std::uint32_t pal[200];
        for (std::uint32_t& c : pal) c = rnd() | (std::uint32_t(rnd() & 0xFF) << 24);
        std::vector<std::vector<std::uint8_t>> lv;
        std::vector<TextureLevel> tl;
        for (int k = 0; k < 5; ++k) {
            const int s = 128 >> k;
            std::vector<std::uint8_t> v(std::size_t(s) * s * 4);
            for (std::size_t i = 0; i < v.size(); i += 4) std::memcpy(&v[i], &pal[rnd() % 200], 4);
            lv.push_back(std::move(v));
        }
        for (int k = 0; k < 5; ++k) tl.push_back({128 >> k, 128 >> k, lv[std::size_t(k)].data()});
        static const int sizes[6] = {200, 64, 16, 5, 2, 1};
        const int keep_pal = pal_;
        const bool keep_swz = swz_on_;
        mipgiven_ = true;
        int runs = 0, bad = 0;
        bool ok = true;
        auto draw = [&](bool p8, bool swz, std::vector<std::vector<std::uint8_t>>& outs) {
            outs.clear();
            pal_ = p8 ? 2 : 0;
            swz_on_ = swz;
            Tex t;
            if (!make_tex_mips(t, tl) || t.pal != p8 || sceGxmTextureGetMipmapCount(&t.t) != 5) return false;
            for (const int sz : sizes) {
                outs.emplace_back();
                if (!copy_out(t.t, sz, sz, outs.back())) return false;
            }
            return true;
        };
        auto same = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, const char* what, int sz) {
            ++runs;
            if (a == b && !a.empty()) return;
            ++bad;
            std::size_t d = 0;
            for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) d += a[i] != b[i];
            std::printf("[b3gfx] WP-B given-levels check (%s) at %dx%d: %u bytes differ\n", what, sz, sz, unsigned(d));
        };
        std::vector<std::vector<std::uint8_t>> ref, got;
        ok = draw(false, false, ref);
        if (ok) {   // past the last level: its level 4 alone
            Tex one;
            ok = make_tex(one, 8, 8, lv[4].data());
            for (int i = 4; ok && i < 6; ++i) {
                std::vector<std::uint8_t> o;
                ok = copy_out(one.t, sizes[i], sizes[i], o);
                if (ok) same(ref[std::size_t(i)], o, "past the last level vs the level alone", sizes[i]);
            }
        }
        auto against = [&](bool p8, bool swz, const char* what) {
            if (!ok) return;
            if (!draw(p8, swz, got)) { ok = false; return; }
            for (int i = 0; i < 6; ++i) same(ref[std::size_t(i)], got[std::size_t(i)], what, sizes[i]);
        };
        if (keep_swz) against(false, true, "RGBA swizzled");
        if (keep_pal > 0) against(true, false, "P8 linear");
        if (keep_pal > 0 && keep_swz && swz_pal_ok_) against(true, true, "P8 swizzled");
        pal_ = keep_pal;
        swz_on_ = keep_swz;
        mipgiven_ = ok && !bad;
        std::printf("[b3gfx] WP-B mip chains of the given levels (B3VITA_GPU_MIPGIVEN): start check %s (%d of %d targets identical): %s\n",
                    !ok ? "NOT RUN" : bad ? "DIFFER" : "identical", runs - bad, runs, mipgiven_ ? "on" : "off (whole chains)");
        tc_ = {};
        swz_n_ = 0;
        pal_n_ = 0;
        pal_saved_ = 0;
        std::fflush(stdout);
    }
    // ---- The draws' bounds (read once from static buffers, kept with the vertex alpha: vmin_) ----
    const DB* draw_bounds(const DrawItem& it) {
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (vb.dyn || ib.dyn) return nullptr;
        const VKey k{it.vertices, it.indices, it.first_index, it.index_count};
        auto f = vmin_.find(k);
        if (f != vmin_.end()) return &f->second;
        if (vmin_budget_ < long(it.index_count)) return nullptr;   // (later frames: a race's first frame does not read it all)
        vmin_budget_ -= long(it.index_count);
        const std::uint32_t* idx = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const std::uint8_t* vbytes = static_cast<const std::uint8_t*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        DB d;
        int m = 255;
        float lo[5] = {1e30f, 1e30f, 1e30f, 1e30f, 1e30f}, hi[5] = {-1e30f, -1e30f, -1e30f, -1e30f, -1e30f};
        bool fin = true;
        for (std::uint32_t j = 0; j < it.index_count; ++j) {
            const std::uint32_t v = idx[j];
            if (v >= nv) { m = -1; fin = false; break; }
            const std::uint8_t* p = vbytes + std::size_t(v) * sizeof(Vertex);
            m = std::min(m, int(p[offsetof(Vertex, rgba) + 3]));
            float q[5];
            std::memcpy(q, p + offsetof(Vertex, pos), 12);
            std::memcpy(q + 3, p + offsetof(Vertex, uv), 8);
            for (int c = 0; c < 5; ++c) {
                fin = fin && std::isfinite(q[c]);
                lo[c] = std::min(lo[c], q[c]);
                hi[c] = std::max(hi[c], q[c]);
            }
        }
        d.amin = std::int16_t(m);
        d.box = fin && it.index_count > 0;
        for (int c = 0; c < 3; ++c) d.lo[c] = lo[c], d.hi[c] = hi[c];
        for (int c = 0; c < 2; ++c) d.ulo[c] = lo[3 + c], d.uhi[c] = hi[3 + c];
        return &(vmin_[k] = d);
    }
    // ---- Fog proved 0 for a whole draw (B3VITA_GPU_FOGPROOF; under B3VITA_GXM_FAST) ----------------------------------
    // Fog is 0 when w <= 0 or z = fog.y + fog.x / w >= 65535. A draw whose largest clip w (over its position box, with a
    // margin) is in that range takes the fragment variant without fog: exact. Instanced runs: every member proved.
    const bool fogproof_ = [] { const char* e = std::getenv("B3VITA_GPU_FOGPROOF"); return e && *e && *e != '0'; }();   // default off (proves ~0.1 draws a frame for ~1.7 ms of render-thread CPU)
    bool fogproof_force_off_ = false;   // the self-test's reference
    std::uint64_t fogz_n_ = 0, fogz_car_n_ = 0, fogd_n_ = 0, fogd_car_n_ = 0;   // draws proved / fogged draws asked (log window)
    // w = c[0..2] . p + c[3] for a position p of the draw's model (part) space (Cg rows: mul(mul(p, model), view_proj).w)
    static void w_row(const float vp[16], const float m[16], double c[4]) {
        for (int j = 0; j < 4; ++j) {
            double s = 0;
            for (int r = 0; r < 4; ++r) s += double(m[j * 4 + r]) * double(vp[r * 4 + 3]);
            c[j] = s;
        }
    }
    static double box_max(const double c[3], double c3, const float lo[3], const float hi[3]) {
        double s = c3;
        for (int j = 0; j < 3; ++j) s += std::max(c[j] * double(lo[j]), c[j] * double(hi[j]));
        return s;
    }
    static bool fog_zero_at(const FrameParams& fp, double wmax) {
        if (!(fp.fog[0] > 0.0f) || !std::isfinite(wmax)) return false;
        const double wm = wmax + std::fabs(wmax) * 1e-3 + 1e-3;
        if (wm <= 0.0) return true;
        return double(fp.fog[1]) + double(fp.fog[0]) / wm >= 65535.0 + 64.0;
    }
    bool fog_proved(const FrameParams& fp, const DrawItem& it) {
        if (!fogproof_ || fogproof_force_off_ || !fast_ || it.overlay) return false;
        const DB* d = draw_bounds(it);
        if (!d || !d->box) return false;
        double c[4];
        w_row(fp.view_proj, it.model, c);
        return fog_zero_at(fp, box_max(c, c[3], d->lo, d->hi));
    }
    // a car part: p0 = a Za p + b Zb p + (1 - a - b) p with a, b in [0, 1] (car_v.cg; a zone may read as 0), so
    // c.p0 <= max(0, max over zones of c.Zp) x 2 + max |c.p| over the box
    bool car_fog_proved(const FrameParams& fp, const DrawItem& it, const CarParams& cp) {
        if (!fogproof_ || fogproof_force_off_ || !fast_) return false;
        const DB* d = draw_bounds(it);
        if (!d || !d->box) return false;
        double c[4];
        w_row(fp.view_proj, it.model, c);
        double wmax;
        if (cp.zones <= 0) wmax = box_max(c, c[3], d->lo, d->hi);
        else {
            double zmax = 0.0;
            for (int k = 0; k < std::min(cp.zones, 8); ++k) {
                const float* z = cp.zone[k];
                double e[3];
                for (int j = 0; j < 3; ++j) e[j] = c[0] * z[j * 4 + 0] + c[1] * z[j * 4 + 1] + c[2] * z[j * 4 + 2];
                const double e3 = c[0] * z[12] + c[1] * z[13] + c[2] * z[14];
                zmax = std::max(zmax, box_max(e, e3, d->lo, d->hi));
            }
            const double nc[3] = {-c[0], -c[1], -c[2]};
            const double pabs = std::max(box_max(c, 0.0, d->lo, d->hi), box_max(nc, 0.0, d->lo, d->hi));
            wmax = c[3] + 2.0 * zmax + pabs;
        }
        return fog_zero_at(fp, wmax);
    }
    // ---- Tighter alpha bounds (B3VITA_GPU_AOPQ2, default 1; under AOPQ and B3VITA_GXM_FAST) --------------------------
    // Bounds over only the texels the draw can read (its UV box + the bilinear footprint, every level) from the chain's 4 x 4
    // block bounds. Exact. B3VITA_GPU_CARAS: a car part whose As floors to >= 128 everywhere draws unblended (the GPU
    // saturates the source alpha); B3VITA_GPU_CARAS_VERIFY checks it once on the device.
    const bool aopq2_ = [] { const char* e = std::getenv("B3VITA_GPU_AOPQ2"); return !(e && *e == '0'); }();
    bool aopq2_force_off_ = false;   // the self-test's reference
    bool caras_ = [] { const char* e = std::getenv("B3VITA_GPU_CARAS"); return !(e && *e == '0'); }();
    bool caras_force_off_ = false;
    int caras_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_CARAS_VERIFY"); return e && *e == '0' ? 0 : 1; }();   // 1 to do, 2 done
    unsigned caras_verify_tries_ = 0;
    std::uint64_t aopq2_n_ = 0, caras_n_ = 0;   // draws the new bounds made untested / unblended (log window)
    bool last_box_ = false;                     // the last atest_passes was proved by the UV box (draw_item counts it)
    struct TBKey {
        VKey v;
        std::uint32_t tex, scroll;
        const void* grid;
        std::uint8_t clamp;
        bool operator<(const TBKey& o) const {
            return std::tie(v, tex, scroll, grid, clamp) < std::tie(o.v, o.tex, o.scroll, o.grid, o.clamp);
        }
    };
    std::map<TBKey, std::int32_t> tbox_;   // the texel alpha bounds over the box: lo | hi << 8; -1: not known
    long tbox_budget_ = 0;                 // blocks still to visit this frame
    std::uint64_t tbox_frame_ = ~0ull;
    // the texel index ranges [r0, r1] (and [r2, r3]) of a side of n texels that UVs in [a, b] can read
    static int tex_ranges(double a, double b, int n, bool clamp, int r[4]) {
        if (!std::isfinite(a) || !std::isfinite(b) || a > b || std::fabs(a) > 1e6 || std::fabs(b) > 1e6) return 0;
        const double x0 = std::floor(a * n - 0.5) - 1.0, x1 = std::floor(b * n - 0.5) + 2.0;
        if (clamp) {
            r[0] = int(std::clamp(x0, 0.0, double(n - 1)));
            r[1] = int(std::clamp(x1, 0.0, double(n - 1)));
            return 1;
        }
        if (x1 - x0 + 1.0 >= double(n)) { r[0] = 0; r[1] = n - 1; return 1; }
        const long m0 = ((long(x0) % n) + n) % n, m1 = m0 + long(x1 - x0);
        r[0] = int(m0);
        if (m1 < n) { r[1] = int(m1); return 1; }
        r[1] = n - 1;
        r[2] = 0;
        r[3] = int(m1 - n);
        return 2;
    }
    // the alpha bytes [lo, hi] of every texel the draw's sampling of `tx` can read (false: not known)
    bool tex_box_alpha(const DrawItem& it, const DB& d, std::uint32_t tex_id, const Tex& tx, float uscroll, bool cu, bool cv, int& lo, int& hi) {
        if (!tx.ag || !d.box) return false;
        if (tbox_frame_ != frames_) {
            tbox_frame_ = frames_;
            tbox_budget_ = 300000;
            if (tbox_.size() > 40000) tbox_.clear();
        }
        std::uint32_t sb;
        std::memcpy(&sb, &uscroll, 4);
        const TBKey key{VKey{it.vertices, it.indices, it.first_index, it.index_count}, tex_id, sb, tx.ag.get(),
                        std::uint8_t((cu ? 1 : 0) | (cv ? 2 : 0))};
        auto f = tbox_.find(key);
        if (f != tbox_.end()) {
            if (f->second < 0) return false;
            lo = f->second & 255;
            hi = (f->second >> 8) & 255;
            return true;
        }
        const double u0 = double(d.ulo[0]) + double(uscroll), u1 = double(d.uhi[0]) + double(uscroll), v0 = d.ulo[1], v1 = d.uhi[1];
        int l = 255, h = 0;
        bool ok = true;
        for (const Tex::AlphaGrid::Level& L : tx.ag->lv) {
            int xr[4], yr[4];
            const int nx = tex_ranges(u0, u1, L.w, cu, xr), ny = tex_ranges(v0, v1, L.h, cv, yr);
            if (!nx || !ny) { ok = false; break; }
            for (int a = 0; a < ny; ++a)
                for (int b = 0; b < nx; ++b) {
                    const int by0 = yr[2 * a] >> 2, by1 = yr[2 * a + 1] >> 2, bx0 = xr[2 * b] >> 2, bx1 = xr[2 * b + 1] >> 2;
                    tbox_budget_ -= long(by1 - by0 + 1) * long(bx1 - bx0 + 1);
                    if (tbox_budget_ < 0) return false;   // (not cached: a later frame)
                    for (int y = by0; y <= by1; ++y)
                        for (int x = bx0; x <= bx1; ++x) {
                            const std::size_t i = std::size_t(y) * L.gw + x;
                            l = std::min(l, int(L.mn[i]));
                            h = std::max(h, int(L.mx[i]));
                        }
                }
        }
        tbox_[key] = ok ? std::int32_t(l | (h << 8)) : -1;
        if (!ok) return false;
        lo = l;
        hi = h;
        return true;
    }
    // CARAS: the part's As floors to >= 128 at every pixel (see above)
    bool car_as_opaque(const DrawItem& it, const CarParams& c) {
        if (!caras_ || caras_force_off_ || !aopq2_ || aopq2_force_off_ || !fast_ || c.base[3] != c.full[3]) return false;
        const DB* d = draw_bounds(it);
        if (!d || !d->box) return false;
        const double fa = std::max(0.0, double(c.full[3]));
        const double t = fa < 2147483520.0 ? std::trunc(fa) : 0.0;
        const double vbyte = t - 256.0 * std::floor(t / 256.0);   // car_v.cg gs_byte: the vertex alpha byte, every vertex
        const bool has_tex = it.texture < textures_.size();
        const Tex& tx = has_tex ? textures_[it.texture] : white_;
        int lo = tx.amin, blo = 0, bhi = 0;
        if (tex_box_alpha(it, *d, has_tex ? it.texture : 0xFFFFFFFEu, tx, 0.0f, false, false, blo, bhi)) lo = std::max(lo, blo);
        // car_f.cg: a = floor(t.a x 128 x v.a / 128): one byte lower each for the filter and the interpolation
        const double a = std::floor(std::max(0, lo - 1) / 255.0 * std::max(0.0, vbyte - 1.0) - 1e-3);
        return a >= 128.0;
    }
    // the first frame with CARAS parts: offscreen without and with them, byte for byte, once
    void caras_verify(const FrameParams& fp, const Items& items) {
        std::size_t parts = 0;
        for (const DrawItem& it : items)
            if (it.shading == Shading::kCar && it.car_ && it.car_->alpha_as && it.car_->fade == 1.0f && it.index_count &&
                it.vertices < buffers_.size() && it.indices < buffers_.size() && car_as_opaque(it, *it.car_))
                ++parts;
        if (!parts) return;
        std::vector<std::uint8_t> s0, s1;
        const bool keep = caras_force_off_;
        caras_force_off_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        caras_force_off_ = false;
        const std::uint64_t n0 = caras_n_;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        const std::uint64_t used = caras_n_ - n0;
        caras_n_ = n0;
        caras_force_off_ = keep;
        std::size_t differ = 0;
        for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) differ += s0[i] != s1[i];
        const bool ok = c && d && s0.size() == s1.size();
        if (ok && used == 0) return;   // (the opaque car variants still compiling: a later frame)
        ++caras_verify_tries_;
        if (!ok && caras_verify_tries_ < 3) return;
        caras_verify_ = 2;
        if (!ok || differ) caras_ = false;
        std::printf("[b3gfx] WP-B CARAS check (B3VITA_GPU_CARAS_VERIFY) frame %llu: %llu car parts unblended: %s (%zu bytes differ)%s\n",
                    (unsigned long long)frames_, (unsigned long long)used, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ,
                    caras_ ? "" : ": CARAS off");
        std::fflush(stdout);
    }
    // ---- B3VITA_GXM_SELFTEST pairs: each lever off and on with the rest live, offscreen at 960 x 544; the exact ones byte for
    // byte, VFOG by its max / mean byte difference ----
    unsigned wpb_runs_[5] = {}, wpb_bad_[5] = {};
    void wpb_selftest(const FrameParams& fp, const Items& items) {
        auto pair = [&](int k, const char* what, bool& off_flag, const std::function<std::uint64_t()>& used, bool exact) {
            std::vector<std::uint8_t> s0, s1;
            const bool keep = off_flag;
            off_flag = true;
            const bool c = draw_offscreen(kW, kH, fp, items, s0);
            off_flag = false;
            const std::uint64_t u0 = used();
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            const std::uint64_t un = used() - u0;
            off_flag = keep;
            std::size_t sd = 0, big = 0;
            int mx = 0;
            double sum = 0.0;
            for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) {
                const int df = std::abs(int(s0[i]) - int(s1[i]));
                sd += df != 0;
                big += df > 48;
                mx = std::max(mx, df);
                sum += df;
            }
            const double mean = s0.empty() ? 0.0 : sum / double(s0.size());
            ++wpb_runs_[k];
            const bool bad = !c || !d || (exact ? sd != 0 : big != 0);
            if (bad) ++wpb_bad_[k];
            std::printf("[b3gfx] selftest frame %llu (%s): %llu draws through it: %s (%zu bytes differ, max %d, mean %.4f; %u of %u checks bad)\n",
                        (unsigned long long)frames_, what, (unsigned long long)un,
                        !c || !d ? "NOT CHECKED" : exact ? (sd ? "DIFFER" : "identical") : big ? "DIFFER (bytes off by more than 48)" : sd ? "equivalent" : "identical",
                        sd, mx, mean, wpb_bad_[k], wpb_runs_[k]);
        };
        if (fogproof_) pair(0, "WP-B step 2 fog proved 0, B3VITA_GPU_FOGPROOF", fogproof_force_off_, [&] { return fogz_n_ + fogz_car_n_; }, true);
        if (aopq2_ && aopq_) pair(1, "WP-B step 3 UV-box alpha bounds + CARAS, B3VITA_GPU_AOPQ2", aopq2_force_off_, [&] { return aopq2_n_ + caras_n_; }, true);
        if (aopq2_ && caras_) pair(2, "WP-B step 3 CARAS car parts unblended, B3VITA_GPU_CARAS", caras_force_off_, [&] { return caras_n_; }, true);
        if (carfold_ && carvar_) pair(3, "WP-B step 6 car_f fold, B3VITA_GPU_CARFOLD", carfold_force_off_, [&] { return carfold_n_; }, true);
        if (vfog_) pair(4, "WP-B O6 per-vertex fog, B3VITA_GPU_VFOG", vfog_force_off_, [&] { return vfog_n_ + vfog_car_n_; }, false);
        std::fflush(stdout);
    }
    // ---- The 300-frame log's lines (draw_frame's log block) ----
    void wpb_line() {
        const double n = 300.0;
        std::printf("[b3gfx] WP-B a frame: fog proved 0 (B3VITA_GPU_FOGPROOF %d) %.1f of %.1f fogged mesh draws, %.1f of %.1f fogged car parts; "
                    "UV-box alpha proofs (AOPQ2 %d) %.1f draws; CARAS (%d, check %s) %.1f car parts unblended; car_f fold (CARFOLD %d) %.1f; "
                    "per-vertex fog (VFOG %d) %.1f mesh, %.1f car draws\n",
                    fogproof_ ? 1 : 0, double(fogz_n_) / n, double(fogd_n_) / n, double(fogz_car_n_) / n, double(fogd_car_n_) / n, aopq2_ ? 1 : 0,
                    double(aopq2_n_) / n, caras_ ? 1 : 0, caras_verify_ == 2 ? "done" : caras_verify_ == 1 ? "pending" : "off", double(caras_n_) / n,
                    carfold_ ? 1 : 0, double(carfold_n_) / n, vfog_ ? 1 : 0, double(vfog_n_) / n, double(vfog_car_n_) / n);
        fogz_n_ = fogd_n_ = fogz_car_n_ = fogd_car_n_ = aopq2_n_ = caras_n_ = carfold_n_ = vfog_n_ = vfog_car_n_ = 0;
        if (frames_ % 3000 == 0) {
            const TexCount& t = tc_;
            const double c = t.chains ? double(t.chains) : 1.0, p = t.p8 ? double(t.p8) : 1.0;
            std::printf("[b3gfx] WP-B mip chains (MIPGIVEN %d): %llu made, levels given %.2f / in the chain %.2f a chain, %llu with fewer levels "
                        "given than the whole chain; P8 %llu (colours %.1f in the given levels, %.1f in the chain), RGBA swizzled %llu, linear "
                        "%llu; RGBA because the given levels have > 256 colours %llu, only the generated levels %llu (P8 with MIPGIVEN), "
                        "no palette (off / memory) %llu; P8 saved %.1f MB\n",
                        mipgiven_ ? 1 : 0, (unsigned long long)t.chains, double(t.given) / c, double(t.levels) / c, (unsigned long long)t.partial,
                        (unsigned long long)t.p8, double(t.col_given) / p, double(t.col_chain) / p, (unsigned long long)t.swz,
                        (unsigned long long)t.lin, (unsigned long long)t.over_given, (unsigned long long)t.over_gen,
                        (unsigned long long)t.pal_other, double(pal_saved_) / 1048576.0);
            g4_census_line();
        }
    }
    // ---- The TEST_1 decode once a draw (B3VITA_GPU_ATU, default 1) ---------------------------------------------------
    // mesh_f.cg (FV_ATU) reads an interval: pass iff x <= a <= y and a != z, instead of decoding ATE / ATST / AREF per pixel.
    // Off with B3VITA_GXM_FRAMEUB=1 (its uniform writer does not know the new uniform).
    const bool atu_ = [] { const char* e = std::getenv("B3VITA_GPU_ATU"); return !(e && *e == '0'); }();
    static void atest_range(unsigned test, float r[4]) {
        const float aref = float((test >> 4) & 255u), big = 1e9f;
        r[0] = -big;
        r[1] = big;
        r[2] = -1.0f;
        r[3] = 0.0f;
        switch ((test >> 1) & 7u) {
        case 0: r[0] = 1.0f; r[1] = 0.0f; break;   // NEVER
        case 2: r[1] = aref - 1.0f; break;          // LESS
        case 3: r[1] = aref; break;                 // LEQUAL
        case 4: r[0] = r[1] = aref; break;          // EQUAL
        case 5: r[0] = aref; break;                 // GEQUAL
        case 6: r[0] = aref + 1.0f; break;          // GREATER
        case 7: r[2] = aref; break;                 // NOTEQUAL
        default: break;                             // ALWAYS (no test variant)
        }
    }
    // ---- Car parts drawn opaque (B3VITA_GPU_CAROPQ, default 1) --------------------------------------------------------
    // A car part without ALPHA_1 As, with FIX 128 and no fade has keep = 0: CF_OPAQUE writes the same bytes unblended,
    // so hidden-surface removal shades only its visible pixels.
    const bool caropq_ = [] { const char* e = std::getenv("B3VITA_GPU_CAROPQ"); return !(e && *e == '0'); }();
    static constexpr int kCarOpqF = 257;
    // ---- Car fragment variants (B3VITA_GPU_CARVAR, default 1; 0 = the uber car_f.cg) --------------------------------
    // A variant per (opaque, env mode, gloss, glass, fog) decides each branch at compile time; exact. The uber shader draws
    // until a variant compiles. B3VITA_GPU_CARSHARE (60 mode default): the reflected sky computed once (rounding only).
    static bool sixty_mode() {
        const char* pm = std::getenv("B3NATIVE_PRESENT");
        return pm && std::strcmp(pm, "60") == 0;
    }
    const bool carvar_ = [] { const char* e = std::getenv("B3VITA_GPU_CARVAR"); return !(e && *e == '0'); }();
    const bool carshare_ = [] { const char* e = std::getenv("B3VITA_GPU_CARSHARE"); return e && *e ? *e != '0' : sixty_mode(); }();
    bool carvar_force_off_ = false;   // the self-test's reference / probe 4's window
    // B3VITA_GPU_CARFAST (60 mode default): env-pass variants take CF_FAST (polynomial atan2, |error| <= 1e-5 rad, one
    // division for the dome point): rounding only; the 30 FPS mode keeps the exact form
    const bool carfast_ = [] { const char* e = std::getenv("B3VITA_GPU_CARFAST"); return e && *e ? *e != '0' : sixty_mode(); }();
    bool carfast_force_off_ = false;   // probe 4's window 22
    bool p4_car_noenv_ = false;        // probe 4 window 19: the car parts drawn without their env pass
    // B3VITA_GPU_FOGALU (60 mode default): fogged mesh variants compute fog_amount on the ALU instead of the fogtab read
    // (a dependent texture read every fogged pixel); a 1/128 step may flip now and then. Car fog keeps its table.
    const bool fogalu_ = [] { const char* e = std::getenv("B3VITA_GPU_FOGALU"); return e && *e ? *e != '0' : sixty_mode(); }();
    bool fogalu_force_off_ = false;   // the self-test's reference / probe 4's window 23
    std::uint64_t fogalu_n_ = 0;      // draws through an FV_FOGALU variant
    // ---- Per-vertex fog in the 60 FPS mode (B3VITA_GPU_VFOG: default 1 in the native build's 60 mode) -----------------
    // Not exact: the fog factor is computed per vertex (VV_VFOG / CV_VFOG) and interpolated; the fragment twins read it.
    // Keys: mesh fragment kVfogF +, mesh vertex kVfogV +, car vertex kVfogCarV +, car fragment + kCarVfog. Uncompiled: table form.
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    static constexpr bool kVfogNative = true;
#else
    static constexpr bool kVfogNative = false;
#endif
    const bool vfog_ = [] { const char* e = std::getenv("B3VITA_GPU_VFOG"); return e && *e ? *e != '0' : kVfogNative && sixty_mode(); }();
    bool vfog_force_off_ = false;   // the self-test's reference
    bool vfog_draw_ = false;        // draw_item: this draw takes the VFOG twins
    bool vfog_car_off_ = false;     // a car pairing refused by the patcher
    std::uint64_t vfog_n_ = 0, vfog_car_n_ = 0;   // draws through the twins (log window)
    static constexpr int kVfogV = 0x4000, kVfogF = 0x4000, kVfogCarV = 0x4200;
    bool vfog_live() const { return vfog_ && !vfog_force_off_ && variants_; }   // (not under fast_: the fast-path check's both sides alike)
    // ---- car_f.cg's mode.w / to_sun.w branches in the variant key (B3VITA_GPU_CARFOLD, default 1; exact) ----
    const bool carfold_ = [] { const char* e = std::getenv("B3VITA_GPU_CARFOLD"); return !(e && *e == '0'); }();
    bool carfold_force_off_ = false;
    std::uint64_t carfold_n_ = 0;
    static constexpr int kCarVarF = 512;   // + opaque 1 | env mode 2 / 4 | gloss 8 | glass 16 | fog 32 | share 64 | fast 128
    // | the env sky bound 256 | in frame units 512 | the sun blob 1024 | folded 2048 (CF_MW / CF_SUN defined) | VFOG 4096
    static constexpr int kCarFold = 2048, kCarVfog = 4096;
    static bool car_var_key(int key) {   // (+ CARMSK's 0x10000, b3gfx_gxm_punch.inc; + CARHZA's 0x8000)
        const int k = key - kCarVarF;   // (+ HVARY's kCarHv 0x20000 / kCarHvc 0x40000, b3gfx_gxm_gpu14.inc)
        return k >= 0 && k < 0x4000000 && (k & 0x100000) == 0 &&   // (+ CARVENV's kCarVenv 0x200000, b3gfx_gxm_gpu16.inc)
               (k & ~(0x10000 | 0x8000 | kCarHv | kCarHvc | kCarNofade | kCarVenv | kCarG18)) < 8192;   // (+ CARNOFADE 0x80000; SHCUT's 0x400000-0x2000000)
    }
    std::uint64_t carvar_n_ = 0;   // draws through a variant in the log window
    // ---- Half precision colour (B3VITA_GPU_HALF=1, opt-in): mesh_f.cg's FV_HALF ----
    const bool half_ = [] { const char* e = std::getenv("B3VITA_GPU_HALF"); return e && *e == '1'; }();

    void upload_tex(Tex& t, const std::uint8_t* rgba) {
        const std::size_t row = std::size_t(t.w) * 4;
        t.ag.reset();   // the block bounds were the old texels'
        ++t.pre_ver;
        if (!t.swz && upload_fuse()) {   // copy and alpha minimum in one pass
            std::uint8_t m = 255;
            if (t.stride == unsigned(t.w)) m = copy_alpha_min(t.mem, rgba, std::size_t(t.w) * std::size_t(t.h));
            else
                for (int y = 0; y < t.h; ++y)
                    m = std::min(m, copy_alpha_min(t.mem + std::size_t(y) * t.stride * 4, rgba + std::size_t(y) * row, std::size_t(t.w)));
            t.amin = std::min(t.amin, m);   // a bound of the old and new texels
        } else {
        t.amin = std::min(t.amin, alpha_min(rgba, std::size_t(t.w) * std::size_t(t.h)));   // a bound of the old and new texels
        if (t.swz) swz_level(t.mem, rgba, unsigned(t.w), unsigned(t.h), unsigned(t.w), swz_dim(t.w), swz_dim(t.h), 4, swz_order_);   // level 0
        else if (t.stride == unsigned(t.w)) std::memcpy(t.mem, rgba, row * std::size_t(t.h));
        else
            for (int y = 0; y < t.h; ++y) std::memcpy(t.mem + std::size_t(y) * t.stride * 4, rgba + std::size_t(y) * row, row);
        }
        ++stats_.uploads;
        b3perf::count(b3perf::kUploads);
        stats_.upload_bytes += row * std::size_t(t.h);
        b3perf::count(b3perf::kUploadBytes, row * std::size_t(t.h));
        hud_box_set(t, rgba, t.w, t.h);   // (B3VITA_GPU_HUDTRIM only)
    }

    // ---- programs ----
    SceGxmVertexProgram* vertex_program(Prog& p, bool corners, bool inst = false) {
        SceGxmVertexAttribute va[10]{};
        unsigned n = 0;
        auto attr = [&](const char* name, unsigned off, SceGxmAttributeFormat fmt, unsigned comps) {
            const SceGxmProgramParameter* prm = p.param(name);
            if (!prm) return;
            va[n].streamIndex = inst && name[0] == 'i' && name[1] == '_' ? 1 : 0;   // i_m0..i_m3, i_c: stream 1
            va[n].offset = std::uint16_t(off);
            va[n].format = std::uint8_t(fmt);
            va[n].componentCount = std::uint8_t(comps);
            va[n].regIndex = std::uint16_t(sceGxmProgramParameterGetResourceIndex(prm));
            ++n;
        };
        SceGxmVertexStream vs{};
        if (corners) {
            attr("corner", 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2);
            vs.stride = sizeof(Corner);
            vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        } else {
            attr("pos", 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3);
            attr("normal", 12, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3);
            attr("uv", 24, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2);
            attr("rgba", 32, SCE_GXM_ATTRIBUTE_FORMAT_U8N, 4);
            attr("extra", 36, SCE_GXM_ATTRIBUTE_FORMAT_U16, 2);
            attr("part", 32, SCE_GXM_ATTRIBUTE_FORMAT_U8, 1);   // car_v.cg CV_PAL (the copy's rgba byte 0)
            attr("vw", 32, SCE_GXM_ATTRIBUTE_FORMAT_F32, 1);    // popcorn_v.cg's V.w (the rgba bytes as a float)
            vs.stride = sizeof(Vertex);
            vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
        }
        SceGxmVertexStream vs2[2] = {vs, {}};
        if (inst) {   // (B3VITA_GXM_INST): mesh_v.cg VV_INST's per-instance record (b3gfx/batch.h InstanceRecord) in stream 1
            attr("i_m0", 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4);
            attr("i_m1", 16, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4);
            attr("i_m2", 32, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4);
            attr("i_m3", 48, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4);
            attr("i_c", 64, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4);
            vs2[1].stride = sizeof(b3gfx::batch::InstanceRecord);
            vs2[1].indexSource = SCE_GXM_INDEX_SOURCE_INSTANCE_32BIT;
        }
        SceGxmVertexProgram* vp = nullptr;
        if (int r = sceGxmShaderPatcherCreateVertexProgram(patcher_, p.id, va, n, vs2, inst ? 2 : 1, &vp); r < 0) {
            std::printf("[b3gfx] vertex program: %d\n", r);
            return nullptr;
        }
        return vp;
    }
    SceGxmFragmentProgram* fragment_program(Prog& f, const Prog& v, const BlendKey& b) {
        const std::uint64_t key0 = b.key() ^ (std::uint64_t(reinterpret_cast<std::uintptr_t>(&f)) * 0x9E3779B97F4A7C15ull) ^
                                   std::uint64_t(reinterpret_cast<std::uintptr_t>(&v));
        std::uint64_t key = key0;
        if (fp_msaa_ != SCE_GXM_MULTISAMPLE_NONE) key ^= 0xD6E8FEB86659FD93ull * std::uint64_t(fp_msaa_);   // MSAA: its own forms (NONE keys as before)
        if (fp_last_ok_ && key == fp_last_key_) return fp_last_;   // neighbouring draws repeat (the same map entry)
        auto it = fprogs_.find(key);
        if (it != fprogs_.end()) {
            fp_last_ok_ = true;
            fp_last_key_ = key;
            return fp_last_ = it->second;
        }
        SceGxmFragmentProgram* fp = fragment_create(f, v, b, fp_msaa_);
        fprogs_[key] = fp;
        if (fpc_on_ && fp && !fpc_prewarming_) fpc_note(f, v, b, fp_msaa_);   // the learned list
        if (ms_twin_ && fp && fp_msaa_ != SCE_GXM_MULTISAMPLE_NONE)   // the other dynres levels' forms made now too (b3gfx_gxm_msaa.inc)
            for (SceGxmMultisampleMode m : {SCE_GXM_MULTISAMPLE_NONE, SCE_GXM_MULTISAMPLE_2X, SCE_GXM_MULTISAMPLE_4X}) {
                if (m == fp_msaa_) continue;
                const std::uint64_t k2 = m == SCE_GXM_MULTISAMPLE_NONE ? key0 : key0 ^ (0xD6E8FEB86659FD93ull * std::uint64_t(m));
                if (fprogs_.count(k2)) continue;
                if (SceGxmFragmentProgram* t = fragment_create(f, v, b, m)) {   // (a refused twin is not kept: made again at its first use)
                    fprogs_[k2] = t;
                    ++ms_twins_;
                } else
                    ++ms_twin_bad_;
            }
        return fp;
    }
    SceGxmFragmentProgram* fragment_create(Prog& f, const Prog& v, const BlendKey& b, SceGxmMultisampleMode msaa) {
        SceGxmBlendInfo bi{};
        bi.colorMask = SceGxmColorMask(b.mask);
        bi.colorFunc = SceGxmBlendFunc(b.cfunc);
        bi.alphaFunc = SceGxmBlendFunc(b.afunc);
        bi.colorSrc = SceGxmBlendFactor(b.csrc);
        bi.colorDst = SceGxmBlendFactor(b.cdst);
        bi.alphaSrc = SceGxmBlendFactor(b.asrc);
        bi.alphaDst = SceGxmBlendFactor(b.adst);
        SceGxmFragmentProgram* fp = nullptr;
        const bool plain = !b.on && b.mask == SCE_GXM_COLOR_MASK_ALL;
        const std::uint64_t fpc_t0 = now_ns();   // the patcher's create timed (log only)
        if (int r = sceGxmShaderPatcherCreateFragmentProgram(patcher_, f.id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, msaa,
                                                             plain ? nullptr : &bi, v.prog, &fp); r < 0) {
            std::printf("[b3gfx] fragment program: %d%s\n", r, msaa != SCE_GXM_MULTISAMPLE_NONE ? " (MSAA form)" : "");
            fp = nullptr;
        }
        const std::uint64_t fpc_dt = now_ns() - fpc_t0;
        ++fpc_n_;
        fpc_ns_ += fpc_dt;
        if (!fpc_prewarming_) { ++fpc_span_n_; fpc_span_ns_ += fpc_dt; }
        return fp;
    }
    // ---- B3VITA_FPROG_CACHE=1: fragment programs learned across runs ---------------------------------------------------
    // Every fragment program made at a draw is added to cache_dir()/fprogs.txt; at each loading screen (once the variant
    // queue is empty) every listed entry whose programs exist this run is made through fragment_program, so a race's first
    // draws find them made. Same programs, earlier.
    const bool fpc_on_ = [] { const char* e = std::getenv("B3VITA_FPROG_CACHE"); return e && *e && *e != '0'; }();
    std::uint64_t fpc_n_ = 0, fpc_ns_ = 0, fpc_span_n_ = 0, fpc_span_ns_ = 0;
    std::vector<std::string> fpc_lines_;        // the file's lines and the ones added (in order)
    std::unordered_set<std::string> fpc_known_;
    bool fpc_loaded_ = false, fpc_prewarming_ = false, fpc_done_up_ = false;
    std::vector<std::pair<const char*, Prog*>> fpc_named() {
        return {{"mesh_v", &mesh_v_}, {"mesh_f", &mesh_f_}, {"car_v", &car_v_}, {"car_f", &car_f_}, {"fsq_v", &fsq_v_},
                {"present_f", &present_f_}, {"spec_f", &spec_f_}, {"clear_v", &clear_v_}, {"clear_f", &clear_f_}, {"copy_f", &copy_f_},
                {"hr_f0", &hr_f_[0]}, {"hr_f1", &hr_f_[1]}, {"hr_f2", &hr_f_[2]}, {"hr_f3", &hr_f_[3]},
                {"g15_bv", &g15_bv_}, {"g15_bf0", &g15_bf_[0]}, {"g15_bf1", &g15_bf_[1]}, {"g15_bf2", &g15_bf_[2]},
                {"mcsc_f", &mcsc_f_}, {"blur_f", &blur_f_}, {"blur0_f", &blur0_f_}, {"blur1_f", &blur1_f_}, {"blur2_f", &blur2_f_},
                {"blur8_f", &blur8_f_}, {"copy_blur_f", &copy_blur_f_}, {"blur01_f", &blur01_f_}, {"pg_v", &pg_v_}, {"reproj_v", &reproj_v_}};
    }
    std::string fpc_id(const Prog* p) {   // a program's name across runs ("": not one of the known ones: not listed)
        for (const auto& n : fpc_named()) if (n.second == p) return n.first;
        for (const auto& kv : vvars_) if (&kv.second.prog == p) return "V" + std::to_string(kv.first);
        for (const auto& kv : fvars_) if (&kv.second.prog == p) return "F" + std::to_string(kv.first);
        return {};
    }
    Prog* fpc_find(const char* id) {
        if ((id[0] == 'V' || id[0] == 'F') && id[1] >= '0' && id[1] <= '9') {
            auto& m = id[0] == 'V' ? vvars_ : fvars_;
            const auto it = m.find(std::atoi(id + 1));
            return it != m.end() && it->second.ok ? &it->second.prog : nullptr;   // only an adopted variant
        }
        for (const auto& n : fpc_named()) if (std::strcmp(n.first, id) == 0) return n.second;
        return nullptr;
    }
    void fpc_load() {
        if (fpc_loaded_) return;
        fpc_loaded_ = true;
        if (std::FILE* f = std::fopen((cache_dir() + "/fprogs.txt").c_str(), "r")) {
            char line[160];
            while (std::fgets(line, sizeof line, f)) {
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                if (!l.empty() && fpc_known_.insert(l).second) fpc_lines_.push_back(l);
            }
            std::fclose(f);
        }
    }
    void fpc_note(const Prog& f, const Prog& v, const BlendKey& b, SceGxmMultisampleMode m) {
        fpc_load();
        const std::string fid = fpc_id(&f), vid = fpc_id(&v);
        if (fid.empty() || vid.empty()) return;
        char line[160];
        std::snprintf(line, sizeof line, "fp %s %s %016llx %d", fid.c_str(), vid.c_str(), static_cast<unsigned long long>(b.key()), int(m));
        if (!fpc_known_.insert(line).second) return;
        fpc_lines_.push_back(line);
        sceIoMkdir("ux0:data/burnout3", 0777);
        sceIoMkdir(cache_dir().c_str(), 0777);
        if (std::FILE* o = std::fopen((cache_dir() + "/fprogs.txt").c_str(), "a")) {
            std::fprintf(o, "%s\n", line);
            std::fclose(o);
        }
    }
    void fpc_prewarm(unsigned kind) {
        fpc_load();
        const std::uint64_t t0 = now_ns(), n0 = fpc_n_;
        int made = 0, known = 0, skipped = 0;
        const SceGxmMultisampleMode keep = fp_msaa_;
        fpc_prewarming_ = true;
        for (const std::string& l : fpc_lines_) {
            char fid[48], vid[48];
            unsigned long long bk = 0;
            int m = 0;
            if (std::sscanf(l.c_str(), "fp %47s %47s %llx %d", fid, vid, &bk, &m) != 4) continue;
            Prog* f = fpc_find(fid);
            Prog* v = fpc_find(vid);
            if (!f || !v || !f->id || !v->prog) { ++skipped; continue; }   // a program not loaded / its variant not ready this run
            BlendKey b;
            b.on = std::uint8_t(bk);
            b.cfunc = std::uint8_t(bk >> 8);
            b.csrc = std::uint8_t(bk >> 16);
            b.cdst = std::uint8_t(bk >> 24);
            b.afunc = std::uint8_t(bk >> 32);
            b.asrc = std::uint8_t(bk >> 40);
            b.adst = std::uint8_t(bk >> 48);
            b.mask = std::uint8_t(bk >> 56);
            fp_msaa_ = SceGxmMultisampleMode(m);
            const std::uint64_t before = fpc_n_;
            fragment_program(*f, *v, b);   // the draw's path: the same key and map entry (DYN-3's twins too)
            (fpc_n_ != before ? made : known)++;
        }
        fp_msaa_ = keep;
        fpc_prewarming_ = false;
        std::printf("[b3gfx] FIRST-USE F5 fragment programs (B3VITA_FPROG_CACHE 1) at a loading screen (kind %u): %d made (%llu creates, %.1f ms), "
                    "%d made already, %d skipped (not loaded this run); %zu in the list; fragment USSE %u of %u KB, patcher buffer %u of %u KB\n",
                    kind, made, static_cast<unsigned long long>(fpc_n_ - n0), double(now_ns() - t0) / 1e6, known, skipped, fpc_lines_.size(),
                    unsigned(sceGxmShaderPatcherGetFragmentUsseMemAllocated(patcher_) >> 10), unsigned(pfusse_.size >> 10),
                    unsigned(sceGxmShaderPatcherGetBufferMemAllocated(patcher_) >> 10), unsigned(pbuf_.size >> 10));
        std::fflush(stdout);
    }
    // the span's creates (since the last loading screen) at a loading screen's start
    void fpc_span_line(unsigned kind) {
        if (fpc_span_n_)
            std::printf("[b3gfx] FIRST-USE fragment programs: %llu made at draws (%.1f ms on the render thread) since the last loading screen, "
                        "at a loading screen (kind %u); %zu in all, %llu creates since the start (%.1f ms)\n",
                        static_cast<unsigned long long>(fpc_span_n_), double(fpc_span_ns_) / 1e6, kind, fprogs_.size(),
                        static_cast<unsigned long long>(fpc_n_), double(fpc_ns_) / 1e6);
        fpc_span_n_ = fpc_span_ns_ = 0;
    }

    // ---- the mesh shaders' variants (mesh_v.cg / mesh_f.cg: the per-draw branches decided at compile time) ----
    struct Variant {
        Prog prog;
        SceGxmVertexProgram* vp = nullptr;
        bool ok = false;
        unsigned ub_bytes = 0;   // the default uniform buffer's bytes draw_item writes (16-aligned; 0: not measured)
        int ub_cont = -1;        // (camera variants): the camera's uniform buffer (container index); -1: none read
        unsigned ub_frame_bytes = 0;
        void* ub_frame = nullptr;   // this scene's camera buffer
        std::uint64_t ub_serial = 0;
    };
    // vertex: key = VV_MODEL * 4 + VV_MTYPE; fragment: key = FV_MODEL << 4 | ATEST 8 | FOG 4 | SHARP 2 | TEX 1.
    // Compiled on the worker thread (compile_worker); null until it is ready, or when it did not compile: the caller
    // takes the uber shaders meanwhile (the same picture).
    Variant* variant(bool vertex, int key) {
        // The map's node by key in a flat table once it exists (nodes never move): no tree walk a draw
        Variant** flat = vertex ? vflat_ : fflat_;
        const bool in = key >= 0 && key < (vertex ? 128 : 256);   // (the fragment keys to 0xFF: FOGALU's 0x80; vertex to 127)
        if (in && flat[key]) return flat[key]->ok ? flat[key] : nullptr;
        auto& m = vertex ? vvars_ : fvars_;
        auto it = m.find(key);
        if (it != m.end()) {
            if (in) flat[key] = &it->second;
            return it->second.ok ? &it->second : nullptr;
        }
        if (!worker_.joinable()) return nullptr;
        m[key];   // requested: not ok until adopt_compiled() registers it
        request(vertex, key);
        warm_note(vertex, key);   // compiled ahead from the next run on
        return nullptr;
    }
    // B3VITA_GPU_VTRIM (default 1; under B3VITA_GXM_FAST): track and sky vertex variants compiled with VV_TRIM (v_normal
    // and v_line not written: 64 -> 44 bytes of vertex output). Key 32 +; paired only with the fragment variants.
    bool vtrim_ = [] { const char* e = std::getenv("B3VITA_GPU_VTRIM"); return !(e && *e == '0'); }();
    bool vtrim_force_off_ = false;   // the self-test's reference / probe 4's window 24
    std::uint64_t vtrim_n_ = 0;
    static bool vtrim_key(int k) { return k >= 32 && k < 48 && ((k & 15) / 4 == 2 || ((k & 15) / 4 == 1 && k % 4 != 3)); }
    Variant* mesh_vv(int sx, int mt, bool* trimmed) {
        *trimmed = false;
        if (vtrim_ && fast_ && !vtrim_force_off_ && vtrim_key(32 + sx * 4 + mt))
            if (Variant* v = variant(true, 32 + sx * 4 + mt)) {
                *trimmed = true;
                return v;
            }
        return variant(true, sx * 4 + mt);
    }
    // The learned warm-up list, shadercache/variants.txt ("v <key>" / "f <key>"): a variant first asked for at run time is
    // added, and every listed one is requested at start (warm_load). B3VITA_GXM_WARM=0: no list.
    const bool warm_on_ = [] { const char* e = std::getenv("B3VITA_GXM_WARM"); return !(e && *e == '0'); }();
    bool warm_start_ = false;
    bool warm_allowed(bool vertex, int key) const {
        if (vertex && cp_key(key)) return cp_on_ && !cp_order_;   // (not in the order mode)
        if (vertex && cb_key(key)) return cb_on_;
        if (vertex && key >= kVfogCarV && key < kVfogCarV + 4) return vfog_;
        if (vertex && key >= kVfogV && key < kVfogCarV) return vfog_ && warm_allowed(true, key - kVfogV);
        if (vertex) {
            if (car_vv_key(key)) return carvv_;
            if (venv_vkey(key)) return cvenv_env_;   // CARVENV (b3gfx_gxm_gpu16.inc)
            if (sky_vkey(key)) return cvenv_env_ && (sh_bits_ & 2);   // SHCUT SKYND (b3gfx_gxm_gpu18.inc)
            if (inst_key(key)) return inst_on_ && (key < 96 || vtrim_);
            if (key >= 32 && key < 48) return vtrim_ && vtrim_key(key);
            return key == kCarUbV ? carub_ != 0 : key >= 0 && key < 32 && ((key & 16) == 0 || frameub_);
        }
        if (key & kMeshAt1) return (sh_bits_ & 8) && warm_allowed(false, key & ~kMeshAt1);   // SHCUT MESHAT1
        if (key & kMeshHv) return (hv_bits_env_ & 4) && warm_allowed(false, key & ~kMeshHv);   // HVARY (mesh)
        if (key == kCarUbF) return carub_ == 1;
        if (g2_punch_key(key)) return g2_punch_env_ > 0 || ab_is("PUNCH") || probe_lvl_ == 4;
        if (key == kCarOpqF) return caropq_;
        if (car_var_key(key))
            return carvar_ && (carshare_ || !(key & 64)) && (carfast_ || !(key & 128)) && (carfold_ || !((key - kCarVarF) & kCarFold)) &&
                   (vfog_ || !((key - kCarVarF) & kCarVfog)) && (g2_carmsk_ || !((key - kCarVarF) & kG2CarMsk)) &&
                   (hza_want_ || !((key - kCarVarF) & kCarHza)) &&   // CARHZA
                   ((hv_bits_env_ & 1) || !((key - kCarVarF) & kCarHv)) && ((hv_bits_env_ & 2) || !((key - kCarVarF) & kCarHvc)) &&
                   (nf_env_ || !((key - kCarVarF) & kCarNofade)) &&   // CARNOFADE
                   (cvenv_env_ || !((key - kCarVarF) & kCarVenv)) &&   // CARVENV
                   ((sh_bits_ & 1) || !((key - kCarVarF) & kCarTex1)) && ((sh_bits_ & 2) || !((key - kCarVarF) & kCarSkyNd)) &&   // SHCUT
                   ((sh_bits_ & 4) || !((key - kCarVarF) & (kCarKd | kCarKa)));
        if (key >= kVfogF && key < kVfogF + 128) return vfog_;
        return key >= 0 && key < 256 && (fogalu_ || !(key & 0x80));   // FOGALU's variants only with it
    }
    void warm_load() {
        if (!warm_on_) return;
        std::FILE* f = std::fopen((cache_dir() + "/variants.txt").c_str(), "r");
        if (!f) return;
        char kind = 0;
        int key = 0, n = 0;
        while (std::fscanf(f, " %c %d", &kind, &key) == 2) {
            const bool vertex = kind == 'v';
            if ((kind != 'v' && kind != 'f') || !warm_allowed(vertex, key)) continue;
            auto& m = vertex ? vvars_ : fvars_;
            if (m.count(key)) continue;
            request(vertex, key);
            ++n;
        }
        std::fclose(f);
        std::printf("[b3gfx] warm-up: %d more variants from the learned list\n", n);
    }
    void warm_note(bool vertex, int key) {
        const char* race_note = warm_start_ ? wpe_race_asked() : "";   // one asked for in a race is counted (it waits for the race's end)
        if (!warm_on_ || !warm_start_) return;
        std::printf("[b3gfx] warm-up: %s %d asked for at run time (added to the learned list)%s\n", vertex ? "vertex" : "fragment", key,
                    race_note);
        sceIoMkdir("ux0:data/burnout3", 0777);
        sceIoMkdir(cache_dir().c_str(), 0777);
        if (std::FILE* f = std::fopen((cache_dir() + "/variants.txt").c_str(), "a")) {
            std::fprintf(f, "%c %d\n", vertex ? 'v' : 'f', key);
            std::fclose(f);
        }
    }
    struct Job { bool vertex; int key; SceGxmProgram* prog; double ms; bool hit = false; bool race = false; };
#include "b3gfx_gxm_warm.inc"   // no shader compile in a race (the shipped list, the loading-screen hold, counters)
    void request(bool vertex, int key) {
        auto& m = vertex ? vvars_ : fvars_;
        m[key];
        ++wpe_pending_;
        {
            std::lock_guard<std::mutex> lk(cmu_);
            todo_.push_back({vertex, key, nullptr, 0.0});
        }
        ccv_.notify_one();
    }
    void compile_worker() {
        // B3VITA_GXM_COMPILE_CORE=<0..3> (default 3; refused: 2; -1: unpinned) at B3VITA_GXM_COMPILE_PRIO (default 191, the
        // lowest: idle time only; the uber shaders draw meanwhile)
        {
            int core = 3;
            if (const char* e = std::getenv("B3VITA_GXM_COMPILE_CORE"); e && *e) core = *e >= '0' && *e <= '3' ? *e - '0' : -1;
            if (core == 3 && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x00080000) < 0) core = 2;
            if (core >= 0 && core <= 2)
                sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, core == 0 ? SCE_KERNEL_CPU_MASK_USER_0
                                                                             : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                                                                                         : SCE_KERNEL_CPU_MASK_USER_2);
            int prio = 191;
            if (const char* e = std::getenv("B3VITA_GXM_COMPILE_PRIO"); e && *e) prio = std::atoi(e);
            if (core >= 0 && prio >= 64 && prio <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio);
            b3vita_thread_label("gfx_compile");
            wpe_worker_thid_ = sceKernelGetThreadId();   // (the loading-screen hold raises its priority)
            g_variant_thid.store(sceKernelGetThreadId(), std::memory_order_relaxed);   // (B3VITA_SHADER_FAILCACHE)
            if (failcache_on())
                std::printf("[b3gfx] BOOT-B (B3VITA_SHADER_FAILCACHE 1): a variant that failed to compile on 2 starts is not compiled again\n");
            wpe_worker_prio_ = sceKernelGetThreadCurrentPriority();
            std::printf("[b3gfx] shader compile worker: core %d, priority %d; shader cache %s\n", core,
                        sceKernelGetThreadCurrentPriority(), g_cache_on ? cache_dir().c_str() : "off (B3VITA_GXM_CACHE=0)");
            std::fflush(stdout);
        }
        for (;;) {
            Job j{};
            {
                std::unique_lock<std::mutex> lk(cmu_);
                // In a race (B3VITA_GXM_WARMUP) the queue waits for the race's end (the uber shaders draw meanwhile)
                ccv_.wait(lk, [this] { return stop_ || (!todo_.empty() && !wpe_defer()); });
                if (stop_) return;
                j = todo_.front();
                todo_.pop_front();
            }
            const std::uint64_t t0 = now_ns();
            const int hits0 = g_cache_hits.load();
            j.prog = compile_variant(j.vertex, j.key);
            j.ms = double(now_ns() - t0) / 1e6;
            j.hit = g_cache_hits.load() > hits0;   // (the worker alone compiles after init)
            j.race = wpe_race_.load();
            std::lock_guard<std::mutex> lk(cmu_);
            done_.push_back(j);
            --wpe_pending_;
        }
    }
    // the render thread, once a frame: the finished variants registered with the patcher (not thread-safe)
    void adopt_compiled() {
        wpe_frame();   // the loading screens / race state, the hold before a race
        adopt_done();
        // Once a loading screen, with the variant queue empty (every variant adopted)
        if (fpc_on_ && wpe_load_up_ && !fpc_done_up_ && wpe_pending_.load() == 0) {
            fpc_done_up_ = true;
            fpc_prewarm(wpe_load_kind_);
        }
        if (!wpe_load_up_) fpc_done_up_ = false;
    }
    void adopt_done() {
        std::vector<Job> got;
        {
            std::lock_guard<std::mutex> lk(cmu_);
            if (done_.empty()) return;
            got.swap(done_);
        }
        ++cs_epoch_;   // car_select's memo (variants became ready)
        std::vector<Job> carfix_failed;   // the car variants that failed in this batch
        for (const Job& j : got) {
            wpe_adopted(j);   // the warm-up counts
            Variant& v = (j.vertex ? vvars_ : fvars_)[j.key];
            v.prog.prog = j.prog;
            v.ok = j.prog && sceGxmShaderPatcherRegisterProgram(patcher_, j.prog, &v.prog.id) >= 0 &&
                   (!j.vertex || (v.vp = vertex_program(v.prog, false, inst_key(j.key >= kVfogV && j.key < kVfogCarV ? j.key - kVfogV : j.key))) != nullptr);
            const bool car = j.key == (j.vertex ? kCarUbV : kCarUbF);
            const bool car_opq = !j.vertex && (j.key == kCarOpqF || car_var_key(j.key));   // no uniform-buffer layout to adopt
            const bool skynd_v = j.vertex && sky_vkey(j.key);   // SKYND's vertex twin (key bit 0x10 is not VV_FRAME_UB there)
            const bool cbk = j.vertex && cb_key(j.key);   // CARBLK's twin (its own layout)
            if (v.ok && cbk) v.ok = cb_adopt(v, j.key);
            else if (v.ok && !car_opq && !(skynd_v && carfix_level() >= 2)) v.ok = car ? carub_adopt(v, j.vertex) : ub_adopt(v, j.vertex, j.key);
            if (!v.ok && (skynd_v || (car_opq && j.key != kCarOpqF))) carfix_failed.push_back(j);   // each failure's fallback, below
            if (v.ok) g15_label(j.prog, j.vertex, j.key);   // (B3VITA_GPU_TEXCENSUS)
            if (car_opq && j.key != kCarOpqF)
                std::printf("[b3gfx] variant car_f_%d (gpu8) %s (compiled in %.1f ms on the worker)%s\n", j.key, v.ok ? "ready" : "FAILED", j.ms,
                            carfix_level() >= 1 && carfix_key(j.key - kCarVarF) ? " (CARSHADER-FIX: k = mode.y)" : "");
            else if (car_opq) std::printf("[b3gfx] variant car_f_opq %s (compiled in %.1f ms on the worker)\n", v.ok ? "ready" : "FAILED", j.ms);
            else if (car) std::printf("[b3gfx] variant %s %s (compiled in %.1f ms on the worker)\n", j.vertex ? "car_v_ub" : "car_f_ub",
                                 v.ok ? "ready" : "FAILED", j.ms);
            else if (j.vertex && cp_key(j.key))
                std::printf("[b3gfx] variant car_v_pal%d (WP-I) %s (compiled in %.1f ms on the worker)\n", j.key - kCarPalV, v.ok ? "ready" : "FAILED", j.ms);
            else if (cbk)
                std::printf("[b3gfx] variant car_v_blk%x (RCPU-1 CARBLK) %s (compiled in %.1f ms on the worker)\n", unsigned(j.key - kCbKey), v.ok ? "ready" : "FAILED", j.ms);
            else if (j.vertex && venv_vkey(j.key))
                std::printf("[b3gfx] variant car_v_venv%d (GPU-16) %s (compiled in %.1f ms on the worker)\n", j.key - kVenvCarV, v.ok ? "ready" : "FAILED", j.ms);
            else if (skynd_v)
                std::printf("[b3gfx] variant car_v_skynd%d (GPU-18 SKYND) %s (compiled in %.1f ms on the worker)%s\n", j.key - kSkyNdV,
                            v.ok ? "ready" : "FAILED", j.ms, carfix_level() >= 2 ? " (CARSHADER-FIX 2: adopted without gxmub's check)" : "");
            else if (j.vertex && car_vv_key(j.key))
                std::printf("[b3gfx] variant car_v_%d (S84 A4) %s (compiled in %.1f ms on the worker)\n", j.key, v.ok ? "ready" : "FAILED", j.ms);
            else std::printf("[b3gfx] variant %s_%02x %s (compiled in %.1f ms on the worker)\n", j.vertex ? "mesh_v" : "mesh_f",
                             unsigned(j.key), v.ok ? "ready" : "FAILED", j.ms);
        }
        for (const Job& j : carfix_failed) carfix_failed_.insert(j.vertex ? -j.key : j.key);
        for (const Job& j : carfix_failed) carfix_fallback_log(j);
        std::printf("[b3gfx] shader cache: %d programs read, %d written so far\n", g_cache_hits.load(), g_cache_writes.load());
        std::fflush(stdout);
    }
    // ---- B3VITA_CARSHADER_FIX (see carfix_level) ----
    // the car_f variants whose folded k = 1.0 crashed the compiler: CAROPQ, CARK without As, CARVENV, env mode 1, fog
    static bool carfix_key(int k) {
        return (k & 1) && (k & kCarKd) && !(k & kCarKa) && (k & kCarVenv) && ((k >> 1) & 3) == 1 && (k & 32);
    }
    std::unordered_set<int> carfix_failed_;   // the failed car variants (fragment key; vertex: -key), render thread only
    const char* carfix_state(int key, bool vertex) {
        const auto& m = vertex ? vvars_ : fvars_;
        const auto it = m.find(key);
        if (it == m.end()) return "not requested";
        if (it->second.ok) return "ready";
        return carfix_failed_.count(vertex ? -key : key) ? "FAILED" : "pending";
    }
    // the variants car_select_fresh falls back to when this one is missing, in its order (hv_car / sh_car / cvenv_pick;
    // the HVARY / VFOG twins are tried first where those are on), each with its state now
    void carfix_fallback_log(const Job& j) {
        char b[192];
        if (j.vertex) {   // a SKYND vertex twin: cvenv_pick keeps the CV_VENV twin with the car_f twin without SKYND
            const int vk = j.key - kSkyNdV;
            std::printf("[b3gfx] CARSHADER: car_v_skynd%d failed; its car parts draw through car_v_venv%d (%s) with the car_f CF_VENV twin "
                        "without SKYND\n", vk, vk, carfix_state(kVenvCarV + vk, true));
            return;
        }
        std::string chain;
        const int k = j.key - kCarVarF;
        auto add = [&](int fk, const char* why) {
            std::snprintf(b, sizeof b, " -> car_f_%d (%s; %s)", fk, why, carfix_state(fk, false));
            chain += b;
        };
        const int g18 = k & kCarG18;
        if (g18) add(j.key - g18, "without GPU-18 SHCUT's bits");
        if (k & kCarVenv) {
            const int nv = k & ~(kCarVenv | kCarG18);
            const int again = g18 & ~kCarSkyNd;
            if (again) add(kCarVarF + (nv | again), "without CARVENV, SHCUT's bits again");
            add(kCarVarF + nv, "without CARVENV");
        }
        std::printf("[b3gfx] CARSHADER: car_f_%d failed%s; its parts draw through the first ready of%s -> the uber %s\n", j.key,
                    carfix_level() >= 1 && carfix_key(k) ? " WITH the fix" : "", chain.c_str(), k & 1 ? "car_f_opq (CAROPQ)" : "car_f.cg");
    }
    SceGxmProgram* compile_variant(bool vertex, int key) {
        if (!vertex && g2_punch_key(key)) return g2_punch_compile(key);   // (b3gfx_gxm_punch.inc)
        if (vertex && cb_key(key)) return cb_compile(key);   // (b3gfx_gxm_carblk.inc)
        if (vertex && cp_key(key)) {   // car_v.cg's palette twins (+ no gloss 1 | no zones 2 | VFOG 4)
            const int k = key - kCarPalV;
            const std::string src = std::string("#define CV_PAL 1\n") + (k & 4 ? "#define CV_VFOG 1\n" : "") + (k & 1 ? "#define CV_NOENH 1\n" : "") +
                                    (k & 2 ? "#define CV_NODEFORM 1\n" : "") + kCg_car_v;
            char nm[32];
            std::snprintf(nm, sizeof nm, "car_v_pal%d.cg", k);
            return compile(nm, src.c_str(), true);
        }
        if (vertex && key >= kVfogCarV && key < kVfogCarV + 4) {   // car_v.cg's VFOG twins (+ no gloss 1 | no zones 2)
            const int k = key - kVfogCarV;
            const std::string src = std::string("#define CV_VFOG 1\n") + (k & 1 ? "#define CV_NOENH 1\n" : "") + (k & 2 ? "#define CV_NODEFORM 1\n" : "") +
                                    kCg_car_v;
            char nm[32];
            std::snprintf(nm, sizeof nm, "car_v_vf%d.cg", k);
            return compile(nm, src.c_str(), true);
        }
        if (vertex && venv_vkey(key)) {   // car_v.cg's CV_VENV twins (+ no gloss 1 | no zones 2 | VFOG 4)
            const int k = key - kVenvCarV;
            const std::string src = std::string("#define CV_VENV 1\n") + (k & 4 ? "#define CV_VFOG 1\n" : "") + (k & 1 ? "#define CV_NOENH 1\n" : "") +
                                    (k & 2 ? "#define CV_NODEFORM 1\n" : "") + kCg_car_v;
            char nm[32];
            std::snprintf(nm, sizeof nm, "car_v_venv%d.cg", k);
            return compile(nm, src.c_str(), true);
        }
        if (vertex && sky_vkey(key)) {   // SKYND: CV_VENV's twins with the sky coordinates as plain float2 varyings
            const int k = key - kSkyNdV;
            const std::string src = std::string("#define CV_VENV 1\n#define CV_SKYND 1\n") + (k & 4 ? "#define CV_VFOG 1\n" : "") +
                                    (k & 1 ? "#define CV_NOENH 1\n" : "") + (k & 2 ? "#define CV_NODEFORM 1\n" : "") + kCg_car_v;
            char nm[32];
            std::snprintf(nm, sizeof nm, "car_v_skynd%d.cg", k);
            return compile(nm, src.c_str(), true);
        }
        const bool at1 = !vertex && (key & kMeshAt1);   // SHCUT MESHAT1: a mesh_f variant's FV_AT1 twin (b3gfx_gxm_gpu18.inc)
        if (at1) key &= ~kMeshAt1;
        const bool hvm = !vertex && (key & kMeshHv);   // HVARY: a mesh_f variant's FV_HV twin (b3gfx_gxm_gpu14.inc)
        if (hvm) key &= ~kMeshHv;
        const bool vf = key >= kVfogV && key < kVfogCarV;   // a mesh VFOG twin: the base key's source + VV_VFOG / FV_VFOG
        if (vf) key -= kVfogV;
        if (key == (vertex ? kCarUbV : kCarUbF)) {   // car_v.cg / car_f.cg with the car block in buffer 0
            const std::string src = std::string(vertex ? "#define CV_CAR_UB 1\n" : "#define CF_CAR_UB 1\n") + (vertex ? kCg_car_v : kCg_car_f);
            return compile(vertex ? "car_v_ub.cg" : "car_f_ub.cg", src.c_str(), vertex);
        }
        if (vertex && car_vv_key(key)) {   // car_v.cg without the gloss outputs (1) / the zone blend (2)
            const int k = key - kCarVV;
            const std::string src = std::string(k & 1 ? "#define CV_NOENH 1\n" : "") + (k & 2 ? "#define CV_NODEFORM 1\n" : "") + kCg_car_v;
            char nm[32];
            std::snprintf(nm, sizeof nm, "car_v_%d.cg", key);
            return compile(nm, src.c_str(), true);
        }
        char defs[256];
        if (vertex && inst_key(key)) {   // VV_INST, model / inst per instance (stream 1), trimmed (96 +) or not (68 +)
            const int k = key >= 96 ? key - 96 : key - 68;
            std::snprintf(defs, sizeof defs, "#define VV_MODEL %d\n#define VV_MTYPE %d\n%s#define VV_INST 1\n", k / 4, k % 4,
                          key >= 96 ? "#define VV_TRIM 1\n" : "");
        } else if (vertex) std::snprintf(defs, sizeof defs, "#define VV_MODEL %d\n#define VV_MTYPE %d\n%s%s", (key & 15) / 4, key % 4,
                                  key & 16 ? "#define VV_FRAME_UB 1\n" : "",   // key + 16, the camera in buffer 0
                                  key & 32 ? "#define VV_TRIM 1\n" : "");      // key + 32, v_normal / v_line not written
        else if (key == kCarOpqF) {   // car_f.cg unblended (B3VITA_GPU_CAROPQ)
            const std::string src = std::string("#define CF_OPAQUE 1\n") + kCg_car_f;
            return compile("car_f_opq.cg", src.c_str(), false);
        } else if (car_var_key(key)) {   // car_f.cg with its per-part branches decided (B3VITA_GPU_CARVAR)
            const int k = key - kCarVarF;
            char cd[384], nm[40];
            char md[64] = "";   // CF_MW (mode.w 0 / 1 / 2) and CF_SUN (to_sun.w) folded
            if (k & kCarFold) std::snprintf(md, sizeof md, "#define CF_MW %d\n#define CF_SUN %d\n", (k & 512) ? 2 : (k & 256) ? 1 : 0, (k >> 10) & 1);
            std::snprintf(cd, sizeof cd, "%s#define CF_VAR 1\n#define CF_ENV %d\n#define CF_ENH %d\n#define CF_GLASS %d\n#define CF_FOG %d\n%s%s%s%s",
                          k & 1 ? "#define CF_OPAQUE 1\n" : "", (k >> 1) & 3, (k >> 3) & 1, (k >> 4) & 1, (k >> 5) & 1,
                          k & 64 ? "#define CF_SHARE 1\n" : "", k & 128 ? "#define CF_FAST 1\n" : "", md,   // CF_FAST
                          k & kCarVfog ? "#define CF_VFOG 1\n" : "");   // VFOG
            std::snprintf(nm, sizeof nm, "car_f_%d.cg", key);
            std::string src = std::string(cd) + (k & kG2CarMsk ? "#define CF_MSKBR 1\n" : "") + (k & kCarHza ? "#define CF_HZA 1\n" : "") +
                                    (k & kCarHv ? "#define CF_HV 1\n" : "") + (k & kCarHvc ? "#define CF_HVC 1\n" : "") +   // HVARY
                                    (k & kCarNofade ? "#define CF_NOFADE 1\n" : "") +   // CARNOFADE
                                    (k & kCarVenv ? "#define CF_VENV 1\n" : "") +   // CARVENV
                                    (k & kCarTex1 ? "#define CF_TEX1 1\n" : "") + (k & kCarSkyNd ? "#define CF_SKYND 1\n" : "") +   // SHCUT
                                    (k & kCarKd ? (k & kCarKa ? "#define CF_KD 1\n#define CF_KA 1\n" : "#define CF_KD 1\n#define CF_KA 0\n") : "") +
                                    kCg_car_f;   // CARMSK (CARHZA)
            if (carfix_level() >= 1 && carfix_key(k)) {   // (B3VITA_CARSHADER_FIX): k = mode.y (1.0 exactly) for the folded 1.0
                static constexpr char kFrom[] = "    float k = 1.0;      // GPU-18";
                const std::size_t at = src.find(kFrom);
                if (at != std::string::npos) src.replace(at, sizeof kFrom - 1, "    float k = mode.y;      // GPU-18");
                std::printf("[b3gfx] CARSHADER-FIX (B3VITA_CARSHADER_FIX %d): car_f_%d: %s\n", carfix_level(), key,
                            at != std::string::npos ? "k = mode.y (CAROPQ's FIX 128 / 128 = 1.0 exactly) in place of the folded 1.0"
                                                    : "the CARK line was not found: the source as before");
                std::fflush(stdout);
            }
            return compile(nm, src.c_str(), false);
        } else std::snprintf(defs, sizeof defs, "#define FV_MODEL %d\n#define FV_ATEST %d\n#define FV_FOG %d\n#define FV_SHARP %d\n#define FV_TEX %d\n%s%s%s",
                             (key & 0x7F) >> 4, (key >> 3) & 1, (key >> 2) & 1, (key >> 1) & 1, key & 1,
                             atu_ && !frameub_ ? "#define FV_ATU 1\n" : "", half_ ? "#define FV_HALF 1\n" : "",
                             key & 0x80 ? "#define FV_FOGALU 1\n" : "");
        const std::string src = std::string(vf ? (vertex ? "#define VV_VFOG 1\n" : "#define FV_VFOG 1\n") : "") + (hvm ? "#define FV_HV 1\n" : "") +
                                (at1 ? "#define FV_AT1 1\n" : "") + defs + (vertex ? kCg_mesh_v : kCg_mesh_f);
        char name[40];
        std::snprintf(name, sizeof name, "%s_%s%s%s%02x.cg", vertex ? "mesh_v" : "mesh_f", at1 ? "a1" : "", hvm ? "hv" : "", vf ? "vf" : "", unsigned(key));
        return compile(name, src.c_str(), vertex);   // the worker alone compiles once init is done (compile's g_source)
    }
    std::map<int, Variant> vvars_, fvars_;
    Variant* vflat_[128] = {};
    Variant* fflat_[256] = {};
    bool fp_last_ok_ = false;
    std::uint64_t fp_last_key_ = 0;
    SceGxmFragmentProgram* fp_last_ = nullptr;
    std::thread worker_;
    std::mutex cmu_;
    std::condition_variable ccv_;
    std::deque<Job> todo_;
    std::vector<Job> done_;
    bool stop_ = false;
    // B3VITA_GXM_VARIANTS=0: the uber shaders only (much slower)
    const bool variants_ = [] { const char* e = std::getenv("B3VITA_GXM_VARIANTS"); return !(e && *e == '0'); }();

    // ---- The fog table (mesh_f.cg's variants): fog_amount for each CLUT index 0..255 from fog_max (z) and fog_sky (w) ----
    // The shader's own expressions evaluated once instead of per pixel. A ring of 4: a table the GPU may still read is
    // never rewritten (two frames in flight at most); a new one only when the two values change.
    const SceGxmTexture* fog_table(const float f[4]) {
        // B3VITA_FOG_OWN (default 1): the ring in a block of its own, never released; a ring from a released pool generation is
        // made again before any write (a stale ring in freed pool memory corrupted index buffers)
        if (fog_ring_ok_ && !fog_in_own_ && g_pool_stat.releases.load(std::memory_order_relaxed) != fog_gen_) {   // any setting
            fog_ring_ok_ = false;
            fog_have_ = false;
        }
        if (!fog_ring_ok_) {
            std::uint8_t* own = nullptr;
            if (fog_own_) {
                if (fog_blk_state_ == 0) {
                    fog_blk_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, SCE_GXM_MEMORY_ATTRIB_READ, fog_blk_) ? 1 : -1;
                    std::printf("[b3gfx] fog table ring (B3VITA_FOG_OWN 1): %s\n", fog_blk_state_ > 0 ? "own block" :
                                "no block: pool memory, made again after each pool release");
                }
                if (fog_blk_state_ > 0) own = static_cast<std::uint8_t*>(fog_blk_.base);
            }
            fog_in_own_ = own != nullptr;
            int k = 0;
            for (Tex& t : fog_ring_) {
                t.w = 256;
                t.h = 1;
                t.stride = 256;
                t.mem = own ? own + 1024 * k++ : static_cast<std::uint8_t*>(pool_.alloc(256 * 4, 128));
                if (!t.mem || sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_F32_R, 256, 1, 0) < 0) return nullptr;
                sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_POINT);
                sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_POINT);
                sceGxmTextureSetUAddrMode(&t.t, SCE_GXM_TEXTURE_ADDR_CLAMP);
                sceGxmTextureSetVAddrMode(&t.t, SCE_GXM_TEXTURE_ADDR_CLAMP);
            }
            fog_ring_ok_ = true;
            fog_gen_ = g_pool_stat.releases.load(std::memory_order_relaxed);
        }
        if (fog_have_ && f[2] == fog_last_[0] && f[3] == fog_last_[1]) return &fog_ring_[fog_slot_].t;
        fog_slot_ = (fog_slot_ + 1) % 4;
        float* out = reinterpret_cast<float*>(fog_ring_[fog_slot_].mem);
        for (int i = 0; i < 256; ++i) {
            float v;
            if (i == 0) v = f[3];
            else if (i < 12) v = f[2];
            else {
                float t = (1.4f / (0.4f + (float(i) - 12.0f) / 243.0f) - 1.0f) / 2.5f;
                t = t < 0.75f ? t * t * 1.3333334f : 1.0f - 4.0f * (1.0f - t) * (1.0f - t);
                v = t * f[2];
            }
            const float q = 0.5f + 128.0f * v;
            out[i] = std::clamp(q < 0.0f ? -std::floor(-q) : std::floor(q), 0.0f, 255.0f) / 128.0f;
        }
        fog_last_[0] = f[2];
        fog_last_[1] = f[3];
        fog_have_ = true;
        return &fog_ring_[fog_slot_].t;
    }
    Tex fog_ring_[4];
    unsigned fog_gen_ = 0;   // the pool generation (g_pool_stat.releases) the ring's pool memory came from
    // =0: the ring in pool memory, made again after each pool release
    const bool fog_own_ = [] { const char* e = std::getenv("B3VITA_FOG_OWN"); return !(e && *e == '0'); }();
    Block fog_blk_{};
    int fog_blk_state_ = 0;
    bool fog_in_own_ = false;
    bool fog_ring_ok_ = false, fog_have_ = false;
    int fog_slot_ = 0;
    float fog_last_[2] = {0, 0};
    const SceGxmTexture* fog_tab_ = nullptr;

    // ---- uniforms ----
    // A uniform's floats copied straight to its place in the reserved buffer where a probe proved it matches
    // sceGxmSetUniformDataF. B3VITA_GXM_FAST=0: always the library call.
    void set(void* buf, Prog& p, const char* name, const float* v, unsigned n) {
        if (!buf) return;
        Prog::Param* q = p.slot(name);
        if (!q->p) return;
        if (q->direct == -2 || q->direct_n != n) {
            q->direct = direct_offset(q->p, n);
            q->direct_n = n;
        }
        if (pre_arm_) pre_note(&p, fast_ ? q->direct : -1, v, n);   // the recorded draw's uniform writes
        if (q->direct >= 0 && fast_) std::memcpy(static_cast<float*>(buf) + q->direct, v, std::size_t(n) * 4);
        else sceGxmSetUniformDataF(buf, q->p, 0, n, v);
    }
    int direct_offset(const SceGxmProgramParameter* prm, unsigned n) {
        if (n == 0 || sceGxmProgramParameterGetCategory(prm) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM ||
            sceGxmProgramParameterGetType(prm) != SCE_GXM_PARAMETER_TYPE_F32)
            return -1;
        const unsigned at = sceGxmProgramParameterGetResourceIndex(prm);
        const std::size_t words = std::size_t(at) + n + 64;
        std::vector<float> lib(words, 0.0f), mine(words, 0.0f), probe(n);
        for (unsigned i = 0; i < n; ++i) probe[i] = 1.5f + float(i) * 3.25f;
        if (sceGxmSetUniformDataF(lib.data(), prm, 0, n, probe.data()) < 0) return -1;
        std::memcpy(mine.data() + at, probe.data(), std::size_t(n) * 4);
        const bool same = std::memcmp(lib.data(), mine.data(), words * 4) == 0;
        ++(same ? direct_yes_ : direct_no_);
        return same ? int(at) : -1;
    }
    unsigned direct_yes_ = 0, direct_no_ = 0;

    // The context's program / depth / cull state as last set this scene: a draw sets only what differs (GXM keeps it until
    // set again; forgotten at each sceGxmBeginScene). B3VITA_GXM_FAST=0: every call made.
    void state_forget() {
        cur_vp_ = nullptr;
        cur_fp_ = nullptr;
        cur_dfunc_ = cur_dwrite_ = cur_cull_ = -1;
        for (bool& b : bound_ok_) b = false;
        clip_ok_ = false;
        vu_ok_ = fu_ok_ = false;
        ub_bound_ = nullptr;
        cur_stream_ = nullptr;
        st_mode_ = -1;
        pre_scene();
        ++chs_scene_;              // no memo outlives a scene
    }
    // ---- Per-draw CPU in cmd_scene (B3VITA_GXM_B1, default 1; under B3VITA_GXM_FAST) ----------------------------------
    // (1) draw_car reuses the default uniform buffers when values and program equal the previous car part's; (2) the vertex
    // stream set only when it changes; (3) the car texture descriptor made once per texture (Tex::car_var). Exact.
    bool b1_ = [] { const char* e = std::getenv("B3VITA_GXM_B1"); return !(e && *e == '0'); }();
    struct B1Count {
        std::uint64_t vres = 0, fres = 0, vprog = 0, fprog = 0, tex = 0, stream = 0, stream_skip = 0, depth = 0, cull = 0, car_vreuse = 0,
                      car_freuse = 0, car = 0;
    } b1c_;
    const void* cur_stream_ = nullptr;
    std::uint64_t vtrim_last_ = 0, carvv_last_ = 0;
    void reserve_v(void** p) {
        if (pre_active_) pre_leave();
        sceGxmReserveVertexDefaultUniformBuffer(ctx_, p);
        ++b1c_.vres;
    }
    void reserve_f(void** p) {
        if (pre_active_) pre_leave();
        sceGxmReserveFragmentDefaultUniformBuffer(ctx_, p);
        ++b1c_.fres;
    }
    void set_stream(const void* p) {
        if (pre_active_) pre_leave();
        if (fast_ && b1_ && p == cur_stream_) {
            ++b1c_.stream_skip;
            return;
        }
        sceGxmSetVertexStream(ctx_, 0, p);
        ++b1c_.stream;
        cur_stream_ = p;
    }
    const SceGxmTexture& car_texture(TextureId id) {
        Tex& x = id < textures_.size() ? textures_[id] : white_;
        if (!(fast_ && b1_) || !x.car_made) {
            x.car_var = x.t;
            sceGxmTextureSetUAddrMode(&x.car_var, SCE_GXM_TEXTURE_ADDR_REPEAT);
            sceGxmTextureSetVAddrMode(&x.car_var, SCE_GXM_TEXTURE_ADDR_REPEAT);
            x.car_varn = x.car_var;
            sceGxmTextureSetMipFilter(&x.car_varn, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
            x.car_made = true;
        }
        if (mipnear_) {   // (B3VITA_GPU_MIPNEAREST)
            ++mipnear_n_;
            return x.car_varn;
        }
        return x.car_var;
    }
    // ---- Instanced runs (B3VITA_GXM_INST; default 1 in a native build, 0 in the exact one; exact) ----------------------
    // Neighbouring mesh draws that differ only in model matrix and instance colour (b3gfx/batch.h instance_mergeable) are
    // drawn as one sceGxmDrawInstanced through the variant's VV_INST twin, in order. B3VITA_GXM_INST_VERIFY (default 1):
    // the first frame with >= 8 instanced draws is checked offscreen both ways; any difference turns runs off.
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    static constexpr bool kInstDefault = true;
#else
    static constexpr bool kInstDefault = false;
#endif
    bool inst_on_ = [] { const char* e = std::getenv("B3VITA_GXM_INST"); return e && *e ? *e != '0' : kInstDefault; }();
    bool inst_force_off_ = false;   // the self-test's / the check's reference
    int inst_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_INST_VERIFY"); return e && *e == '0' ? 0 : 1; }();   // 1 to do, 2 done
    unsigned inst_verify_tries_ = 0;
    static constexpr unsigned kInstMax = 64;   // instances a draw at most
    // The VV_INST variants' keys: 68 + a mesh variant's key (0-11), 96 + a trimmed one's base key (4-6, 8-11: never kCarVV's
    // 97-99 or kCarUbV's 64)
    static bool inst_key(int k) { return (k >= 68 && k < 80) || (k >= 100 && k < 108); }
    static constexpr std::size_t kInstMaxIndices = std::size_t(1) << 18;   // indices a draw at most (all instances)
    std::vector<const DrawItem*> run_;
    std::uint64_t inst_draws_ = 0, inst_items_ = 0, inst_fallback_ = 0, inst_last_draws_ = 0, inst_last_items_ = 0, inst_last_fb_ = 0;
    unsigned inst_runs_ = 0, inst_bad_ = 0;
    static constexpr int kInstRing = 6;
    static constexpr unsigned kInstRingBytes = 128u * 1024u;
    Block inst_ring_;
    unsigned inst_used_[kInstRing] = {};
    std::uint64_t inst_frame_[kInstRing] = {~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull};
    int inst_ring_state_ = 0;   // 0 not made, 1 ok, -1 failed
    bool inst_live() const {
        return inst_on_ && !inst_force_off_ && fast_ && variants_ && ub_mode_ == 0 && !p4_filter_ && !p4_half_ && inst_ring_state_ >= 0;
    }
    // the scene's draws in their order: a draw that may join the pending run waits; anything else first draws the run
    void q_draw(const FrameParams& fp, const DrawItem& it, const float ld[3]) {
        WalkScope ws(this, kDspWQd);   // (B3VITA_GXM_DRAWPROF_SPLIT 3)
        if (vx_census_ && live_pass_) vx_count(it);   // (B3VITA_GPU_VCENSUS)
        if ((pc_cut_on_ || pc_census_) && pc_cut(fp, it)) return;   // (b3gfx_gxm_propcard.inc; options, not exact)
        if (cg_slot_ && cg_skip(it)) {   // (B3VITA_GPU_CRASHSPLIT: a measurement)
            if (cg_vonly_) cg_vonly_draw(fp, it, ld);   // (B3VITA_GPU_CRASHSPLIT_VONLY): its vertex work kept
            return;
        }
        uni_pf(it);   // the item two on prefetched
        if (it.shading == Shading::kCar && cp_path(it)) {   // an unblended car part waits in the car palette's queue
            if (!run_.empty()) q_flush(fp, ld);
            carq_.push_back(&it);
            return;
        }
        if (!carq_.empty()) cp_flush(fp, ld);
        if (!run_.empty() && (run_.size() >= kInstMax || (run_.size() + 1) * std::size_t(it.index_count) > kInstMaxIndices ||
                              !b3gfx::batch::instance_mergeable(*run_.front(), it)))
            q_flush(fp, ld);
        if (!inst_live() || !b3gfx::batch::instance_candidate(it)) {
            draw_item(fp, it, ld);
            return;
        }
        run_.push_back(&it);
    }
    void q_flush(const FrameParams& fp, const float ld[3]) {
        WalkScope ws(this, kDspWQf);
        if (!carq_.empty()) cp_flush(fp, ld);
        if (run_.empty()) return;
        if (run_.size() == 1) draw_item(fp, *run_.front(), ld);
        else draw_item(fp, *run_.front(), ld, run_.data(), unsigned(run_.size()));
        run_.clear();
    }
    // the instance records' memory: a ring of frames (a slot is reused kInstRing frames later, when the GPU is done with it)
    void* inst_alloc(unsigned bytes) {
        if (inst_ring_state_ == 0) {
            GpuTag gt_mem1_inst(kGpuTagInst);   // the census's tag
            inst_ring_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kInstRing * kInstRingBytes, SCE_GXM_MEMORY_ATTRIB_READ, inst_ring_) ? 1 : -1;
            std::printf("[b3gfx] WP4 instancing: instance records (%d x %u KB ring) %s\n", kInstRing, kInstRingBytes / 1024,
                        inst_ring_state_ > 0 ? "ready" : "NOT MADE (off)");
            std::fflush(stdout);
        }
        if (inst_ring_state_ < 0) return nullptr;
        const int s = int(frames_ % kInstRing);
        if (inst_frame_[s] != frames_) {
            ring_reuse(0, inst_frame_[s]);
            inst_frame_[s] = frames_;
            inst_used_[s] = 0;
        }
        if (bytes == 0 || inst_used_[s] + bytes > kInstRingBytes) return nullptr;
        void* p = static_cast<std::uint8_t*>(inst_ring_.base) + std::size_t(s) * kInstRingBytes + inst_used_[s];
        inst_used_[s] += align_up(bytes, 16);
        return p;
    }
    // The frame offscreen without the runs and with them, byte for byte (`used`: instances drawn through runs). Called before
    // the frame's live scenes, so the record slot is rewound for each pass.
    bool inst_compare(const FrameParams& fp, const Items& items, std::size_t* differ, std::uint64_t* used) {
        std::vector<std::uint8_t> s0, s1;
        const int slot = int(frames_ % kInstRing);
        auto rewind = [&] { if (inst_frame_[slot] == frames_) inst_used_[slot] = 0; };
        const bool keep = inst_force_off_;
        inst_force_off_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        inst_force_off_ = false;
        rewind();
        const std::uint64_t u0 = inst_items_;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        *used = inst_items_ - u0;
        rewind();
        inst_force_off_ = keep;
        *differ = 0;
        for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) *differ += s0[i] != s1[i];
        return c && d && s0.size() == s1.size();
    }
    // B3VITA_GXM_INST_VERIFY: the first frame with at least 8 instances drawn through runs, checked once
    void inst_verify(const FrameParams& fp, const Items& items) {
        std::size_t pairs = 0;
        for (std::size_t k = 1; k < items.size() && pairs < 8; ++k) pairs += b3gfx::batch::instance_mergeable(items[k - 1], items[k]);
        if (pairs < 8) return;
        std::size_t differ = 0;
        std::uint64_t used = 0;
        const bool ok = inst_compare(fp, items, &differ, &used);
        if (ok && used < 8) return;   // (the VV_INST variants still compiling: the runs drew draw by draw; a later frame)
        ++inst_verify_tries_;
        if (!ok && inst_verify_tries_ < 3) return;
        inst_verify_ = 2;
        if (!ok || differ) inst_on_ = false;
        std::printf("[b3gfx] WP4 instancing check (B3VITA_GXM_INST_VERIFY) frame %llu: %llu instances through runs: %s (%zu bytes differ)%s\n",
                    (unsigned long long)frames_, (unsigned long long)used, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ,
                    inst_on_ ? "" : ": instanced runs off");
        std::fflush(stdout);
    }
    void inst_line() {
        const double n = 300.0;
        const std::uint64_t d = inst_draws_ - inst_last_draws_, i = inst_items_ - inst_last_items_, f = inst_fallback_ - inst_last_fb_;
        std::printf("[b3gfx] WP4 instancing (B3VITA_GXM_INST %d) a frame: %.1f instanced draws of %.1f draws (-%.1f draws); %.1f runs drawn "
                    "draw by draw (variant not ready / refused / no record memory); check %s\n",
                    inst_on_ ? 1 : 0, double(d) / n, double(i) / n, double(i - d) / n, double(f) / n,
                    inst_verify_ == 2 ? "done" : inst_verify_ == 1 ? "pending" : "off");
        inst_last_draws_ = inst_draws_;
        inst_last_items_ = inst_items_;
        inst_last_fb_ = inst_fallback_;
    }
    void b1_line() {
        const double n = 300.0;
        std::printf("[b3gfx] S84 B1 (B3VITA_GXM_B1 %d) a frame: %.1f car parts; vertex uniform buffers %.1f (car parts reusing %.1f), fragment "
                    "%.1f (car %.1f); programs set %.1f vertex, %.1f fragment; textures bound %.1f; streams set %.1f (skipped %.1f); "
                    "depth %.1f, cull %.1f\n",
                    b1_ ? 1 : 0, double(b1c_.car) / n, double(b1c_.vres) / n, double(b1c_.car_vreuse) / n, double(b1c_.fres) / n,
                    double(b1c_.car_freuse) / n, double(b1c_.vprog) / n, double(b1c_.fprog) / n, double(b1c_.tex) / n, double(b1c_.stream) / n,
                    double(b1c_.stream_skip) / n, double(b1c_.depth) / n, double(b1c_.cull) / n);
        std::printf("[b3gfx] S84 A4: mesh draws through trimmed vertex variants (B3VITA_GPU_VTRIM %d) %.1f a frame; car parts through car_v "
                    "variants (B3VITA_GPU_CARVV %d) %.1f a frame\n",
                    vtrim_ ? 1 : 0, double(vtrim_n_ - vtrim_last_) / n, carvv_ ? 1 : 0, double(carvv_n_ - carvv_last_) / n);
        vtrim_last_ = vtrim_n_;
        carvv_last_ = carvv_n_;
        b1c_ = B1Count{};
    }
    void set_vp(SceGxmVertexProgram* p) {
        if (p == cur_vp_ && fast_) return;
        sceGxmSetVertexProgram(ctx_, p);
        ++b1c_.vprog;
        cur_stream_ = nullptr;
        vu_ok_ = false;   // a reserved buffer is reused only under the program it was written for
        ub_bound_ = nullptr;   // the camera buffer bound again under the new program
        cur_vp_ = p;
    }
    void set_fp(SceGxmFragmentProgram* p) {
        if (p == cur_fp_ && fast_) return;
        sceGxmSetFragmentProgram(ctx_, p);
        ++b1c_.fprog;
        fu_ok_ = false;
        cur_fp_ = p;
    }
    void set_depth(SceGxmDepthFunc f, SceGxmDepthWriteMode w) {
        if (int(f) != cur_dfunc_ || !fast_) { sceGxmSetFrontDepthFunc(ctx_, f); ++b1c_.depth; }
        if (int(w) != cur_dwrite_ || !fast_) { sceGxmSetFrontDepthWriteEnable(ctx_, w); ++b1c_.depth; }
        cur_dfunc_ = int(f);
        cur_dwrite_ = int(w);
    }
    void set_cull(SceGxmCullMode c) {
        if (int(c) == cur_cull_ && fast_) return;
        sceGxmSetCullMode(ctx_, c);
        ++b1c_.cull;
        cur_cull_ = int(c);
    }
    // The region clip as last set this scene (the 2D stage's scissors come in runs)
    void set_clip(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
        if (fast_ && clip_ok_ && clip_[0] == x0 && clip_[1] == y0 && clip_[2] == x1 && clip_[3] == y1) return;
        sceGxmSetRegionClip(ctx_, cg_slot_ ? cg_clip_mode() : SCE_GXM_REGION_CLIP_OUTSIDE, x0, y0, x1, y1);   // (CRASHSPLIT slot 24)
        clip_[0] = x0;
        clip_[1] = y0;
        clip_[2] = x1;
        clip_[3] = y1;
        clip_ok_ = true;
    }
    unsigned clip_[4] = {};
    bool clip_ok_ = false;
    // B3VITA_GXM_FAST=0: none of the fast paths (direct uniforms, this state cache, the sampler variants, phase buckets).
    // B3VITA_GXM_SELFTEST=<n> draws every n-th frame offscreen both ways and compares.
    bool fast_ = [] { const char* e = std::getenv("B3VITA_GXM_FAST"); return !(e && *e == '0'); }();
    // draw_item's default uniform values as last reserved and written (compared whole: zeroed padding)
    struct VUni {
        const void* prog = nullptr;
        float view_proj[16] = {}, model[16] = {}, eye[4] = {}, right[4] = {}, sun[4] = {}, shade[4] = {}, inst[4] = {}, flags[4] = {}, line[4] = {};
        float vfog[4] = {};   // the fog's z_scale, z_shift, fog_max, fog_sky (only mesh_v.cg's VV_VFOG twins read it)
    };
    struct FUni {
        const void* prog = nullptr;
        float tint[4] = {}, light[4] = {}, params[4] = {}, gs[4] = {}, fog[4] = {}, fogc[4] = {}, atst[4] = {};
    };
    VUni last_vu_;
    FUni last_fu_;
    int vu_ok_ = 0, fu_ok_ = 0;   // whose values the context's buffers hold: 1 draw_item's (last_vu_ / last_fu_), 2 draw_car's (last_cvu_ / last_cfu_), 0 none
    std::uint64_t ureused_v_ = 0, ureused_f_ = 0;   // draws that reused the buffers (statistics)
    const bool ureuse_ = [] { const char* e = std::getenv("B3VITA_GXM_UREUSE"); return !(e && *e == '0'); }();
    SceGxmVertexProgram* cur_vp_ = nullptr;
    SceGxmFragmentProgram* cur_fp_ = nullptr;
    int cur_dfunc_ = -1, cur_dwrite_ = -1, cur_cull_ = -1;
    // The texture unit read once per parameter (Prog::Param::res); a bind skipped when the unit already holds the same
    // 16-byte descriptor this scene (forgotten at each BeginScene)
    void bind_tex(Prog& p, const char* name, const SceGxmTexture& t) {
        const Prog::Param* q = p.slot(name);
        if (!q->p) return;
        if (g15_tex_) g15_bind(p, name);   // (B3VITA_GPU_TEXCENSUS)
        const unsigned unit = unsigned(q->res);
        if (fast_ && unit < kUnits && bound_ok_[unit] && std::memcmp(&bound_[unit], &t, sizeof t) == 0) return;
        sceGxmSetFragmentTexture(ctx_, unit, &t);
        ++b1c_.tex;
        if (unit < kUnits) {
            bound_[unit] = t;
            bound_ok_[unit] = true;
        }
    }
    static constexpr unsigned kUnits = 16;
    SceGxmTexture bound_[kUnits] = {};
    bool bound_ok_[kUnits] = {};

    void set_full_viewport() {
        sceGxmSetViewportEnable(ctx_, SCE_GXM_VIEWPORT_ENABLED);
        // NDC +y up (as SDL_GPU's), depth z in [0, 1] (reverse-Z: near 1)
        // B3VITA_GXM_PROBE mode 1: the scene's 3D into a quarter of the area (a measurement)
        const float q = probe_mode_ == 1 && in_scene_ ? 0.5f : probe_mode_ == 20 && in_scene_ ? 1.0f / 16.0f : 1.0f;   // 20 = 1/256 area
        sceGxmSetViewport(ctx_, cur_w_ * 0.5f * q, cur_w_ * 0.5f * q, cur_h_ * 0.5f * q, -cur_h_ * 0.5f * q, 0.0f, 1.0f);
        set_clip(0, 0, unsigned(cur_w_ - 1), unsigned(cur_h_ - 1));
        set_cull(SCE_GXM_CULL_NONE);
    }
    void clear(const float c[4], const BlendKey& b = BlendKey{}) {
        set_vp(clear_vp_);
        if (SceGxmFragmentProgram* f = fragment_program(clear_f_, clear_v_, b)) set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;   // another layout in the context's buffer
        set(fb, clear_f_, "colour", c, 4);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }
    // A full-screen pass with one vec4 uniform and at most one texture. depth true (specular only, B3VITA_GPU_SPEC_DEPTH):
    // the quad at z = 0 tested LESS, drawn only where stored depth is above 0; no depth write either way
    void fullscreen(Prog& f, const BlendKey& b, const char* uname, const float u[4], const SceGxmTexture* tex, bool depth) {
        SceGxmFragmentProgram* fp = fragment_program(f, fsq_v_, b);
        if (!fp) return;
        set_vp(fsq_vp_);
        set_fp(fp);
        set_depth(depth ? SCE_GXM_DEPTH_FUNC_LESS : SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        if (tex) bind_tex(f, "scene", *tex);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;   // another layout in the context's buffer
        set(fb, f, uname, u, 4);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }

    // A 3D item drawn in scene phase 0 (sky), 1 (opaque, alpha-tested, cars, lines), 3 (blended), 4 (effects) or 5 (after
    // the fog)
    static bool in_phase(const DrawItem& it, int phase) {
        if (it.overlay) return false;
        if (it.post_fog != (phase == 5)) return false;
        if (phase == 5) return true;
        if (it.effect != (phase == 4)) return false;
        const bool sky = it.shading == Shading::kSky, blended = it.blend == Blend::kAlpha && it.shading != Shading::kCar;
        if (phase < 4 && is_line(it)) return phase == 1;
        if (phase < 4 && (phase == 0 ? !sky : (sky || blended != (phase == 3)))) return false;
        return true;
    }
    std::vector<std::uint32_t> bucket_[7];
    std::uint64_t phase_checks_ = 0, phase_items_ = 0, phase_bad_ = 0;   // B3VITA_GXM_PHASE1_CHECK
    // The one phase of in_phase (0, 1, 3, 4 or 5) a non-2D item is in: post-fog 5, else an effect 4, else a line 1, else
    // the sky 0, blended 3, the rest 1 (in_phase's tests in its order)
    static int phase_of(const DrawItem& it) {
        if (it.post_fog) return 5;
        if (it.effect) return 4;
        if (is_line(it)) return 1;
        if (it.shading == Shading::kSky) return 0;
        return it.blend == Blend::kAlpha && it.shading != Shading::kCar ? 3 : 1;
    }
    static bool is_line(const DrawItem& it) {
        return it.shading == Shading::kTrack && it.track_type == 3 && !it.overlay && !it.effect && !it.post_fog;
    }
    static int effect_mode(std::uint8_t alpha) {
        const int b = (alpha >> 2) & 3, d = (alpha >> 6) & 3;
        if (d == 2) return 2;
        return b == 1 ? 0 : 1;
    }
    // b3gfx_sdl.cpp's pipelines as GXM blend keys
    static BlendKey item_blend(const DrawItem& it) {
        using F = SceGxmBlendFactor;
        if (it.overlay) {
            const int key = it.gs_alpha | (it.alpha_only ? 0x100 : 0) | (it.overlay_blend ? 0 : 0x200);
            const int a = key & 3, b = (key >> 2) & 3, c = (key >> 4) & 3, d = (key >> 6) & 3;
            const bool alpha_only = (key >> 8) & 1, no_blend = (key >> 9) & 1;
            const F cf = c == 1 ? SCE_GXM_BLEND_FACTOR_DST_ALPHA : SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            const F cf1 = c == 1 ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            SceGxmBlendFunc op = SCE_GXM_BLEND_FUNC_ADD;
            F src = cf, dst = cf1;
            if (no_blend || (a == 2 && b == 2 && d == 0)) { src = SCE_GXM_BLEND_FACTOR_ONE; dst = SCE_GXM_BLEND_FACTOR_ZERO; }
            else if (a == b) { src = d == 0 ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ZERO; dst = d == 1 ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ZERO; }
            else if (a == 0 && b == 1 && d == 1) { src = cf; dst = cf1; }
            else if (a == 0 && b == 2 && d == 1) { src = cf; dst = SCE_GXM_BLEND_FACTOR_ONE; }
            else if (a == 2 && b == 0 && d == 1) { src = cf; dst = SCE_GXM_BLEND_FACTOR_ONE; op = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT; }
            else if (a == 0 && b == 2 && d == 2) { src = cf; dst = SCE_GXM_BLEND_FACTOR_ZERO; }
            return blend(op, src, dst, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO,
                         alpha_only ? SCE_GXM_COLOR_MASK_A : (SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B));
        }
        if (it.effect) {
            const int m = effect_mode(it.gs_alpha);
            return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_SRC_ALPHA,
                         m == 0 ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : m == 1 ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ZERO,
                         SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE,
                         SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
        }
        if (is_line(it))
            return blend(SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE,
                         SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE);
        // SKY-AMASK (B3VITA_GXM_SKY_AMASK=1, kDefaults 1): the sky's blended component (the clouds) keeps the frame alpha, as the PS2's
        // FBMSK 0xFF000000 (b3asset build_sky_layer; b3gfx.h keeps_frame_alpha, whose field is unkept on the Vita). Writing the
        // clouds' alpha let the full-screen specular (Cd + Cs Ad) whiten the cloudy sky (Mountain Parkway: a white sky).
        static const bool sky_amask = [] { const char* e = std::getenv("B3VITA_GXM_SKY_AMASK"); return e && *e == '1'; }();
        if (it.blend == Blend::kAlpha && sky_amask && it.shading == Shading::kSky)
            return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                         SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE,
                         SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
        if (it.blend == Blend::kAlpha)
            return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                         SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO);
        return BlendKey{};
    }

#include "b3gfx_gxm_pre.inc"   // precomputed draws for the static mesh draws, DRAWPROF
#include "b3gfx_gxm_reproj.inc"   // the 60 mode's in-between frames reprojected (B3NATIVE_SIXTY_REPROJ)
#include "b3gfx_gxm_play4.inc"   // the dynamic buffers (B3VITA_GXM_DYNBUF), the zoom blurs (B3VITA_GXM_ZOOMBLUR)
#include "b3gfx_gxm_bloom.inc"   // the game's bloom (FX-1, B3VITA_GXM_BLOOM)
#include "b3gfx_gxm_sun.inc"     // the sun corona and lens flare (FX-1, B3VITA_GXM_SUN)
#include "b3gfx_gxm_mapblur.inc" // the World Tour map's zoom blur (FX-1, B3VITA_GXM_MAPBLUR)
#include "b3gfx_gxm_freeze60.inc"   // the long-frame line (B3VITA_LONGFRAME)
#include "b3gfx_gxm_hvrec.inc"      // the submitter's draw_frame, CPU against wall (B3VITA_GXM_HVSUB)
#include "b3gfx_gxm_rcpu.inc"       // uploads of the bytes already there skipped / counted (B3VITA_GXM_SAMEUP)
#include "b3gfx_gxm_longflip.inc"   // the long-flip line (B3VITA_LONGFLIP)
#include "b3gfx_gxm_playlog.inc"    // the owner play log (B3VITA_PLAYLOG)

    // ---- draws ----
    void depth_state(bool test, bool write) {
        set_depth(test ? SCE_GXM_DEPTH_FUNC_GREATER_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS,   // reverse-Z
                  write ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    }
    const SceGxmTexture& texture(TextureId id) const { return id < textures_.size() ? textures_[id].t : white_.t; }
    // (mipnear = B3VITA_GPU_MIPNEAREST: the same descriptor with MIP_FILTER_DISABLED, index + 8)
    const SceGxmTexture& sampled(Tex& x, bool point, bool clamp_u, bool clamp_v, bool fresh = false, bool mipnear = false) {
        const int k = (mipnear ? 8 : 0) | (point ? 4 : 0) | (clamp_u ? 2 : 0) | (clamp_v ? 1 : 0);
        if (fresh) x.var_made = std::uint16_t(x.var_made & ~(1u << k));   // B3VITA_GXM_FAST=0: made from the texture each draw
        if (!(x.var_made >> k & 1)) {
            SceGxmTexture t = x.t;
            sceGxmTextureSetMinFilter(&t, point ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&t, point ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(&t, clamp_u ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT);
            sceGxmTextureSetVAddrMode(&t, clamp_v ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT);
            if (mipnear) sceGxmTextureSetMipFilter(&t, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
            x.var[k] = t;
            x.var_made = std::uint16_t(x.var_made | (1u << k));
        }
        return x.var[k];
    }

    // `run` / `nrun` > 1: the run's draws (instance_mergeable with `it`, its head) as one instanced draw.
    // B3VITA_DRAW_CHECK (a diagnosis): bit 1 checks each mesh draw's indices against its vertex buffer and skips a bad draw;
    // bit 2 logs a crumb line every frame from B3VITA_DRAW_CRUMB_FROM on.
    static int draw_check_mode() {
        static const int m = [] { const char* e = std::getenv("B3VITA_DRAW_CHECK"); return e && *e ? std::atoi(e) : 0; }();
        return m;
    }
    // A fixed direct-mapped table outside the heap (an unordered_set grew the heap to its end; a collision is a check again)
    static std::uint64_t* dck_tab() { static std::uint64_t t[1u << 16]; return t; }
    std::uint64_t dck_checked_ = 0, dck_bad_ = 0, dck_frame_draws_ = 0, dck_frame_bad_ = 0, dck_frame_checked_ = 0;
    std::uint32_t dck_frame_maxcount_ = 0;
    unsigned dck_printed_ = 0;
    bool draw_check(const DrawItem& it, const Buf& vb, const Buf& ib) {
        ++dck_frame_draws_;
        dck_frame_maxcount_ = std::max(dck_frame_maxcount_, it.index_count);
        std::uint64_t k = 0xCBF29CE484222325ull;
        for (std::uint64_t x : {std::uint64_t(it.vertices), std::uint64_t(it.indices), vb.ver, ib.ver, std::uint64_t(vb.cap),
                                std::uint64_t(it.first_index), std::uint64_t(it.index_count)})
            k = (k ^ x) * 0x100000001B3ull;
        std::uint64_t& slot = dck_tab()[(k ^ (k >> 29)) & ((1u << 16) - 1u)];
        if (slot == k) return true;
        ++dck_checked_;
        ++dck_frame_checked_;
        const char* why = nullptr;
        std::uint32_t mx = 0;
        const std::size_t nv = vb.cap / sizeof(Vertex);
        if (!vb.mem || !ib.mem) why = "no memory";
        else if (it.texture != kNone && it.texture >= textures_.size()) why = "texture id";
        else {
            const std::uint32_t* ix = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
            for (std::uint32_t i = 0; i < it.index_count; ++i) mx = std::max(mx, ix[i]);
            if (std::size_t(mx) >= nv) why = "index past vertices";
        }
        if (!why) {
            slot = k;
            return true;
        }
        ++dck_bad_;
        ++dck_frame_bad_;
        if (dck_printed_ < 40) {
            ++dck_printed_;
            std::printf("[b3gfx] DRAW-CHECK bad (%s): frame %llu vb %u (%zu vertices, %zu B, ver %llu, dyn %d) ib %u (%zu B, ver %llu) "
                        "first %u count %u max index %u shading %d texture %u blend %d overlay %d post_fog %d\n",
                        why, static_cast<unsigned long long>(frames_), unsigned(it.vertices), nv, vb.cap,
                        static_cast<unsigned long long>(vb.ver), vb.dyn ? 1 : 0, unsigned(it.indices), ib.cap,
                        static_cast<unsigned long long>(ib.ver), it.first_index, it.index_count, mx, int(it.shading),
                        unsigned(it.texture), int(it.blend), it.overlay ? 1 : 0, it.post_fog ? 1 : 0);
            std::fflush(stdout);
        }
        return false;
    }
    // B3VITA_CANARY=1 (a detector): each frame one 64 KB chunk of a static buffer is hashed round robin; a hash change at the
    // same buffer version and pool generation means someone else wrote it. The table is fixed (outside the heap).
    struct CanEnt { std::uint32_t id, chunk, gen; std::uint64_t ver, hash; };
    static CanEnt* can_tab() { static CanEnt t[1u << 14]; return t; }
    std::size_t can_id_ = 0, can_off_ = 0;
    std::uint64_t can_checked_ = 0, can_bad_ = 0;
    void canary_frame() {
        static const bool on = [] { const char* e = std::getenv("B3VITA_CANARY"); return e && *e == '1'; }();
        if (!on || buffers_.empty()) return;
        constexpr std::size_t kChunk = 64u * 1024u;
        for (std::size_t tries = 0; tries < buffers_.size(); ++tries) {
            if (can_id_ >= buffers_.size()) { can_id_ = 0; can_off_ = 0; }
            const Buf& b = buffers_[can_id_];
            if (b.dyn || !b.mem || can_off_ >= b.cap) { ++can_id_; can_off_ = 0; continue; }
            const std::size_t n = std::min(kChunk, b.cap - can_off_);
            const std::uint64_t* w = reinterpret_cast<const std::uint64_t*>(static_cast<const std::uint8_t*>(b.mem) + can_off_);
            std::uint64_t h = 0xCBF29CE484222325ull;
            for (std::size_t i = 0; i < n / 8; ++i) h = (h ^ w[i]) * 0x100000001B3ull;
            const std::uint32_t chunk = std::uint32_t(can_off_ / kChunk), gen = g_pool_stat.releases.load(std::memory_order_relaxed);
            CanEnt& e = can_tab()[(std::uint32_t(can_id_) * 2654435761u ^ chunk * 40503u) & ((1u << 14) - 1u)];
            ++can_checked_;
            if (e.id == std::uint32_t(can_id_) && e.chunk == chunk && e.gen == gen && e.ver == b.ver && e.hash != h) {
                ++can_bad_;
                if (can_bad_ <= 40)
                    std::printf("[b3gfx] CANARY bad: frame %llu buffer %u (%zu B at %p, ver %llu) chunk at +%zu changed with no write "
                                "(pool generation %u; checked %llu)\n", static_cast<unsigned long long>(frames_), unsigned(can_id_), b.cap,
                                b.mem, static_cast<unsigned long long>(b.ver), can_off_, gen, static_cast<unsigned long long>(can_checked_));
            }
            e = CanEnt{std::uint32_t(can_id_), chunk, gen, b.ver, h};
            can_off_ += kChunk;
            return;
        }
    }
    // B3VITA_POOL_STALE=1 (a detector): each frame the pool pointers kept in members must lie in a live pool block; one that
    // does not names released memory the GPU would read
    std::uint64_t ps_bad_ = 0;
    void pool_stale_frame() {
        static const bool on = [] { const char* e = std::getenv("B3VITA_POOL_STALE"); return e && *e == '1'; }();
        if (!on) return;
        auto chk = [this](const void* p, const char* what, int k) {
            if (!p || pool_.where_of(p) != 0) return;
            if (++ps_bad_ <= 40) {
                std::printf("[b3gfx] POOL-STALE: frame %llu %s [%d] at %p is in no live pool block (pool generation %u, %zu KB in blocks)\n",
                            static_cast<unsigned long long>(frames_), what, k, p, g_pool_stat.releases.load(std::memory_order_relaxed),
                            pool_.bytes() >> 10);
                std::fflush(stdout);
            }
        };
        chk(bo_grid_, "BLURONE grid", 0);
        for (int k = 0; k < kBoRing; ++k) chk(bo_idx_[k], "BLURONE index ring", k);
        for (int k = 0; k < kBoRing; ++k) chk(br_idx_[k], "BLURRING index ring", k);
        for (int k = 0; k < 4; ++k) chk(hza_[k].t.mem, "CARHZA env copy", k);
        if (fog_ring_ok_ && !fog_in_own_)
            for (int k = 0; k < 4; ++k) chk(fog_ring_[k].mem, "fog ring", k);
        for (std::size_t k = 0; k < zc_scratch_.size(); ++k) chk(zc_scratch_[k].first, "FE-8 scratch", int(k));
        chk(corners_, "fixed corners", 0);
    }
    void draw_check_frame() {   // once a frame (present)
        canary_frame();
        pool_stale_frame();
        if (!(draw_check_mode() & 2)) return;
        static const unsigned long long from = [] { const char* e = std::getenv("B3VITA_DRAW_CRUMB_FROM"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();
        if (frames_ >= from)
            std::printf("[b3gfx] crumb f=%llu d=%llu ck=%llu bad=%llu maxc=%u tot=%llu/%llu rel=%u\n", static_cast<unsigned long long>(frames_),
                        static_cast<unsigned long long>(dck_frame_draws_), static_cast<unsigned long long>(dck_frame_checked_),
                        static_cast<unsigned long long>(dck_frame_bad_), dck_frame_maxcount_, static_cast<unsigned long long>(dck_checked_),
                        static_cast<unsigned long long>(dck_bad_), g_pool_stat.releases.load(std::memory_order_relaxed));
        dck_frame_draws_ = dck_frame_bad_ = dck_frame_checked_ = 0;
        dck_frame_maxcount_ = 0;
    }
    void draw_item(const FrameParams& fp, const DrawItem& it, const float ld[3], const DrawItem* const* run = nullptr, unsigned nrun = 0) {
        b3rmark::M rm_di(b3rmark::kDiEntry);
        if (!it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return;
        if ((draw_check_mode() & 1) && !draw_check(it, vb, ib)) return;   // B3VITA_DRAW_CHECK
        if (p4_filter_ && live_pass_ && !it.overlay && p4_skip(it)) return;   // probe 4 (a measurement)
        if (p4_half_ && live_pass_ && !it.overlay && it.index_count >= 6) {   // probe 4 window 16: the first half of the triangles
            DrawItem h = it;
            h.index_count = it.index_count / 6 * 3;
            p4_half_ = false;
            draw_item(fp, h, ld);
            p4_half_ = true;
            return;
        }
        rm_di.to(b3rmark::kDiPre);
        // B3VITA_TEXWATCH=<id>,...: for draws of those texture ids, what the backend has for them (every 120th frame, at most
        // 12 draws a frame)
        static const std::vector<unsigned> texwatch = [] {
            std::vector<unsigned> v;
            if (const char* e = std::getenv("B3VITA_TEXWATCH"))
                for (const char* q = e; *q;) {
                    char* end = nullptr;
                    const unsigned long x = std::strtoul(q, &end, 10);
                    if (end == q) break;
                    v.push_back(unsigned(x));
                    q = *end == ',' ? end + 1 : end;
                }
            return v;
        }();
        if (!texwatch.empty() && frames_ % 120 == 0 && std::find(texwatch.begin(), texwatch.end(), unsigned(it.texture)) != texwatch.end()) {
            static std::uint64_t tw_frame = ~0ull;
            static int tw_n = 0;
            if (tw_frame != frames_) { tw_frame = frames_; tw_n = 0; }
            if (tw_n++ < 12) {
                const bool have = it.texture < textures_.size();
                const Tex* t = have ? &textures_[it.texture] : nullptr;
                std::printf("[b3gfx] CMVIS texwatch frame %llu: tex %u of %zu %s %dx%d pal %d swz %d amin %u given %u mem %p ref %d; textured %d shading %d "
                            "track_type %d flags? gs_test 0x%X blend %d fix %.2f inst %.1f,%.1f,%.1f,%.1f tint %.2f,%.2f,%.2f,%.2f lighting %.2f "
                            "overlay %d effect %d uv_scroll %.3f; %u idx from %u vb %u ib %u nrun %u\n",
                            (unsigned long long)frames_, unsigned(it.texture), textures_.size(), have ? "ok" : "OUT OF RANGE (white)", t ? t->w : 0,
                            t ? t->h : 0, t ? int(t->pal) : 0, t ? int(t->swz) : 0, t ? unsigned(t->amin) : 0u, t ? unsigned(t->given) : 0u,
                            t ? static_cast<const void*>(t->mem) : nullptr, t && t->ref ? 1 : 0, int(it.textured), int(it.shading), it.track_type,
                            unsigned(it.gs_test), int(it.blend), it.blend_fix, it.instance[0], it.instance[1], it.instance[2], it.instance[3],
                            it.tint[0], it.tint[1], it.tint[2], it.tint[3], it.lighting, int(it.overlay), int(it.effect), it.uv_scroll,
                            unsigned(it.index_count), unsigned(it.first_index), unsigned(it.vertices), unsigned(it.indices), nrun);
            }
        }
        if (it.shading == Shading::kPopcornGpu && pg_draw(fp, it, ld, vb, ib)) return;   // (b3gfx_gxm_popgpu.inc)
        PreScope pre_scope(*this, it, nrun);
        const std::uint64_t dsel = dsfine_ ? dsp_t() : 0;   // the selection's start (the record test included)
        if (pre_draw(fp, it, ld, vb, ib, nrun)) return;   // (b3gfx_gxm_pre.inc)
        rm_di.to(b3rmark::kDiSelect);
        if (it.shading == Shading::kCar) {
            dsel_t_ = dsel;   // (car_emit ends the part's selection)
            draw_car(fp, it, vb, ib);
            dsel_t_ = 0;
            return;
        }
        // The world's mesh draws with the camera buffer (and, live, replayed from the last scene's records)
        const bool ub_try = ub_mode_ && !it.overlay && fast_ && variants_ && ub_arena_ok();
        if (ub_try && rec_valid_ && ub_replay(fp, it, vb, ib)) return;
        const bool game = it.shading != Shading::kSimple;
        const bool line = is_line(it);
        // the fragment stage's uniforms (they decide the variant below)
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], game ? it.blend_fix : it.tint[3]};
        const float light[4] = {ld[0], ld[1], ld[2], 0};
        const float params[4] = {it.blend == Blend::kAlphaTest ? it.alpha_ref : 0.0f, it.lighting, it.blend == Blend::kAlpha ? 1.0f : 0.0f,
                                 line ? 4.0f : float(int(it.shading))};
        const float gs[4] = {float(it.gs_test), it.textured ? 1.0f : 0.0f, it.blend == Blend::kAlpha || it.effect ? 1.0f : 0.0f,
                             it.overlay && it.sharp_alpha ? it.sharp_level : 0.0f};
        const float fogc[4] = {fp.fog_colour[0], fp.fog_colour[1], fp.fog_colour[2], it.post_fog || it.overlay ? 0.0f : fp.fog_colour[3]};
        // the texture with the draw's sampling (the PC's samplers)
        // (probe mode 3, a measurement: the 3D's textures all the 1 x 1 white one)
        Tex& tx = (probe_mode_ == 3 && !it.overlay) || (probe3_ == 2 && it.overlay) ? white_   // (probe 3 window 2: the 2D's)
                                                                                   : (it.texture < textures_.size() ? textures_[it.texture] : white_);
        float atst[4] = {0, 0, 0, 0};   // (B3VITA_GPU_ATU): the track model's alpha test as an interval
        Variant* vv = nullptr;
        Variant* fv = nullptr;
        Variant* vub = nullptr;
        bool vtrimmed = false;
        int vkey_full = 0;
        bool at_kept = false;   // the draw keeps its alpha test (discard)
        g2_e_ref_ = -1;         // PUNCH 3 (g2_e_plain)
        vfog_draw_ = false;   // (set by the selection below)
        if (variants_) {
            // mesh_v.cg VV_MODEL / VV_MTYPE: as the shader reads shade.x / shade.y
            const int sx = std::clamp(int(it.shading), 0, 2);
            const int mt = sx == 1 && it.track_type >= 1 && it.track_type <= 3 ? int(it.track_type) : 0;
            vub = ub_try ? variant(true, 16 + sx * 4 + mt) : nullptr;   // the camera-buffer variant
            vv = vub ? vub : mesh_vv(sx, mt, &vtrimmed);   // the trimmed variant where it applies
            // mesh_f.cg FV_*: as the shader reads params.w, the TEST_1 bits, fog_colour.a, gs.w, gs.y (bits the model
            // does not read are 0: fewer programs)
            const int model = int(params[3]);
            const unsigned test = unsigned(gs[0]);
            bool atest = model == 0 ? params[0] > 0.0f
                       : model <= 2 ? (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1
                       : false;
            const bool tex_read = (model == 1 || model == 2) && gs[1] > 0.5f;
            last_box_ = false;
            if (atest && g2_pass_ == 2 && g2_m3_ && g2_e_plain(it, run, nrun)) atest = false;   // PUNCH 3: E without its discard
            else if (atest && p4_nodiscard_ && live_pass_ && !it.overlay) atest = false;   // probe 4 window 26 (a measurement)
            else if (atest && ats_nodisc_) atest = false;   // this part's triangles all pass (B3VITA_GPU_ATSPLIT bit 1)
            else if (atest && aopq_ && fast_ &&
                     (rd_scope_ ? rd_atest(it, model, test, tex_read, tx, tint, params)   // the late alpha-test answer (B3VITA_GXM_REC_DEDUP)
                                : atest_passes(it, model, test, tex_read, tx, tint, params))) {
                atest = false;
                ++aopq_n_;
                aopq2_n_ += last_box_;
            } else if (atest && fxnd_ok(it, model, test)) atest = false;   // (B3VITA_GPU_FXNODISC): a = 0 is a no-op here
            else if (atest) ++atest_n_;
            if (atest && model != 0) atest_range(test, atst);
            sh_at1_set(atest, model, atst);   // SHCUT MESHAT1 (b3gfx_gxm_gpu18.inc)
            at_kept = atest;   // probe 4 window 27
            // (probe mode 2, a measurement: the 3D without its fog)
            bool fog = model != 0 && model != 2 && fogc[3] > 0.5f && !(probe_mode_ == 2 && !it.overlay);
            if (fog && !line) {   // fog proved 0 over the whole draw (every member of an instanced run): no fog
                ++fogd_n_;
                bool z = fog_proved(fp, it);
                for (unsigned k = 1; z && k < nrun; ++k) z = fog_proved(fp, *run[k]);
                if (z) {
                    fog = false;
                    ++fogz_n_;
                }
            }
            const bool sharp = (model == 1 || model == 2) && gs[3] > 0.0f;
            const bool tex = (model == 1 || model == 2) && gs[1] > 0.5f;
            const int fkey = (model << 4) | (atest ? 8 : 0) | (fog ? 4 : 0) | (sharp ? 2 : 0) | (tex ? 1 : 0);
            bool vfd = false;
            if (fog && model == 1 && vv && vv != vub && vfog_live()) {   // per-vertex fog (60 mode): both programs' twins
                Variant* f2 = hv_mesh(kVfogF + fkey, model);   // (its FV_HV twin when HVARY is on)
                Variant* v2 = variant(true, kVfogV + (vtrimmed ? 32 : 0) + sx * 4 + mt);
                if (f2 && v2) {
                    fv = f2;
                    vv = v2;
                    vfd = true;
                    ++vfog_n_;
                }
            }
            const bool falu = fog && !vfd && fogalu_ && !fogalu_force_off_;
            if (!vfd) fv = hv_mesh(fkey | (falu ? 0x80 : 0), model);   // (its FV_HV twin when HVARY is on)
            fogalu_n_ += falu && fv;
            if (!vv || !fv) vv = fv = nullptr;   // a variant that did not compile: the uber shaders
            if (fog && !falu && !vfd && !fog_tab_) vv = fv = nullptr;   // no fog table (its memory): the uber shaders
            vfog_draw_ = vfd && vv && fv;
            if (vub && vv == vub && !ub_frame_ready(*vub, fp)) {   // no camera buffer (arena full): the usual variant
                vv = mesh_vv(sx, mt, &vtrimmed);
                if (!vv) vv = fv = nullptr;
            }
            if (!vv) vtrimmed = false;
            vkey_full = sx * 4 + mt;
        }
        if (g2_pass_ == 1 && !g2_punch_swap(it, fv, vv, vtrimmed, atst, run, nrun)) return;   // the punch pre-pass (b3gfx_gxm_punch.inc)
        BlendKey ibk = g2_pass_ == 1 ? g2_bk() : probe3_ == 5 && it.overlay ? BlendKey{} : item_blend(it);   // (probe 3 window 5)
        if (rl5_line_ && g2_pass_ != 1) rl5_line_key(it, ibk);   // (B3VITA_GPU_LINE_RGB)
        if (vv && fv && !hv_mesh_pair(fv, vv->prog, ibk)) {   // HVARY: refused with this vertex program and the plain one not ready
            vv = fv = nullptr;
            vtrimmed = false;
            vfog_draw_ = false;
        }
        if (vtrimmed && !fragment_program(fv->prog, vv->prog, ibk)) {   // the patcher refused the pairing: untrimmed from now on
            std::printf("[b3gfx] S84 A4: a mesh_f variant with mesh_v_%02x refused by the patcher: mesh vertex trim off\n", unsigned(32 + vkey_full));
            vtrim_ = false;
            vv = variant(true, vfog_draw_ ? kVfogV + vkey_full : vkey_full);   // (the untrimmed VFOG twin)
            if (!vv) vv = fv = nullptr;
        }
        if (vtrimmed && vv && vv != vub) ++vtrim_n_;
        // B3VITA_GXM_INST: a run of `nrun` draws as one instanced draw through the chosen variant's VV_INST twin; not compiled,
        // refused by the patcher or no record memory: each drawn on its own
        Variant* vinst = nullptr;
        b3gfx::batch::InstanceRecord* recs = nullptr;
        if (nrun > 1) {
            if (vv && fv && vv != vub) vinst = variant(true, (vfog_draw_ ? kVfogV : 0) + (vtrimmed ? 96 : 68) + vkey_full);
            if (vinst && !fragment_program(fv->prog, vinst->prog, ibk)) vinst = nullptr;
            if (vinst) recs = static_cast<b3gfx::batch::InstanceRecord*>(inst_alloc(nrun * unsigned(sizeof(b3gfx::batch::InstanceRecord))));
            if (!recs) {
                ++inst_fallback_;
                for (unsigned k = 0; k < nrun; ++k) draw_item(fp, *run[k], ld);
                return;
            }
            for (unsigned k = 0; k < nrun; ++k) b3gfx::batch::instance_record(*run[k], recs[k]);
        }
        Prog& vprog = vinst ? vinst->prog : vv ? vv->prog : mesh_v_;
        Prog& fprog = fv ? fv->prog : mesh_f_;
        SceGxmFragmentProgram* f = fragment_program(fprog, vprog, ibk);
        if (!f) return;
        rm_di.to(b3rmark::kDiState);
        std::uint64_t dsp = dsel ? dsp_add(kDspSel, dsel) : dsp_t();   // DRAWPROF's split (the selection ends here)
        set_vp(vinst ? vinst->vp : vv ? vv->vp : mesh_vp_);
        set_fp(f);
        dsp = dsp_fine(kDspProg, dsp);
        if (it.overlay) depth_state(it.overlay_ztest, it.overlay_ztest && it.overlay_zwrite);
        else if (it.effect || line) depth_state(true, false);
        else depth_state(true, it.post_fog ? true : it.blend != Blend::kAlpha);
        if (g2_pass_ == 2) set_depth(SCE_GXM_DEPTH_FUNC_EQUAL, SCE_GXM_DEPTH_WRITE_DISABLED);   // the punch E pass
        if (g2_st_scene_) g2_stencil_draw(it, run, nrun);   // PUNCH 3 exact: P's id / E's test (others: off)
        // track materials without flag 0x20 cull back faces (CCW front, NDC +y up: clockwise on the y-down screen)
        set_cull(game && it.cull && !it.overlay && !it.effect && !line ? SCE_GXM_CULL_CW : SCE_GXM_CULL_NONE);
        dsp = dsp_fine(kDspDepth, dsp);
        // (the four setters on a copy of the texture's descriptor, done once per texture and sampling)
        const bool point = it.overlay && it.point_sample;
        const bool clamp_u = it.overlay ? !it.repeat_u : ((it.effect || it.shading == Shading::kTrack) && it.clamp_uv);   // (FLAGUV: track flags)
        const bool clamp_v = it.overlay ? !it.repeat_v : ((it.effect || it.shading == Shading::kTrack) && it.clamp_uv);
        const bool mipn = mipnear_ && !it.overlay;
        mipnear_n_ += mipn;
        bind_tex(fprog, "tex", sampled(p4_atwhite_ && at_kept && live_pass_ && !it.overlay ? white_ : tx, point, clamp_u, clamp_v, !fast_, mipn));
        if (fv && fog_tab_) bind_tex(fprog, "fogtab", *fog_tab_);   // the variants with fog (the others have no such sampler)
        static const float* const ident = [] { static float m[16]; mat4_identity(m); return m; }();   // made once
        // B3VITA_GXM_UREUSE (default 1): a draw whose default uniform values and programs equal the previous draw_item's in this
        // scene reserves no new buffer (GXM draws with the last one reserved)
        rm_di.to(b3rmark::kDiUni);
        dsp = dsp_add(kDspState, dsp);
        VUni u;
        u.prog = vinst ? vinst->vp : vv ? vv->vp : mesh_vp_;
        std::memcpy(u.view_proj, it.overlay ? ident : fp.view_proj, sizeof u.view_proj);
        std::memcpy(u.model, it.model, sizeof u.model);
        u.eye[0] = fp.eye[0]; u.eye[1] = fp.eye[1]; u.eye[2] = fp.eye[2];
        u.right[0] = fp.right[0]; u.right[1] = fp.right[1]; u.right[2] = fp.right[2];
        u.sun[0] = fp.to_sun[0]; u.sun[1] = fp.to_sun[1]; u.sun[2] = fp.to_sun[2];
        u.shade[0] = float(int(it.shading)); u.shade[1] = float(it.track_type); u.shade[2] = it.track_param[0]; u.shade[3] = it.track_param[1];
        std::memcpy(u.inst, it.instance, sizeof u.inst);
        u.flags[0] = fp.no_specular ? 1.0f : 0.0f; u.flags[1] = it.uv_scroll;
        u.line[0] = float(cur_w_); u.line[1] = float(cur_h_); u.line[2] = line_width_; u.line[3] = fp.line_far;
        if (vfog_draw_) std::memcpy(u.vfog, fp.fog, sizeof u.vfog);
        if (vub && vv == vub && fv && ub_bind(*vv, fp)) {   // the draw's own values into arena blocks (the camera's: ub_bind)
            rm_di.to(b3rmark::kDiUb);
            ub_draw(fp, it, *vv, *fv, f, u, tint, light, params, gs, fogc, point, clamp_u, clamp_v, vb, ib);
            return;
        }
        dsp = dsp_fine(kDspVVals, dsp);
        if (!(ureuse_ && fast_ && vu_ok_ == 1 && std::memcmp(&u, &last_vu_, sizeof u) == 0)) {
            void* vu = nullptr;
            reserve_v(&vu);
            dsp = dsp_fine(kDspVRes, dsp);
            if (!uni_put(vu, vprog, kUniMeshV, u.view_proj, vfog_draw_ ? 1 : 0)) {   // the program's image (b3gfx_gxm_uni.inc)
                set(vu, vprog, "view_proj", u.view_proj, 16);
                set(vu, vprog, "model", u.model, 16);
                set(vu, vprog, "eye", u.eye, 4);
                set(vu, vprog, "right", u.right, 4);
                set(vu, vprog, "sun", u.sun, 4);
                set(vu, vprog, "shade", u.shade, 4);
                set(vu, vprog, "inst", u.inst, 4);
                set(vu, vprog, "flags", u.flags, 4);
                set(vu, vprog, "line", u.line, 4);
                if (vfog_draw_) set(vu, vprog, "vfog", u.vfog, 4);
            }
            last_vu_ = u;
            vu_ok_ = 1;
            dsp = dsp_fine(kDspVWrite, dsp);
        } else ++ureused_v_;
        FUni g;
        g.prog = f;
        std::memcpy(g.tint, tint, sizeof g.tint);
        std::memcpy(g.light, light, sizeof g.light);
        std::memcpy(g.params, params, sizeof g.params);
        std::memcpy(g.gs, gs, sizeof g.gs);
        std::memcpy(g.fog, fp.fog, sizeof g.fog);
        std::memcpy(g.fogc, fogc, sizeof g.fogc);
        std::memcpy(g.atst, atst, sizeof g.atst);
        if (!(ureuse_ && fast_ && fu_ok_ == 1 && std::memcmp(&g, &last_fu_, sizeof g) == 0)) {
            void* fu = nullptr;
            reserve_f(&fu);
            dsp = dsp_fine(kDspFRes, dsp);
            if (!uni_put(fu, fprog, kUniMeshF, g.tint, 0)) {
                set(fu, fprog, "tint", g.tint, 4);
                set(fu, fprog, "light_dir", g.light, 4);
                set(fu, fprog, "params", g.params, 4);
                set(fu, fprog, "gs", g.gs, 4);
                set(fu, fprog, "fog", g.fog, 4);
                set(fu, fprog, "fog_colour", g.fogc, 4);
                set(fu, fprog, "atst", g.atst, 4);   // (only the FV_ATU test variants have it)
            }
            last_fu_ = g;
            fu_ok_ = 1;
        } else ++ureused_f_;
        pre_capture(fp, it, vb, ib, u, g, vprog, fprog, f, recs != nullptr);   // an armed draw recorded
        if (rr_rec_) rr_rec_mesh(it, u, g, vprog, fprog, recs, nrun);   // the tick frame's draw recorded
        rm_di.to(b3rmark::kDiDraw);
        dsp = dsp_add(kDspUni, dsp);
        set_stream(vb.mem);
        dsp = dsp_fine(kDspStream, dsp);
        ++stats_.draws;
        ++draws_;
        if (recs) {   // instance k reads indices [first, first + count) again (the index stream wraps every `count`)
            sceGxmSetVertexStream(ctx_, 1, recs);
            tris_ += it.index_count / 3 * nrun;
            ++inst_draws_;
            inst_items_ += nrun;
            sceGxmDrawInstanced(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32,
                                static_cast<const std::uint32_t*>(ib.mem) + it.first_index, it.index_count * nrun, it.index_count);
            dsp_add(kDspDraw, dsp);
            return;
        }
        if (ats_idx_) {   // one part of the draw's split (its own index array)
            tris_ += ats_cnt_ / 3;
            sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, ats_idx_, ats_cnt_);
            dsp_add(kDspDraw, dsp);
            return;
        }
        tris_ += it.index_count / 3;
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        dsp_add(kDspDraw, dsp);
    }
    // ---- B3VITA_GXM_DRAWPROF_SPLIT (a measurement): in DRAWPROF's timed frames ----------------------------------------
    // 1: draw_item's / draw_car's state calls, uniform blocks and the GXM draw call timed apart (~0.7 us a clock call).
    // 2: also the fine phases of a mesh draw and a car part, and each live scene pass's walk / begin / loops / end.
    const bool dsplit_ = [] { const char* e = std::getenv("B3VITA_GXM_DRAWPROF_SPLIT"); return e && (*e == '1' || *e == '2' || *e == '3'); }();
    const bool dsfine_ = [] { const char* e = std::getenv("B3VITA_GXM_DRAWPROF_SPLIT"); return e && (*e == '2' || *e == '3'); }();
    // 3: also the walk outside the draws split (q_draw / q_flush, the late alpha test, mid-scene flushes, rd_pf)
    const bool dswalk_ = [] { const char* e = std::getenv("B3VITA_GXM_DRAWPROF_SPLIT"); return e && *e == '3'; }();
    std::uint64_t prof_sum_us_ = 0;   // PreScope's timed us so far
    int walk_depth_ = 0;
    struct WalkScope {   // an outermost walk part's own time (its draws taken out)
        GxmDevice* d;
        int k;
        std::uint64_t t0 = 0, ps0 = 0;
        WalkScope(GxmDevice* dev, int kind) : d(dev), k(kind) {
            if (!d->dswalk_ || d->walk_depth_++ != 0 || !d->dsp_pass_on()) return;
            ps0 = d->prof_sum_us_;
            t0 = std::uint64_t(sceKernelGetProcessTimeWide());
        }
        ~WalkScope() {
            if (d->dswalk_) --d->walk_depth_;
            if (!t0) return;
            const std::uint64_t all = std::uint64_t(sceKernelGetProcessTimeWide()) - t0, in = d->prof_sum_us_ - ps0;
            d->dsp_us_[k] += all > in ? all - in : 0;
            ++d->dsp_n_[k];
        }
    };
    enum {
        kDspState = 0, kDspUni, kDspDraw, kDspCarState, kDspCarUni, kDspCarDraw,
        kDspFirstFine,   // the fine phases from here
        kDspSel = kDspFirstFine, kDspProg, kDspDepth, kDspVVals, kDspVRes, kDspVWrite, kDspFRes, kDspStream,
        kDspCSel, kDspCProg, kDspCDepth, kDspCVals, kDspCVRes, kDspCVWrite, kDspCFCmp, kDspCFRes, kDspCStream,
        kDspPWalk, kDspPBegin, kDspPLoop, kDspPEnd, kDspCpGather,
        kDspWQd, kDspWQf, kDspWDisc, kDspWMsf, kDspWPf,   // the walk outside the draws, by part (B3VITA_GXM_DRAWPROF_SPLIT=3)
        kDspN
    };
    std::uint64_t dsp_us_[kDspN] = {}, dsp_n_[kDspN] = {};
    std::uint64_t dsp_t() const {   // (also the draw bench's split pass)
        return (dsplit_ && prof_frame_ && prof_depth_ > 0) || (dbench_split_ && prof_depth_ > 0) ? std::uint64_t(sceKernelGetProcessTimeWide()) : 0;
    }
    std::uint64_t dsp_add(int k, std::uint64_t t0) {
        if (!t0) return 0;
        const std::uint64_t t = sceKernelGetProcessTimeWide();
        dsp_us_[k] += t - t0;
        ++dsp_n_[k];
        return t;
    }
    // A fine phase's end (SPLIT=2; otherwise the time stays in the coarse bucket)
    std::uint64_t dsp_fine(int k, std::uint64_t t0) { return dsfine_ ? dsp_add(k, t0) : t0; }
    // A live pass in a DRAWPROF frame (decided before the pass's first draw)
    bool dsp_pass_on() const {
        return dsfine_ && live_pass_ && prof_every_ > 0 && frames_ % std::uint64_t(prof_every_) == std::uint64_t(prof_every_ / 2);
    }
    std::uint64_t dsp_pass_t() const { return dsp_pass_on() ? std::uint64_t(sceKernelGetProcessTimeWide()) : 0; }
    std::uint64_t dsel_t_ = 0;   // draw_item's entry time, handed to car_emit (a car part's selection)
    void dsp_line(std::uint64_t frames) {
        if (!dsplit_ || !frames) return;
        static const char* const kName[kDspN] = {
            "state", "uniforms", "draw call", "car state", "car uniforms", "car draw call",
            "select", "programs", "depth / cull / stencil", "vertex values", "vertex compare + reserve", "vertex write",
            "fragment values + compare + reserve", "stream",
            "car select", "car programs", "car depth / cull", "car values", "car vertex reserve", "car vertex write", "car fragment compare",
            "car fragment reserve", "car stream",
            "pass walk", "pass begin", "pass phase loops", "pass end", "car order gather",
            "walk: q_draw own", "walk: q_flush own", "walk: alpha-late tests", "walk: mid-scene flushes", "walk: rd_pf"};
        char buf[2048];
        auto put = [&](int k0, int k1) {
            int at = 0;
            for (int k = k0; k < k1 && at < int(sizeof buf) - 128; ++k)
                if (dsp_n_[k])
                    at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " %s %.1f a frame x %.2f us = %.2f ms;", kName[k],
                                        double(dsp_n_[k]) / double(frames), double(dsp_us_[k]) / double(dsp_n_[k]),
                                        double(dsp_us_[k]) / double(frames) / 1000.0);
            if (!at) buf[0] = 0;
        };
        put(0, kDspFirstFine);
        std::printf("[b3gfx] WP-H draw split (B3VITA_GXM_DRAWPROF_SPLIT, %llu frames; a clock call ~%.2f us in each):%s\n",
                    (unsigned long long)frames, prof_clock_us_ < 0 ? 0.0 : prof_clock_us_, buf);
        if (dsfine_) {
            put(kDspFirstFine, kDspN);
            double drawn = 0;   // the timed draws (every class), us
            for (int i = 0; i < kProfClasses; ++i) drawn += double(prof_us_[i][0] + prof_us_[i][1]);
            const double loops = double(dsp_us_[kDspPLoop]), gather = double(dsp_us_[kDspCpGather]);
            std::printf("[b3gfx] CPU-60 fine split (B3VITA_GXM_DRAWPROF_SPLIT 2; WP-H's buckets above hold the rest: state = textures, "
                        "uniforms = the fragment write, draw call = sceGxmDraw; car state = car_bind, car uniforms = the fragment write, car "
                        "draw call = sceGxmDraw):%s walk outside the draws (phase loops %.2f - draws %.2f - gather %.2f) = %.2f ms a frame\n",
                        buf, loops / double(frames) / 1000.0, drawn / double(frames) / 1000.0, gather / double(frames) / 1000.0,
                        (loops - drawn - gather) / double(frames) / 1000.0);
        }
        std::memset(dsp_us_, 0, sizeof dsp_us_);
        std::memset(dsp_n_, 0, sizeof dsp_n_);
    }

    // draw_car's choice of programs and state (car_select), its counters (car_count) and its uniform values (car_values),
    // apart so the car palette (b3gfx_gxm_carpal.inc) groups parts by the same decisions
    struct CarVU;
    struct CarFU;
    struct CarSel {
        const CarParams* c = nullptr;
        Variant* cvf = nullptr;            // car_v.cg's VFOG twin (with a CF_VFOG fragment)
        Variant* cvv = nullptr;            // the vertex variant (trimmed / VFOG), nullptr: car_v_
        Prog* cfp = nullptr;               // the fragment program
        SceGxmFragmentProgram* f = nullptr;
        BlendKey cb{};
        bool opq_drawn = false, use_var = false, var_fog = false, env = false;
        bool hza = false;                  // the CF_HZA variant (the env sky's copy with the horizon alpha)
        bool venv = false;                 // CARVENV: the CF_VENV / CV_VENV twins (to_sun in deform.yzw)
        bool skynd = false;                // SKYND: the CF_SKYND / CV_SKYND twins (the sky bound with one level)
        bool z0 = false;                   // CARZ0: listed with zones, drawn without the zone blend (every influence 0)
        int env_mode = 0;
        int vform = 0;                     // the palette variant's form (1 no gloss outputs | 2 no zones | 4 VFOG)
        std::uint8_t cnt = 0;              // the counters to bump when drawn (car_count)
    };
    enum : std::uint8_t { kCcCaras = 1, kCcFogd = 2, kCcFogz = 4, kCcVfog = 8, kCcVar = 16, kCcFold = 32, kCcVv = 64 };
    void car_count(const CarSel& s) {
        if (s.cnt & kCcCaras) ++caras_n_;
        if (s.cnt & kCcFogd) ++fogd_car_n_;
        if (s.cnt & kCcFogz) ++fogz_car_n_;
        if (s.cnt & kCcVfog) ++vfog_car_n_;
        if (s.cnt & kCcVar) ++carvar_n_;
        if (s.cnt & 128) ++g2_carmsk_n_;   // CARMSK
        if (s.cnt & kCcFold) ++carfold_n_;
        ++car_n_;
        ++b1c_.car;
        if (s.opq_drawn) ++caropq_n_;
        if (s.cnt & kCcVv) ++carvv_n_;
    }
    // false: no fragment program (the part is not drawn)
    bool car_select(const FrameParams& fp, const DrawItem& it, CarSel& s) {
        hza_part_ = carhza_ && hza_ready(fp, it.car());   // this part may take CF_HZA (the env copy ready); cs_key's bit 20
        if (cz0_on_) cz0_select(it);   // CARZ0: cz0_part_ (cs_key's bit 7 with it)
        CsKey ck;   // the memo (b3gfx_gxm_carpal.inc)
        const bool memo = cs_key(fp, it.car(), ck);
        if (memo && hvm_mode_) {   // B3VITA_GXM_HV_MEMO: the same keys and epochs, 4 ways a set (b3gfx_gxm_carpal.inc)
            const unsigned set = cs_slot(ck);
            unsigned w = 0;
            if (hvm_find(ck, set, w)) {
                const CarSel& ms = hvm_sel_[set][w];
                const bool mok = hvm_set_[set].ok[w];
                if (hvm_mode_ < 2 && !check_due(cs_check_, 0)) {
                    ++cs_hit_;
                    s = ms;
                    s.c = &it.car();
                    s.z0 = cz0_on_ && cz0_part_ && it.car().zones > 0;   // (as the direct memo's hit)
                    return mok;
                }
                const bool ok = car_select_fresh(fp, it, s);   // (HV_MEMO 2: every hit, every frame)
                ++cs_checked_;
                if (ok != mok || !cs_same(s, ms)) {
                    std::printf("[b3gfx] WP-I car_select memo frame %llu: a memoised choice DIFFERS from car_select's (HV-REC M1, 4 ways): the memo off\n",
                                (unsigned long long)frames_);
                    std::fflush(stdout);
                    cs_on_ = false;
                }
                return ok;
            }
            const bool ok = car_select_fresh(fp, it, s);
            ++cs_miss_;
            hvm_put(ck, set, ok, s);
            return ok;
        }
        CsMemo* m = memo ? &cs_tab_[cs_slot(ck)] : nullptr;
        if (m && m->epoch == cs_epoch_ && m->k == ck) {
            if (!check_due(cs_check_, 0)) {   // (B3VITA_CHECK_STAGGER)
                ++cs_hit_;
                s = m->s;
                s.c = &it.car();
                s.z0 = cz0_on_ && cz0_part_ && it.car().zones > 0;   // CARZ0 (the key's bit 7 holds zones <= 0 or z0)
                return m->ok;
            }
            const bool ok = car_select_fresh(fp, it, s);
            ++cs_checked_;
            if (ok != m->ok || !cs_same(s, m->s)) {
                std::printf("[b3gfx] WP-I car_select memo frame %llu: a memoised choice DIFFERS from car_select's: the memo off\n",
                            (unsigned long long)frames_);
                std::fflush(stdout);
                cs_on_ = false;
            }
            return ok;
        }
        const bool ok = car_select_fresh(fp, it, s);
        if (m) {
            ++cs_miss_;
            if (m->epoch == cs_epoch_) ++hvm_evict_;   // the reference's split (the slot held another key)
            else ++hvm_cold_;
            m->k = ck;
            m->epoch = cs_epoch_;
            m->ok = ok;
            m->s = s;
        }
        return ok;
    }
    bool car_select_fresh(const FrameParams& fp, const DrawItem& it, CarSel& s) {
      for (;;) {
        s = CarSel{};
        // car.frag's fold of both GS passes: X + (1 - alpha) Cd; frame alpha := 0
        const CarParams& c = it.car();
        s.c = &c;
        const int czones = cz0_on_ && cz0_part_ ? 0 : c.zones;   // CARZ0: the zones the part is drawn with
        // (B3VITA_GPU_CAROPQ): keep = 0 for every pixel: the unblended variant (the same bytes)
        bool opq = caropq_ && fast_ && !c.alpha_as && c.fix == 128.0f && c.fade == 1.0f;
        if (!opq && caropq_ && fast_ && c.alpha_as && c.fade == 1.0f && car_as_opaque(it, c)) {   // CARAS
            opq = true;
            s.cnt |= kCcCaras;
        }
        Variant* cv = nullptr;
        Variant* cvf = nullptr;   // car_v.cg's VFOG twin with a CF_VFOG fragment
        Variant* venv_vv = nullptr;   // CARVENV: car_v.cg's CV_VENV twin (b3gfx_gxm_gpu16.inc)
        bool var_fog = false;
        const int env_mode = p4_car_noenv_ && live_pass_ ? 0 : c.env_mode;   // probe 4 window 19: no env pass
        sh_ka_ = c.alpha_as;   // CARK: mode.x (car_values: c.alpha_as ? 1 : 0)
        bool enh = true;   // (the uber car_f.cg may read v_nrm / v_view)
        if (carvar_ && fast_ && !carvar_force_off_) {   // the part's branches as car_f.cg takes them from its uniforms
            const int envk = env_mode < 1 ? 0 : env_mode == 1 ? 1 : 2;   // mode.z > 0.5 / < 1.5 (a whole number)
            enh = c.reflect > 0.0f && envk == 1 && c.env_colour[0] > 100.0f;
            const bool glass = !c.alpha_as && c.fix / 128.0f < 0.99f;
            var_fog = fp.fog_colour[3] > 0.5f;
            if (var_fog) {   // fog proved 0 over the part
                s.cnt |= kCcFogd;
                if (car_fog_proved(fp, it, c)) {
                    var_fog = false;
                    s.cnt |= kCcFogz;
                }
            }
            // B3VITA_GPU_CARFOLD: mode.w (the env sky: none / display / frame units) and to_sun.w (the sun blob) in the key too
            // where env_sky is read
            int fold = 0;
            if (carfold_ && !carfold_force_off_ && envk) {
                const float mw = c.env_texture < textures_.size() ? (c.env_frame_units ? 2.0f : 1.0f) : 0.0f;   // g.mode[3]
                fold = kCarFold | (mw > 0.5f ? 256 : 0) | (mw > 1.5f ? 512 : 0) | (fp.sun_colour[3] > 0.5f ? 1024 : 0);
            }
            const int ck = (opq ? 1 : 0) | envk << 1 | (enh ? 8 : 0) | (glass ? 16 : 0) | (var_fog ? 32 : 0) | (carshare_ && envk ? 64 : 0) |
                           (carfast_ && !carfast_force_off_ && envk ? 128 : 0) | fold | (g2_carmsk_live() && envk ? kG2CarMsk : 0) |
                           (nf_part(c, opq) ? kCarNofade : 0);   // CARNOFADE (b3gfx_gxm_gpu14.inc)
            // B3VITA_GPU_CARHZA: the gloss's horizon term from the sky fetch's alpha; its variant not ready: the plain form
            const bool hza = hza_part_ && enh && (ck & 64) && (fold & (256 | 512));
            if (envk && cvenv_on()) cv = cvenv_pick(fp, ck, enh, hza, var_fog, czones, venv_vv, cvf, s);   // CARVENV
            if (!cv && var_fog && vfog_live() && !vfog_car_off_) {   // per-vertex fog (60 mode); not ready: the table form
                cvf = variant(true, kVfogCarV + ((!enh ? 1 : 0) | (czones <= 0 ? 2 : 0)));
                if (cvf && hza && (cv = hv_car(kCarVarF + (ck | kCarVfog | kCarHza)))) s.hza = true;
                if (!cv) cv = cvf ? hv_car(kCarVarF + (ck | kCarVfog)) : nullptr;
                if (!cv) cvf = nullptr;
                else s.cnt |= kCcVfog;
            }
            if (!cv && (!var_fog || fog_tab_) && hza && (cv = hv_car(kCarVarF + (ck | kCarHza)))) s.hza = true;
            if (!cv && (!var_fog || fog_tab_)) cv = hv_car(kCarVarF + ck);   // (HVARY: hv_car)
            if (cv) s.cnt |= kCcVar;
            if (cv && (ck & kCarNofade)) nf_count();   // CARNOFADE
            if (cv && (ck & kG2CarMsk)) s.cnt |= 128;   // CARMSK (b3gfx_gxm_punch.inc)
            if (fold && cv) s.cnt |= kCcFold;
        }
        const bool use_var = cv != nullptr;
        if (!cv && opq) cv = variant(false, kCarOpqF);
        const bool opq_drawn = cv && (!use_var || opq);
        Prog& cfp = cv ? cv->prog : car_f_;
        const BlendKey cb = opq_drawn ? BlendKey{}
                                      : blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                              SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ZERO);
        // B3VITA_GPU_CARVV: car_v.cg without v_nrm / v_view when the fragment variant lacks the enhanced gloss, and without the
        // zone blend for a part drawn without deformation (zones <= 0)
        const int vk = (use_var && !enh ? 1 : 0) | (czones <= 0 ? 2 : 0);
        Variant* cvv = cvf ? cvf : venv_vv ? venv_vv : carvv_ && fast_ && !carvv_force_off_ && vk ? variant(true, kCarVV + vk) : nullptr;
        SceGxmFragmentProgram* f = fragment_program(cfp, cvv ? cvv->prog : car_v_, cb);
        if (!f && venv_vv) {   // CARVENV: the patcher refused the twins' pairing: off for the run
            cvenv_refuse();
            continue;
        }
        if (!f && cvf) {   // the patcher refused the pairing: car VFOG off from now on
            std::printf("[b3gfx] WP-B O6: a car VFOG pairing refused by the patcher: car per-vertex fog off\n");
            vfog_car_off_ = true;
            continue;
        }
        if (!f && cvv) {   // the patcher refused the pairing: the full car_v.cg from now on
            if (!carvv_refused_) std::printf("[b3gfx] S84 A4: car_f with car_v_%d refused by the patcher: car vertex variants off\n", kCarVV + vk);
            carvv_refused_ = true;
            carvv_ = false;
            cvv = nullptr;
            f = fragment_program(cfp, car_v_, cb);
        }
        if (cvv) s.cnt |= kCcVv;
        s.cvf = cvf;
        s.cvv = cvv;
        s.cfp = &cfp;
        s.f = f;
        s.cb = cb;
        s.opq_drawn = opq_drawn;
        s.use_var = use_var;
        s.var_fog = var_fog;
        s.env_mode = env_mode;
        s.env = c.env_texture < textures_.size();
        // The palette twin's form of the vertex program chosen (car_v_ itself: 0; its trimmed / VFOG variants: their bits)
        s.vform = cvf ? 4 | ((!enh ? 1 : 0) | (czones <= 0 ? 2 : 0)) : cvv ? vk : 0;
        s.z0 = czones != c.zones;   // CARZ0
        return f != nullptr;
      }
    }
    // the part's textures (the descriptor with U / V repeat, made once)
    void car_bind(const CarSel& s, const DrawItem& it) {
        bind_tex(*s.cfp, "tex", car_texture(it.texture));
        SceGxmTexture e = s.env ? textures_[s.c->env_texture].t : white_.t;
        if (s.hza && s.env) e = hza_tex(s.c->env_texture, e);
        if (s.skynd) sceGxmTextureSetMipmapCount(&e, 1);   // SKYND: level 0 only (tex2Dlod's level 0)
        bind_tex(*s.cfp, "envsky", e);
        if (s.use_var && s.var_fog && !s.cvf) bind_tex(*s.cfp, "fogtab", *fog_tab_);   // (VFOG reads no table)
    }
    // the part's default uniform values (gathered first, compared whole)
    void car_values(const FrameParams& fp, const DrawItem& it, const CarSel& s, CarVU& u, CarFU& g) {
        car_vals_v(fp, it, s, u);
        car_vals_f(fp, s, g);
    }
    void car_vals_v(const FrameParams& fp, const DrawItem& it, const CarSel& s, CarVU& u) {   // (apart)
        const CarParams& c = *s.c;
        // The arrays by address (their sources stay unchanged while the scene is recorded), the small vectors by value
        u.prog = s.cvv ? static_cast<const void*>(s.cvv->vp) : static_cast<const void*>(car_vp_);
        u.view_proj = fp.view_proj;
        u.model = it.model;
        u.light = c.light;
        u.sh = c.sh;
        u.base = c.base;
        u.full = c.full;
        const int czones = s.z0 ? 0 : c.zones;   // CARZ0
        u.zone = czones > 0 ? &c.zone[0][0] : nullptr;
        u.vfog = s.cvf ? fp.fog : nullptr;
        u.eye[0] = fp.eye[0]; u.eye[1] = fp.eye[1]; u.eye[2] = fp.eye[2]; u.eye[3] = 0.0f;
        u.vd[0] = c.view_dir[0]; u.vd[1] = c.view_dir[1]; u.vd[2] = c.view_dir[2]; u.vd[3] = c.sh_k;
        u.deform[0] = float(czones < 8 ? czones : 8); u.deform[1] = u.deform[2] = u.deform[3] = 0.0f;
        if (s.venv) { u.deform[1] = fp.to_sun[0]; u.deform[2] = fp.to_sun[1]; u.deform[3] = fp.to_sun[2]; }   // CARVENV (car_v.cg CV_VENV)
    }
    void car_vals_f(const FrameParams& fp, const CarSel& s, CarFU& g) {   // (the inputs CARHOIST's memo keys)
        const CarParams& c = *s.c;
        const CarLook& cl = fp.car_look;
        g = CarFU{};
        g.prog = s.f;
        std::memcpy(g.env_colour, c.env_colour, sizeof g.env_colour);
        g.mode[0] = c.alpha_as ? 1.0f : 0.0f; g.mode[1] = c.fix / 128.0f; g.mode[2] = float(s.env_mode);
        g.mode[3] = s.env ? (c.env_frame_units ? 2.0f : 1.0f) : 0.0f;
        g.to_sun[0] = fp.to_sun[0]; g.to_sun[1] = fp.to_sun[1]; g.to_sun[2] = fp.to_sun[2]; g.to_sun[3] = fp.sun_colour[3];
        g.sun_colour[0] = fp.sun_colour[0]; g.sun_colour[1] = fp.sun_colour[1]; g.sun_colour[2] = fp.sun_colour[2]; g.sun_colour[3] = c.fade;
        std::memcpy(g.fog, fp.fog, sizeof g.fog);
        std::memcpy(g.fogc, fp.fog_colour, sizeof g.fogc);
        g.refl[0] = c.reflect; g.refl[1] = c.sky_open; g.refl[2] = cl.fresnel_power; g.refl[3] = cl.fresnel_floor;
        g.l0[0] = cl.paint_gain; g.l0[1] = cl.paint_darken; g.l0[2] = cl.glint_size; g.l0[3] = cl.glint_gain;
        g.l1[0] = cl.sky_gain; g.l1[1] = cl.horizon_gain; g.l1[2] = cl.ground_level; g.l1[3] = cl.haze;
        g.l2[0] = cl.glass_weight; g.l2[1] = cl.glass_fresnel; g.l2[2] = cl.glass_gain; g.l2[3] = cl.glass_darken;
        g.l3[0] = cl.rim; g.l3[1] = cl.colour_keep; g.l3[2] = 0; g.l3[3] = cl.strength;
    }
    // ---- Slimmer car uniforms (B3VITA_GXM_CARSLIM, default 1) ---------------------------------------------------------
    // Vertex values are written to a new buffer every time at places found once per program (Prog::lay_off), not by name
    // lookup; fragment values only when they differ. Exact. B3VITA_GXM_CARVU_CHECK=<n> (default 300) compares with set().
    bool carslim_ = [] { const char* e = std::getenv("B3VITA_GXM_CARSLIM"); return !(e && *e == '0'); }();
    static constexpr int kCvN = 11, kCfN = 11;
    static constexpr const char* kCvName[kCvN] = {"view_proj", "model", "light", "sh", "eye", "view_dir", "base", "full", "zone", "deform", "vfog"};
    static constexpr unsigned kCvLen[kCvN] = {16, 16, 16, 16, 4, 4, 4, 4, 8 * 16, 4, 4};
    static constexpr unsigned kCfLen[kCfN] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    static constexpr const char* kCfName[kCfN] = {"env_colour", "mode", "to_sun", "sun_colour", "fog", "fog_colour", "refl", "look0", "look1", "look2", "look3"};
    // false: some value the program reads is not at a direct offset (set() then writes the part's buffers)
    bool car_lay(Prog& p, const char* const* names, const unsigned* len, int n, bool frag) {
        if (p.lay_state == 0) {
            p.lay_state = 1;
            p.lay_run = frag;
            for (int i = 0; i < n; ++i) {
                const SceGxmProgramParameter* q = p.slot(names[i])->p;
                int off = -1;
                if (q && (off = direct_offset(q, len[i])) < 0) {
                    p.lay_state = -1;
                    break;
                }
                p.lay_off[i] = short(off);
                if (frag && (off < 0 || off != p.lay_off[0] + 4 * i)) p.lay_run = false;
            }
        }
        return p.lay_state > 0;
    }
    void car_put_v(float* b, const Prog& p, const CarVU& u, bool zones, bool vfog) {
        const short* o = p.lay_off;
        if (o[0] >= 0) std::memcpy(b + o[0], u.view_proj, 64);
        if (o[1] >= 0) std::memcpy(b + o[1], u.model, 64);
        if (o[2] >= 0) std::memcpy(b + o[2], u.light, 64);
        if (o[3] >= 0) std::memcpy(b + o[3], u.sh, 64);
        if (o[4] >= 0) std::memcpy(b + o[4], u.eye, 16);
        if (o[5] >= 0) std::memcpy(b + o[5], u.vd, 16);
        if (o[6] >= 0) std::memcpy(b + o[6], u.base, 16);
        if (o[7] >= 0) std::memcpy(b + o[7], u.full, 16);
        if (zones && o[8] >= 0) std::memcpy(b + o[8], u.zone, 8 * 16 * 4);
        if (o[9] >= 0) std::memcpy(b + o[9], u.deform, 16);
        if (vfog && o[10] >= 0) std::memcpy(b + o[10], u.vfog, 16);
    }
    void car_put_f(float* b, const Prog& p, const CarFU& g) {
        const float* v = g.env_colour;   // CarFU's 11 vectors follow each other from env_colour (kCfName's order)
        if (p.lay_run) {
            std::memcpy(b + p.lay_off[0], v, kCfN * 16);
            return;
        }
        for (int i = 0; i < kCfN; ++i)
            if (p.lay_off[i] >= 0) std::memcpy(b + p.lay_off[i], v + 4 * i, 16);
    }
    void car_set_v(void* vu, Prog& vprog, const CarVU& u, bool zones, bool vfog) {   // the old writes
        set(vu, vprog, "view_proj", u.view_proj, 16);
        set(vu, vprog, "model", u.model, 16);
        set(vu, vprog, "light", u.light, 16);
        set(vu, vprog, "sh", u.sh, 16);
        set(vu, vprog, "eye", u.eye, 4);
        set(vu, vprog, "view_dir", u.vd, 4);
        set(vu, vprog, "base", u.base, 4);
        set(vu, vprog, "full", u.full, 4);
        if (zones) set(vu, vprog, "zone", u.zone, 8 * 16);
        set(vu, vprog, "deform", u.deform, 4);
        if (vfog) set(vu, vprog, "vfog", u.vfog, 4);
    }
    void car_set_f(void* fu, Prog& cfp, const CarFU& g) {   // the old writes
        set(fu, cfp, "env_colour", g.env_colour, 4);
        set(fu, cfp, "mode", g.mode, 4);
        set(fu, cfp, "to_sun", g.to_sun, 4);
        set(fu, cfp, "sun_colour", g.sun_colour, 4);
        set(fu, cfp, "fog", g.fog, 4);
        set(fu, cfp, "fog_colour", g.fogc, 4);
        set(fu, cfp, "refl", g.refl, 4);
        set(fu, cfp, "look0", g.l0, 4);
        set(fu, cfp, "look1", g.l1, 4);
        set(fu, cfp, "look2", g.l2, 4);
        set(fu, cfp, "look3", g.l3, 4);
    }
    bool carslim_on() const { return carslim_ && fast_ && !pre_arm_; }
    // the check: the buffer as set() writes it and as car_put_* writes it, both into scratch filled with one pattern
    static constexpr unsigned kCslScratch = 1024;   // floats (a car program's default buffer: ~100 vertex / 44 fragment + zones)
    float csl_a_[kCslScratch], csl_b_[kCslScratch];
    std::uint64_t csl_n_ = 0;   // car parts whose vertex buffer was written at the found places
    std::uint64_t csl_cmp_n_ = 0, csl_cmp_bad_ = 0, csl_cmp_skip_ = 0;
    bool csl_cmp_due() const { return check_due(cvu_check_, 2); }   // (B3VITA_CHECK_STAGGER)
    void csl_cmp(Prog& p, const CarVU* u, const CarFU* g, bool zones, bool vfog) {
        const unsigned words = p.prog ? sceGxmProgramGetDefaultUniformBufferSize(p.prog) / 4 : 0;
        if (!words || words > kCslScratch) {
            ++csl_cmp_skip_;
            return;
        }
        std::memset(csl_a_, 0xA5, words * 4);
        std::memset(csl_b_, 0xA5, words * 4);
        if (u) {
            car_set_v(csl_a_, p, *u, zones, vfog);
            car_put_v(csl_b_, p, *u, zones, vfog);
        } else {
            car_set_f(csl_a_, p, *g);
            car_put_f(csl_b_, p, *g);
        }
        ++csl_cmp_n_;
        if (std::memcmp(csl_a_, csl_b_, words * 4) != 0 && !csl_cmp_bad_++) {
            std::printf("[b3gfx] WP-A car uniforms frame %llu: a %s buffer written at the found places DIFFERS from set()'s: CARSLIM off\n",
                        (unsigned long long)frames_, u ? "vertex" : "fragment");
            std::fflush(stdout);
            carslim_ = false;
        }
    }
    void csl_line() {
        std::printf("[b3gfx] WP-A car uniforms (B3VITA_GXM_CARSLIM %d; CARVU_CHECK %d): %llu car buffers byte-compared with set()'s (%llu not "
                    "checked): %s\n",
                    carslim_ ? 1 : 0, cvu_check_, (unsigned long long)csl_cmp_n_, (unsigned long long)csl_cmp_skip_,
                    csl_cmp_bad_ ? "DIFFER" : csl_cmp_n_ ? "identical" : "none checked");
    }
    // the fragment uniforms written (or the context's buffer reused)
    // (`dsp` the fine split's clock, nullptr none)
    void car_write_fu(const CarSel& s, const CarFU& g, bool reuse, std::uint32_t gser = 0, std::uint64_t* dsp = nullptr) {   // gser: the CARHOIST memo serial (0 none)
        const bool same = reuse && fu_ok_ == 2 && chs_fu_same(g, gser);
        if (dsp) *dsp = dsp_fine(kDspCFCmp, *dsp);
        if (!same) {
            chs_cfu_ser_ = gser;   // (last_cfu_ is written from `g` below)
            Prog& cfp = *s.cfp;
            void* fu = nullptr;
            reserve_f(&fu);
            if (dsp) *dsp = dsp_fine(kDspCFRes, *dsp);
            if (fu && carslim_on() && car_lay(cfp, kCfName, kCfLen, kCfN, true)) {
                if (csl_cmp_due()) csl_cmp(cfp, nullptr, &g, false, false);
                if (carslim_) {   // (still on after the check)
                    car_put_f(static_cast<float*>(fu), cfp, g);
                    last_cfu_ = g;
                    fu_ok_ = 2;
                    return;
                }
            }
            car_set_f(fu, cfp, g);
            last_cfu_ = g;
            fu_ok_ = 2;
        } else ++b1c_.car_freuse;
    }

    void draw_car(const FrameParams& fp, const DrawItem& it, const Buf& vb, const Buf& ib) {
        b3rmark::M rm_dc(b3rmark::kDcUb);
        if (live_pass_) ++cpp_.draw_car;
        if (carub_ && carub_live_ && fast_ && draw_car_ub(fp, it, vb, ib)) {
            if (live_pass_) ++cpp_.carub_drawn;
            dsel_t_ = 0;
            return;
        }
        rm_dc.to(b3rmark::kDcSelect);
        CarSel s;
        const bool ok = car_select(fp, it, s);
        car_count(s);
        if (!ok) {
            dsel_t_ = 0;
            return;
        }
        car_emit(fp, it, vb, ib, s, nullptr, nullptr, rm_dc);
    }
    // the part drawn as chosen (`pu` / `pg`: its uniform values gathered already, the car palette's queue; nullptr: gathered here)
    void car_emit(const FrameParams& fp, const DrawItem& it, const Buf& vb, const Buf& ib, const CarSel& s, const CarVU* pu, const CarFU* pg,
                  b3rmark::M& rm_dc) {
        const CarParams& c = *s.c;
        Prog& vprog = s.cvv ? s.cvv->prog : car_v_;
        rm_dc.to(b3rmark::kDcState);
        std::uint64_t dsp = dsel_t_ ? dsp_add(kDspCSel, dsel_t_) : dsp_t();   // DRAWPROF's split (the part's selection ends here)
        dsel_t_ = 0;
        SceGxmFragmentProgram* cbf = nullptr;
        CbEnt* cbe = cb_live() ? cb_pick(s, cbf) : nullptr;   // the form's twin (b3gfx_gxm_carblk.inc)
        set_vp(cbe ? cbe->twin->vp : s.cvv ? s.cvv->vp : car_vp_);
        set_fp(cbe ? cbf : s.f);
        dsp = dsp_fine(kDspCProg, dsp);
        depth_state(true, true);
        set_cull(SCE_GXM_CULL_NONE);
        dsp = dsp_fine(kDspCDepth, dsp);
        car_bind(s, it);
        // The part's default uniform values gathered first; equal to the last draw_car's (nothing reserved in between:
        // vu_ok_ / fu_ok_ == 2) under the same program: no new buffer
        rm_dc.to(b3rmark::kDcUni);
        dsp = dsp_add(kDspCarState, dsp);
        CarVU lu;
        CarFU lg;
        std::uint32_t gser = 0;   // the CARHOIST memo's serial when `g` is the memo
        if (!pu || !pg) {
            if (chs_live()) {   // CARHOIST: the fragment values once per car
                car_vals_v(fp, it, s, lu);
                pg = &chs_fu(fp, s, gser);
            } else {
                car_values(fp, it, s, lu, lg);
                pg = &lg;
            }
            pu = &lu;
        }
        const CarVU& u = *pu;
        const CarFU& g = *pg;
        const bool reuse = ureuse_ && fast_ && b1_;
        const bool zones = c.zones > 0 && !s.z0, vfog = s.cvf != nullptr;   // (CARZ0: s.z0)
        dsp = dsp_fine(kDspCVals, dsp);
        if (cbe && !cb_write(*cbe, u, zones, vfog)) {   // CARBLK: not now (ring full / check): the usual programs and writes
            set_vp(s.cvv ? s.cvv->vp : car_vp_);
            set_fp(s.f);
            cbe = nullptr;
        }
        if (cbe) {
            dsp = dsp_fine(kDspCVWrite, dsp);   // (the block, the model and the reserve)
        } else if (carslim_on() && car_lay(vprog, kCvName, kCvLen, kCvN, false)) {   // no compare, the found places
            void* vu = nullptr;
            reserve_v(&vu);
            dsp = dsp_fine(kDspCVRes, dsp);
            if (vu && csl_cmp_due()) csl_cmp(vprog, &u, nullptr, zones, vfog);
            ++csl_n_;
            if (vu && carslim_) { if (!uni_car_v(vu, vprog, u, zones, vfog)) car_put_v(static_cast<float*>(vu), vprog, u, zones, vfog); }   // the image
            else car_set_v(vu, vprog, u, zones, vfog);   // (the check turned it off)
            last_cvu_ = u;
            vu_ok_ = 2;
            dsp = dsp_fine(kDspCVWrite, dsp);
        } else {
            const bool vsame = reuse && vu_ok_ == 2 && car_vu_same(u, last_cvu_);
            if (check_due(cvu_check_, 2)) cvu_verify(u, reuse && vu_ok_ == 2, vsame);
            if (!vsame) {
                void* vu = nullptr;
                reserve_v(&vu);
                dsp = dsp_fine(kDspCVRes, dsp);
                car_set_v(vu, vprog, u, zones, vfog);
                last_cvu_ = u;
                vu_ok_ = 2;
                dsp = dsp_fine(kDspCVWrite, dsp);
            } else ++b1c_.car_vreuse;
        }
        car_write_fu(s, g, reuse, gser, dsp ? &dsp : nullptr);
        if (rr_rec_) rr_rec_car(it, s);   // the tick frame's car part recorded
        rm_dc.to(b3rmark::kDcDraw);
        dsp = dsp_add(kDspCarUni, dsp);
        set_stream(vb.mem);
        dsp = dsp_fine(kDspCStream, dsp);
        ++stats_.draws;
        ++draws_;
        tris_ += it.index_count / 3;
        if (cz0_on_) cz0_count(s, it);             // CARZ0
        if (vx_census_ && live_pass_) vx_car(s, it);   // (B3VITA_GPU_VCENSUS)
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        dsp_add(kDspCarDraw, dsp);
    }
    // draw_car's default uniform values as last reserved and written (zone floats only when the part has zones). The 16- /
    // 128-float arrays are held by address: their sources do not change while a scene is recorded, and reuse never looks
    // past the scene (state_forget).
    struct CarVU {
        const void* prog = nullptr;
        const float *view_proj = nullptr, *model = nullptr, *light = nullptr, *sh = nullptr, *base = nullptr, *full = nullptr;
        const float* zone = nullptr;   // 8 x 16 (zones > 0 only)
        const float* vfog = nullptr;   // (the VFOG twins only)
        float eye[4] = {}, vd[4] = {}, deform[4] = {};
    };
    static bool cvu_eq(const float* a, const float* b, std::size_t n) { return a == b || std::memcmp(a, b, n * 4) == 0; }
    // B3VITA_GXM_CARVU_CHECK=<n> (default 300; 0 none): every n-th frame the by-address compare is checked against a
    // whole-value copy; a difference is printed once
    struct CarVUCopy {
        const void* prog;
        float view_proj[16], model[16], light[16], sh[16], eye[4], vd[4], base[4], full[4], zone[8 * 16], deform[4], vfog[4];
    };
    static void cvu_copy(const CarVU& u, CarVUCopy& c) {
        std::memset(&c, 0, sizeof c);
        c.prog = u.prog;
        std::memcpy(c.view_proj, u.view_proj, sizeof c.view_proj);
        std::memcpy(c.model, u.model, sizeof c.model);
        std::memcpy(c.light, u.light, sizeof c.light);
        std::memcpy(c.sh, u.sh, sizeof c.sh);
        std::memcpy(c.eye, u.eye, sizeof c.eye);
        std::memcpy(c.vd, u.vd, sizeof c.vd);
        std::memcpy(c.base, u.base, sizeof c.base);
        std::memcpy(c.full, u.full, sizeof c.full);
        if (u.zone) std::memcpy(c.zone, u.zone, sizeof c.zone);
        std::memcpy(c.deform, u.deform, sizeof c.deform);
        if (u.vfog) std::memcpy(c.vfog, u.vfog, sizeof c.vfog);
    }
    const int cvu_check_ = [] { const char* e = std::getenv("B3VITA_GXM_CARVU_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    // B3VITA_CHECK_STAGGER=1: the every-n-frames compares (CARSEL, UNI, CARVU) each at their own residue so no two land on
    // one frame. B3VITA_FLIP_FLUSH_PHASE=<0..299>: the frame residue at which the flip log is flushed.
    const bool chk_stagger_ = [] {
        const char* e = std::getenv("B3VITA_CHECK_STAGGER");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3gfx] RACE-STAB F3 B3VITA_CHECK_STAGGER 1: the CARSEL / UNI / CARVU compares at residues 0 / n/3 / 2n/3 of their n\n");
            std::fflush(stdout);
        }
        return v;
    }();
    bool check_due(int every, int which) const {
        if (every <= 0) return false;
        const std::uint64_t n = std::uint64_t(every), at = chk_stagger_ ? std::uint64_t(which) * n / 3u : 0u;
        return frames_ % n == at;
    }
    const std::uint64_t flip_flush_phase_ = [] {
        const char* e = std::getenv("B3VITA_FLIP_FLUSH_PHASE");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 299) : 0;
        if (v) {
            std::printf("[b3gfx] RACE-STAB F3 B3VITA_FLIP_FLUSH_PHASE %d: the flip log flushed at frames %% 300 == %d\n", v, v);
            std::fflush(stdout);
        }
        return std::uint64_t(v);
    }();
    CarVUCopy cvu_last_copy_{};
    std::uint64_t cvu_checked_ = 0, cvu_bad_ = 0, cvu_copy_frame_ = ~0ull, cvu_copy_scene_ = ~0ull;
    // `armed`: the old rule would have compared (reuse on, the context holds draw_car's values); `same`: car_vu_same's answer
    void cvu_verify(const CarVU& u, bool armed, bool same) {
        CarVUCopy now;
        cvu_copy(u, now);
        // the last written values' copy is known only if it was made in this frame's scene (else skipped: not compared)
        const bool known = cvu_copy_frame_ == frames_ && cvu_copy_scene_ == car_scene_;
        if (armed && known) {
            ++cvu_checked_;
            const bool old_same = std::memcmp(&now, &cvu_last_copy_, sizeof now) == 0;
            if (old_same != same) {
                if (!cvu_bad_++) {
                    std::printf("[b3gfx] WP-J car uniforms frame %llu: car_vu_same says %s, the old compare %s: DIFFERS\n", (unsigned long long)frames_,
                                same ? "same" : "differ", old_same ? "same" : "differ");
                    std::fflush(stdout);
                }
            }
        }
        if (!same) {   // a buffer written now: its copy kept
            cvu_last_copy_ = now;
            cvu_copy_frame_ = frames_;
            cvu_copy_scene_ = car_scene_;
        }
    }
    void cvu_line() {
        if (cvu_check_ <= 0) return;
        std::printf("[b3gfx] WP-J car uniforms (by address; B3VITA_GXM_CARVU_CHECK %d): %llu car parts checked against the old compare: %s\n",
                    cvu_check_, (unsigned long long)cvu_checked_, cvu_bad_ ? "DIFFER" : "identical");
    }
    // the old whole-struct compare: every field, the zone floats (zero when none) and the fog vector (zero without VFOG)
    static bool car_vu_same(const CarVU& a, const CarVU& b) {
        if (a.prog != b.prog || (a.zone == nullptr) != (b.zone == nullptr) || (a.vfog == nullptr) != (b.vfog == nullptr)) return false;
        return cvu_eq(a.model, b.model, 16) && cvu_eq(a.base, b.base, 4) && cvu_eq(a.full, b.full, 4) && cvu_eq(a.light, b.light, 16) &&
               std::memcmp(a.vd, b.vd, sizeof a.vd) == 0 && std::memcmp(a.deform, b.deform, sizeof a.deform) == 0 && cvu_eq(a.sh, b.sh, 16) &&
               std::memcmp(a.eye, b.eye, sizeof a.eye) == 0 && cvu_eq(a.view_proj, b.view_proj, 16) && (!a.zone || cvu_eq(a.zone, b.zone, 128)) &&
               (!a.vfog || cvu_eq(a.vfog, b.vfog, 4));
    }
    struct CarFU {
        const void* prog = nullptr;
        float env_colour[4], mode[4], to_sun[4], sun_colour[4], fog[4], fogc[4], refl[4], l0[4], l1[4], l2[4], l3[4];
    };
    CarVU last_cvu_{};
    CarFU last_cfu_{};
#include "b3gfx_gxm_carpal.inc"   // the car palette (unblended parts of a car with the same state in one draw)
#include "b3gfx_gxm_uni.inc"      // uniform images, the state kept across a mid-scene flush, the walk's prefetch
#include "b3gfx_gxm_wp5.inc"      // CARHOIST (car uniforms once per car), PKT (record slots patched by half)
#include "b3gfx_gxm_carblk.inc"   // the car part's vertex uniforms in a block once a car (B3VITA_GXM_CARBLK)
    // The car vertex variants (keys kCarVV + 1 no gloss outputs | 2 no deformation; B3VITA_GPU_CARVV, default 1)
    static constexpr int kCarVV = 96;
    static bool car_vv_key(int key) { return key > kCarVV && key < kCarVV + 4; }
    bool carvv_ = [] { const char* e = std::getenv("B3VITA_GPU_CARVV"); return !(e && *e == '0'); }();
    bool carvv_force_off_ = false, carvv_refused_ = false;   // the self-test's reference / probe 4's window 25
    std::uint64_t carvv_n_ = 0;

    // ---- Car uniform blocks (B3VITA_GXM_CARUB=1 / 2; default 0: the compiler has crashed on uniform-buffer forms) ------
    // What is the same for every part of a car goes into one block per car in a small frame ring, bound as uniform buffer 0;
    // a part's default buffers hold only its own values. 2: the vertex block only. The usual path draws until ready.
    const int carub_ = [] { const char* e = std::getenv("B3VITA_GXM_CARUB"); return e && *e ? std::atoi(e) : 0; }();
    bool carub_live_ = true;   // the self-test draws a frame with it off and on
    static constexpr int kCarUbV = 64, kCarUbF = 256;   // the variant keys (outside the mesh variants' ranges)
    static constexpr int kCarRing = 4;
    static constexpr unsigned kCarRingBytes = 32u * 1024u;   // a slot: ~100 car blocks a frame
    Block car_ring_;
    unsigned car_used_[kCarRing] = {};
    std::uint64_t car_frame_[kCarRing] = {~0ull, ~0ull, ~0ull, ~0ull};
    int car_ring_state_ = 0;   // 0 not made, 1 ok, -1 failed
    std::uint64_t car_scene_ = 0;   // scene_pass's count (a block is never shared across scenes)
    struct CarKey {
        std::uint64_t scene;
        float sh[16], view_dir[3], fade, reflect, sky_open;
    };
    CarKey car_key_{};
    bool car_blk_ok_ = false;
    void* car_blk_v_ = nullptr;
    void* car_blk_f_ = nullptr;
    std::uint64_t carub_draws_ = 0, carub_blocks_ = 0, carub_full_ = 0;   // statistics (per 300 frames)
    Variant* carub_vv_ = nullptr;
    Variant* carub_fv_ = nullptr;
    void* car_alloc(unsigned bytes) {
        if (car_ring_state_ == 0) {
            GpuTag gt_mem1_car(kGpuTagCar);   // the census's tag
            car_ring_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kCarRing * kCarRingBytes, SCE_GXM_MEMORY_ATTRIB_READ, car_ring_) ? 1 : -1;
            std::printf("[b3gfx] carub: car uniform buffers (%d x %u KB ring) %s\n", kCarRing, kCarRingBytes / 1024,
                        car_ring_state_ > 0 ? "ready" : "NOT MADE (off)");
            std::fflush(stdout);
        }
        if (car_ring_state_ < 0) return nullptr;
        const int s = int(frames_ % kCarRing);
        if (car_frame_[s] != frames_) {   // the slot's last frame is kCarRing frames old: the GPU is done with it
            ring_reuse(1, car_frame_[s]);
            car_frame_[s] = frames_;
            car_used_[s] = 0;
        }
        if (bytes == 0 || car_used_[s] + bytes > kCarRingBytes) return nullptr;
        void* p = static_cast<std::uint8_t*>(car_ring_.base) + std::size_t(s) * kCarRingBytes + car_used_[s];
        car_used_[s] += align_up(bytes, 16);
        return p;
    }
    // a car variant's block layout: the buffer's container and bytes (every block value in one container, not the default
    // buffer's); false: not usable
    bool carub_adopt(Variant& v, bool vertex) {
        static const char* const vnames[] = {"view_proj", "sh", "eye", "view_dir"};
        static const char* const fnames[] = {"to_sun", "sun_colour", "fog", "fog_colour", "refl", "look0", "look1", "look2", "look3"};
        const SceGxmProgramParameter* anchor = v.prog.param(vertex ? "model" : "mode");
        const int dcont = anchor ? int(sceGxmProgramParameterGetContainerIndex(anchor)) : -1;
        int cont = -1;
        unsigned top = 0;
        const char* const* names = vertex ? vnames : fnames;
        const int n = vertex ? 4 : 9;
        for (int i = 0; i < n; ++i) {
            const SceGxmProgramParameter* p = v.prog.param(names[i]);
            if (!p) continue;   // unused (the compiler removed it)
            const int c = int(sceGxmProgramParameterGetContainerIndex(p));
            if (sceGxmProgramParameterGetCategory(p) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM || dcont < 0 || c == dcont || (cont >= 0 && c != cont)) {
                std::printf("[b3gfx] carub: %s's %s not in a uniform buffer (container %d): variant not used\n", vertex ? "car_v_ub" : "car_f_ub",
                            names[i], c);
                return false;
            }
            cont = c;
            const unsigned words = (vertex && i < 2) ? 16u : 4u;
            top = std::max(top, unsigned(sceGxmProgramParameterGetResourceIndex(p)) + words);
        }
        v.ub_cont = cont;
        v.ub_frame_bytes = align_up(top * 4u + 16u, 16);
        std::printf("[b3gfx] carub: %s car buffer %d (%u bytes)\n", vertex ? "car_v_ub" : "car_f_ub", cont, v.ub_frame_bytes);
        return true;
    }
    void car_look(const FrameParams& fp, const CarParams& c, float to_sun[4], float sun_colour[4], float refl[4], float l0[4], float l1[4],
                  float l2[4], float l3[4]) const {
        const CarLook& cl = fp.car_look;
        const float a[4] = {fp.to_sun[0], fp.to_sun[1], fp.to_sun[2], fp.sun_colour[3]};
        const float b[4] = {fp.sun_colour[0], fp.sun_colour[1], fp.sun_colour[2], c.fade};
        const float r[4] = {c.reflect, c.sky_open, cl.fresnel_power, cl.fresnel_floor};
        const float x0[4] = {cl.paint_gain, cl.paint_darken, cl.glint_size, cl.glint_gain}, x1[4] = {cl.sky_gain, cl.horizon_gain, cl.ground_level, cl.haze},
                    x2[4] = {cl.glass_weight, cl.glass_fresnel, cl.glass_gain, cl.glass_darken}, x3[4] = {cl.rim, cl.colour_keep, 0, cl.strength};
        std::memcpy(to_sun, a, 16);
        std::memcpy(sun_colour, b, 16);
        std::memcpy(refl, r, 16);
        std::memcpy(l0, x0, 16);
        std::memcpy(l1, x1, 16);
        std::memcpy(l2, x2, 16);
        std::memcpy(l3, x3, 16);
    }
    // draw_car through the car blocks; false: not now (variant not ready, ring full): the caller draws the usual way
    bool draw_car_ub(const FrameParams& fp, const DrawItem& it, const Buf& vb, const Buf& ib) {
        if (!carub_vv_) carub_vv_ = variant(true, kCarUbV);
        if (!carub_vv_) return false;
        if (carub_ == 1 && !carub_fv_) carub_fv_ = variant(false, kCarUbF);
        Variant* fv = carub_ == 1 ? carub_fv_ : nullptr;
        if (carub_ == 1 && !fv) return false;   // both or neither (one switch value, one picture to check)
        Variant& vv = *carub_vv_;
        Prog& fprog = fv ? fv->prog : car_f_;
        SceGxmFragmentProgram* f = fragment_program(fprog, vv.prog, blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                                                          SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ZERO));
        if (!f) return false;
        const CarParams& c = it.car();
        const bool env = c.env_texture < textures_.size();
        float to_sun[4], sun_colour[4], refl[4], l0[4], l1[4], l2[4], l3[4];
        // the car's block: a new one when the car values differ from the last block's
        CarKey k;
        std::memset(&k, 0, sizeof k);
        k.scene = car_scene_;
        std::memcpy(k.sh, c.sh, sizeof k.sh);
        std::memcpy(k.view_dir, c.view_dir, sizeof k.view_dir);
        k.fade = c.fade;
        k.reflect = c.reflect;
        k.sky_open = c.sky_open;
        if (!car_blk_ok_ || std::memcmp(&k, &car_key_, sizeof k) != 0) {
            void* bv = car_alloc(vv.ub_frame_bytes);
            void* bf = bv && fv ? car_alloc(fv->ub_frame_bytes) : nullptr;
            if (!bv || (fv && !bf)) { ++carub_full_; return false; }
            std::memset(bv, 0, vv.ub_frame_bytes);
            const float eye[4] = {fp.eye[0], fp.eye[1], fp.eye[2], 0}, vd[4] = {c.view_dir[0], c.view_dir[1], c.view_dir[2], 0};
            if (const SceGxmProgramParameter* p = vv.prog.param("view_proj")) sceGxmSetUniformDataF(bv, p, 0, 16, fp.view_proj);
            if (const SceGxmProgramParameter* p = vv.prog.param("sh")) sceGxmSetUniformDataF(bv, p, 0, 16, c.sh);
            if (const SceGxmProgramParameter* p = vv.prog.param("eye")) sceGxmSetUniformDataF(bv, p, 0, 4, eye);
            if (const SceGxmProgramParameter* p = vv.prog.param("view_dir")) sceGxmSetUniformDataF(bv, p, 0, 4, vd);
            if (fv) {
                std::memset(bf, 0, fv->ub_frame_bytes);
                car_look(fp, c, to_sun, sun_colour, refl, l0, l1, l2, l3);
                const float* vals[9] = {to_sun, sun_colour, fp.fog, fp.fog_colour, refl, l0, l1, l2, l3};
                static const char* const names[9] = {"to_sun", "sun_colour", "fog", "fog_colour", "refl", "look0", "look1", "look2", "look3"};
                for (int i = 0; i < 9; ++i)
                    if (const SceGxmProgramParameter* p = fv->prog.param(names[i])) sceGxmSetUniformDataF(bf, p, 0, 4, vals[i]);
            }
            car_key_ = k;
            car_blk_v_ = bv;
            car_blk_f_ = bf;
            car_blk_ok_ = true;
            ++carub_blocks_;
        }
        set_vp(vv.vp);
        set_fp(f);
        depth_state(true, true);
        set_cull(SCE_GXM_CULL_NONE);
        SceGxmTexture t = texture(it.texture);
        sceGxmTextureSetUAddrMode(&t, SCE_GXM_TEXTURE_ADDR_REPEAT);
        sceGxmTextureSetVAddrMode(&t, SCE_GXM_TEXTURE_ADDR_REPEAT);
        bind_tex(fprog, "tex", t);
        SceGxmTexture e = env ? textures_[c.env_texture].t : white_.t;
        bind_tex(fprog, "envsky", e);
        if (vv.ub_cont >= 0) sceGxmSetVertexUniformBuffer(ctx_, unsigned(vv.ub_cont), car_blk_v_);
        if (fv && fv->ub_cont >= 0) sceGxmSetFragmentUniformBuffer(ctx_, unsigned(fv->ub_cont), car_blk_f_);
        ub_bound_ = nullptr;   // its camera buffer bound again at the next mesh draw
        vu_ok_ = fu_ok_ = false;   // the car's own buffers
        void* vu = nullptr;
        reserve_v(&vu);
        Prog& vprog = vv.prog;
        set(vu, vprog, "model", it.model, 16);
        set(vu, vprog, "light", c.light, 16);
        const float pk[4] = {c.sh_k, 0, 0, 0};
        set(vu, vprog, "part_k", pk, 4);
        set(vu, vprog, "base", c.base, 4);
        set(vu, vprog, "full", c.full, 4);
        if (c.zones > 0) set(vu, vprog, "zone", &c.zone[0][0], 8 * 16);
        const float deform[4] = {float(c.zones < 8 ? c.zones : 8), 0, 0, 0};
        set(vu, vprog, "deform", deform, 4);
        void* fu = nullptr;
        reserve_f(&fu);
        const float mode[4] = {c.alpha_as ? 1.0f : 0.0f, c.fix / 128.0f, float(c.env_mode), env ? (c.env_frame_units ? 2.0f : 1.0f) : 0.0f};
        set(fu, fprog, "env_colour", c.env_colour, 4);
        set(fu, fprog, "mode", mode, 4);
        if (!fv) {   // 2: the fragment program as before (its every uniform per draw)
            car_look(fp, c, to_sun, sun_colour, refl, l0, l1, l2, l3);
            set(fu, fprog, "to_sun", to_sun, 4);
            set(fu, fprog, "sun_colour", sun_colour, 4);
            set(fu, fprog, "fog", fp.fog, 4);
            set(fu, fprog, "fog_colour", fp.fog_colour, 4);
            set(fu, fprog, "refl", refl, 4);
            set(fu, fprog, "look0", l0, 4);
            set(fu, fprog, "look1", l1, 4);
            set(fu, fprog, "look2", l2, 4);
            set(fu, fprog, "look3", l3, 4);
        }
        set_stream(vb.mem);
        ++stats_.draws;
        ++draws_;
        ++carub_draws_;
        tris_ += it.index_count / 3;
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        return true;
    }

    // ---- Camera uniform buffer (B3VITA_GXM_FRAMEUB=1; default 0: the compiler has crashed on uniform-buffer forms) ----
    // World mesh draws take the camera in uniform buffer 0 (written once a scene per variant) and their own values in a
    // persistent arena. A record per draw lets the next scene replay an unchanged item with no variant / blend / uniform
    // work (B3VITA_GXM_REPLAY=0: no replay).
    const bool frameub_ = [] { const char* e = std::getenv("B3VITA_GXM_FRAMEUB"); return e && *e == '1'; }();
    const bool replay_ = [] { const char* e = std::getenv("B3VITA_GXM_REPLAY"); return !(e && *e == '0'); }();
    int ub_mode_ = 0;     // this pass: 0 off; 1 buffers only; 2 + replay and record (the live scene); 3 replay read-only (self-test)
    int cur_phase_ = 0;   // scene_pass's phase (the records' lists)
    static constexpr int kArenas = 6;   // a block written in frame W is copied forward when used in W + 3 or later
    static constexpr unsigned kArenaBytes = 512u * 1024u;
    Block arena_[kArenas];
    unsigned arena_used_[kArenas] = {};
    std::uint64_t arena_frame_[kArenas] = {};
    int arena_state_ = 0;   // 0 not made, 1 ok, -1 failed
    std::uint64_t scene_serial_ = 0;
    const void* ub_bound_ = nullptr;   // the camera buffer bound this scene
    bool ub_arena_ok() {
        if (arena_state_ == 0) {
            arena_state_ = 1;
            GpuTag gt_mem1_uarena(kGpuTagUarena);   // the census's tag
            for (Block& b : arena_)
                if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kArenaBytes, SCE_GXM_MEMORY_ATTRIB_READ, b)) arena_state_ = -1;
            for (std::uint64_t& f : arena_frame_) f = ~0ull;
            std::printf("[b3gfx] gxmub: camera uniform buffer + %d x %u KB draw arenas %s; replay %s\n", kArenas, kArenaBytes / 1024,
                        arena_state_ > 0 ? "ready" : "NOT MADE (off)", replay_ ? "on" : "off");
            std::fflush(stdout);
        }
        return arena_state_ > 0;
    }
    // The per-frame rings reuse a slot N frames later assuming the GPU is done with it. ring_reuse(kind, old) checks the
    // slot's last frame against the GPU and counts a lap; B3VITA_RING_FENCE=1 waits for it (100 us naps, at most 50 ms).
    std::uint64_t ring_laps_[3] = {}, ring_waits_ns_ = 0;
    void ring_reuse(int kind, std::uint64_t old) {
        if (old == ~0ull) return;
        auto done = [] { return std::max(g_frame_shown.load(std::memory_order_acquire), g_gpu_frame_done.load(std::memory_order_acquire)); };
        if (done() >= old + 1) return;
        static const bool fence = [] { const char* e = std::getenv("B3VITA_RING_FENCE"); return e && *e && *e != '0'; }();
        const std::uint64_t n = ++ring_laps_[kind];
        if (n <= 20 || n % 256 == 0)
            std::printf("[b3gfx] RING-LAP %s: frame %llu reuses frame %llu's slot, GPU done to %llu (laps inst/car/arena %llu/%llu/%llu)%s\n",
                        kind == 0 ? "inst" : kind == 1 ? "car" : "arena", static_cast<unsigned long long>(frames_),
                        static_cast<unsigned long long>(old), static_cast<unsigned long long>(done()),
                        static_cast<unsigned long long>(ring_laps_[0]), static_cast<unsigned long long>(ring_laps_[1]),
                        static_cast<unsigned long long>(ring_laps_[2]), fence ? ": waiting" : "");
        if (!fence) return;
        const std::uint64_t t0 = now_ns();
        for (int k = 0; k < 500 && done() < old + 1; ++k) sceKernelDelayThread(100);
        ring_waits_ns_ += now_ns() - t0;
    }
    void* arena_alloc(unsigned bytes) {
        const int s = int(frames_ % kArenas);
        if (arena_frame_[s] != frames_) {   // the slot's last frame is kArenas frames old: the GPU is done with it
            ring_reuse(2, arena_frame_[s]);
            arena_frame_[s] = frames_;
            arena_used_[s] = 0;
        }
        if (bytes == 0 || arena_used_[s] + bytes > kArenaBytes) return nullptr;
        void* p = static_cast<std::uint8_t*>(arena_[s].base) + arena_used_[s];
        arena_used_[s] += align_up(bytes, 16);
        return p;
    }
    // a compiled variant's buffer sizes and (camera variants) its camera buffer's container; false: not usable
    bool ub_adopt(Variant& v, bool vertex, int key) {
        if (vertex && !(key & 16)) return true;
        // the default uniform buffer's container: model's (vertex) / tint's (fragment), which every variant reads
        const SceGxmProgramParameter* anchor = v.prog.param(vertex ? "model" : "tint");
        const int dcont = anchor ? int(sceGxmProgramParameterGetContainerIndex(anchor)) : -1;
        unsigned words = 0;
        auto need = [&](const char* name, unsigned n) {
            const SceGxmProgramParameter* p = v.prog.param(name);
            if (p && sceGxmProgramParameterGetCategory(p) == SCE_GXM_PARAMETER_CATEGORY_UNIFORM && int(sceGxmProgramParameterGetContainerIndex(p)) == dcont)
                words = std::max(words, unsigned(sceGxmProgramParameterGetResourceIndex(p)) + n);
        };
        if (vertex) {
            need("model", 16);
            for (const char* n : {"sun", "shade", "inst", "flags", "line"}) need(n, 4);
        } else for (const char* n : {"tint", "light_dir", "params", "gs", "fog", "fog_colour"}) need(n, 4);
        v.ub_bytes = align_up(std::max(words * 4u, unsigned(sceGxmProgramGetDefaultUniformBufferSize(v.prog.prog))) + 16u, 16);
        if (!vertex) return true;
        int cont = -1;
        unsigned top = 0;
        for (const char* n : {"view_proj", "eye", "right"}) {
            const SceGxmProgramParameter* p = v.prog.param(n);
            if (!p) continue;   // unused by this variant (the compiler removed it)
            const int c = int(sceGxmProgramParameterGetContainerIndex(p));
            if (sceGxmProgramParameterGetCategory(p) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM || dcont < 0 || c == dcont || (cont >= 0 && c != cont)) {
                std::printf("[b3gfx] gxmub: mesh_v_%02x's %s not in a uniform buffer (container %d): variant not used\n", unsigned(key), n, c);
                return false;
            }
            cont = c;
            top = std::max(top, unsigned(sceGxmProgramParameterGetResourceIndex(p)) + (n[0] == 'v' ? 16u : 4u));
        }
        v.ub_cont = cont;
        v.ub_frame_bytes = align_up(top * 4u + 16u, 16);
        std::printf("[b3gfx] gxmub: mesh_v_%02x camera buffer %d (%u bytes), draw block %u bytes\n", unsigned(key), cont, v.ub_frame_bytes,
                    v.ub_bytes);
        return true;
    }
    // the camera buffer of the variant `v` for this scene: written once a scene (ub_frame_ready), bound when another is bound
    bool ub_bind(Variant& v, const FrameParams& fp) {
        if (!ub_frame_ready(v, fp)) return false;
        if (v.ub_cont >= 0 && ub_bound_ != v.ub_frame) {
            sceGxmSetVertexUniformBuffer(ctx_, unsigned(v.ub_cont), v.ub_frame);
            ub_bound_ = v.ub_frame;
        }
        return true;
    }
    bool ub_frame_ready(Variant& v, const FrameParams& fp) {
        if (v.ub_cont < 0) return true;   // a variant that reads none of the three
        if (v.ub_serial != scene_serial_) {
            void* b = arena_alloc(v.ub_frame_bytes);
            if (!b) return false;
            std::memset(b, 0, v.ub_frame_bytes);
            const float eye[4] = {fp.eye[0], fp.eye[1], fp.eye[2], 0}, right[4] = {fp.right[0], fp.right[1], fp.right[2], 0};
            if (const SceGxmProgramParameter* p = v.prog.param("view_proj")) sceGxmSetUniformDataF(b, p, 0, 16, fp.view_proj);
            if (const SceGxmProgramParameter* p = v.prog.param("eye")) sceGxmSetUniformDataF(b, p, 0, 4, eye);
            if (const SceGxmProgramParameter* p = v.prog.param("right")) sceGxmSetUniformDataF(b, p, 0, 4, right);
            v.ub_frame = b;
            v.ub_serial = scene_serial_;
        }
        return true;
    }
    // draw_item's tail for a camera-variant draw: the draw's default uniforms into arena blocks (the reserved ring buffers
    // when the arena is full), the same values as the usual path less the camera's; recorded for the next scene (live)
    void ub_draw(const FrameParams& fp, const DrawItem& it, Variant& vv, Variant& fv, SceGxmFragmentProgram* f, const VUni& u,
                 const float tint[4], const float light[4], const float params[4], const float gs[4], const float fogc[4], bool point,
                 bool clamp_u, bool clamp_v, const Buf& vb, const Buf& ib) {
        void* vblk = arena_alloc(vv.ub_bytes);
        void* fblk = vblk ? arena_alloc(fv.ub_bytes) : nullptr;
        const bool own = vblk && fblk;
        if (!own) {
            reserve_v(&vblk);
            reserve_f(&fblk);
            ++ub_full_;
        }
        Prog& vprog = vv.prog;
        Prog& fprog = fv.prog;
        set(vblk, vprog, "model", u.model, 16);
        set(vblk, vprog, "sun", u.sun, 4);
        set(vblk, vprog, "shade", u.shade, 4);
        set(vblk, vprog, "inst", u.inst, 4);
        set(vblk, vprog, "flags", u.flags, 4);
        set(vblk, vprog, "line", u.line, 4);
        set(fblk, fprog, "tint", tint, 4);
        set(fblk, fprog, "light_dir", light, 4);
        set(fblk, fprog, "params", params, 4);
        set(fblk, fprog, "gs", gs, 4);
        set(fblk, fprog, "fog", fp.fog, 4);
        set(fblk, fprog, "fog_colour", fogc, 4);
        if (own) {
            sceGxmSetVertexDefaultUniformBuffer(ctx_, vblk);
            sceGxmSetFragmentDefaultUniformBuffer(ctx_, fblk);
        }
        vu_ok_ = fu_ok_ = false;   // the uniform reuse no longer describes the context's buffers
        set_stream(vb.mem);
        ++stats_.draws;
        ++draws_;
        ++ub_built_;
        tris_ += it.index_count / 3;
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        if (ub_mode_ == 2 && own && cur_phase_ >= 0 && cur_phase_ < 6)
            rec_next_[cur_phase_].push_back(Rec{it, &vv, &fv, f, SceGxmDepthFunc(cur_dfunc_), SceGxmDepthWriteMode(cur_dwrite_),
                                                SceGxmCullMode(cur_cull_), point, clamp_u, clamp_v, fog_tab_ != nullptr, vblk, fblk, frames_});
    }
    struct Rec {
        DrawItem item;
        Variant* vv;
        Variant* fv;
        SceGxmFragmentProgram* f;
        SceGxmDepthFunc df;
        SceGxmDepthWriteMode dw;
        SceGxmCullMode cull;
        bool point, cu, cv, fogtex;
        void* vb;
        void* fb;
        std::uint64_t w;   // the frame whose arena holds vb / fb
    };
    // the frame constants every recorded block was written with (floats compared as bits)
    struct UKey {
        float f[22];
        int i[4];
    };
    UKey ukey(const FrameParams& fp, const float ld[3]) const {
        UKey k;
        std::memset(&k, 0, sizeof k);
        const float v[22] = {fp.to_sun[0], fp.to_sun[1], fp.to_sun[2], line_width_, fp.line_far, ld[0], ld[1], ld[2],
                             fp.fog[0], fp.fog[1], fp.fog[2], fp.fog[3], fp.fog_colour[0], fp.fog_colour[1], fp.fog_colour[2], fp.fog_colour[3],
                             0, 0, 0, 0, 0, 0};
        std::memcpy(k.f, v, sizeof v);
        k.i[0] = cur_w_;
        k.i[1] = cur_h_;
        k.i[2] = probe_mode_;
        k.i[3] = (fp.no_specular ? 1 : 0) | (fog_tab_ ? 2 : 0);
        return k;
    }
    static bool same_item(const DrawItem& a, const DrawItem& b) {
        auto eq = [](const void* x, const void* y, std::size_t n) { return std::memcmp(x, y, n) == 0; };
        return a.vertices == b.vertices && a.indices == b.indices && a.first_index == b.first_index && a.index_count == b.index_count &&
               a.texture == b.texture && a.blend == b.blend && a.shading == b.shading && a.track_type == b.track_type && a.gs_test == b.gs_test &&
               a.textured == b.textured && a.cull == b.cull && a.post_fog == b.post_fog && a.effect == b.effect && a.gs_alpha == b.gs_alpha &&
               a.clamp_uv == b.clamp_uv && a.overlay == b.overlay && a.point_sample == b.point_sample && a.repeat_u == b.repeat_u &&
               a.repeat_v == b.repeat_v && a.sharp_alpha == b.sharp_alpha && eq(a.model, b.model, sizeof a.model) && eq(a.tint, b.tint, sizeof a.tint) &&
               eq(&a.lighting, &b.lighting, 4) && eq(&a.alpha_ref, &b.alpha_ref, 4) && eq(a.track_param, b.track_param, sizeof a.track_param) &&
               eq(a.instance, b.instance, sizeof a.instance) && eq(&a.blend_fix, &b.blend_fix, 4) && eq(&a.uv_scroll, &b.uv_scroll, 4) &&
               eq(&a.sharp_level, &b.sharp_level, 4) && a.fx_alt == b.fx_alt;   // (fx_alt: the particle trim)
    }
    std::vector<Rec> rec_[6], rec_next_[6];
    std::size_t rec_cur_[6] = {};
    UKey rec_key_{}, scene_key_{};
    unsigned rec_epoch_ = 0;
    bool rec_ok_ = false, rec_valid_ = false;
    std::uint64_t ub_hits_ = 0, ub_built_ = 0, ub_copied_ = 0, ub_full_ = 0;   // statistics (per 300 frames)
    // scene_pass: a scene with 3D begins / ends
    void ub_scene_begin(const FrameParams& fp, const float ld[3]) {
        ++scene_serial_;
        ub_bound_ = nullptr;
        scene_key_ = ukey(fp, ld);
        rec_valid_ = ub_mode_ >= 2 && rec_ok_ && rec_epoch_ == epoch_ && std::memcmp(&scene_key_, &rec_key_, sizeof scene_key_) == 0;
        for (std::size_t& c : rec_cur_) c = 0;
        if (ub_mode_ == 2) for (auto& l : rec_next_) l.clear();
    }
    void ub_scene_end() {
        if (ub_mode_ != 2) return;
        for (int p = 0; p < 6; ++p) rec_[p].swap(rec_next_[p]);
        rec_key_ = scene_key_;
        rec_epoch_ = epoch_;
        rec_ok_ = true;
    }
    // a draw replayed from the last scene's record (false: none matches; the caller draws it the usual way)
    bool ub_replay(const FrameParams& fp, const DrawItem& it, const Buf& vb, const Buf& ib) {
        if (cur_phase_ < 0 || cur_phase_ >= 6) return false;
        std::vector<Rec>& l = rec_[cur_phase_];
        std::size_t& c = rec_cur_[cur_phase_];
        Rec* r = nullptr;
        if (c < l.size() && same_item(l[c].item, it)) r = &l[c++];
        else if (c + 1 < l.size() && same_item(l[c + 1].item, it)) {   // one record dropped (an item gone)
            r = &l[c + 1];
            c += 2;
        }
        if (!r) return false;
        set_vp(r->vv->vp);
        if (!ub_bind(*r->vv, fp)) return false;
        set_fp(r->f);
        set_depth(r->df, r->dw);
        set_cull(r->cull);
        Tex& tx = probe_mode_ == 3 ? white_ : (it.texture < textures_.size() ? textures_[it.texture] : white_);
        bind_tex(r->fv->prog, "tex", sampled(tx, r->point, r->cu, r->cv, false, mipnear_ && !it.overlay));
        if (r->fogtex && fog_tab_) bind_tex(r->fv->prog, "fogtab", *fog_tab_);
        void* vblk = r->vb;
        void* fblk = r->fb;
        std::uint64_t w = r->w;
        bool keep = true;
        if (frames_ - w >= 3) {   // the arena slot comes round again soon: the blocks into this frame's
            void* nv = arena_alloc(r->vv->ub_bytes);
            void* nf = nv ? arena_alloc(r->fv->ub_bytes) : nullptr;
            if (nv && nf) {
                std::memcpy(nv, vblk, r->vv->ub_bytes);
                std::memcpy(nf, fblk, r->fv->ub_bytes);
                vblk = nv;
                fblk = nf;
                w = frames_;
                ++ub_copied_;
            } else {   // arena full: this frame's ring buffers (the old blocks are still intact this frame), no record kept
                void* rv = nullptr;
                void* rf = nullptr;
                reserve_v(&rv);
                std::memcpy(rv, vblk, r->vv->ub_bytes);
                reserve_f(&rf);
                std::memcpy(rf, fblk, r->fv->ub_bytes);
                vblk = fblk = nullptr;
                keep = false;
                ++ub_full_;
            }
        }
        if (vblk) {
            sceGxmSetVertexDefaultUniformBuffer(ctx_, vblk);
            sceGxmSetFragmentDefaultUniformBuffer(ctx_, fblk);
        }
        vu_ok_ = fu_ok_ = false;   // the uniform reuse no longer describes the context's buffers
        set_stream(vb.mem);
        ++stats_.draws;
        ++draws_;
        ++ub_hits_;
        tris_ += it.index_count / 3;
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        if (ub_mode_ == 2 && keep) {
            Rec q = std::move(*r);
            q.vb = vblk;
            q.fb = fblk;
            q.w = w;
            rec_next_[cur_phase_].push_back(std::move(q));
        }
        return true;
    }

    SceGxmContext* ctx_ = nullptr;
    SceGxmRenderTarget* rt_ = nullptr;
    SceGxmShaderPatcher* patcher_ = nullptr;
    Block vdm_, vring_, fring_, fusse_, disp_[kMaxBufs], scene_, depth_, pbuf_, pvusse_, pfusse_;
    unsigned fusse_off_ = 0, pv_off_ = 0, pf_off_ = 0;
    void* host_mem_ = nullptr;
    SceGxmColorSurface disp_surf_[kMaxBufs] = {}, scene_surf_{};
    SceGxmSyncObject* sync_[kMaxBufs] = {};
    int nbufs_ = [] { const char* e = std::getenv("B3VITA_GXM_BUFS"); return e && *e ? std::clamp(std::atoi(e), 3, kMaxBufs) : 4; }();
    SceGxmDepthStencilSurface ds_{};
    SceGxmTexture scene_tex_{};
    int front_ = 0, back_ = 1;
    Prog mesh_v_, mesh_f_, car_v_, car_f_, fsq_v_, present_f_, spec_f_, clear_v_, clear_f_, copy_f_;
    SceGxmVertexProgram *mesh_vp_ = nullptr, *car_vp_ = nullptr, *fsq_vp_ = nullptr, *clear_vp_ = nullptr;
    std::map<std::uint64_t, SceGxmFragmentProgram*> fprogs_;
    Pool pool_;
    bool fixed_ok_ = false;
    Corner* corners_ = nullptr;
    std::uint16_t* tri_idx_ = nullptr;
    Tex white_;
    std::vector<Buf> buffers_;
    std::vector<Tex> textures_;
    unsigned epoch_ = 0;
    float line_width_ = 1.0f;
    Stats stats_;
    std::vector<unsigned long> shots_;
    std::vector<std::thread> shot_th_;   // the shots' writer (B3VITA_SHOT_ASYNC: one thread, a queue)
    std::mutex shot_mu_;
    std::condition_variable shot_cv_;
    std::deque<std::pair<std::string, std::vector<std::uint8_t>>> shot_q_;
    bool shot_quit_ = false;
    bool shot_dma_bad_ = false, shot_dma_checked_ = false;   // the DMA copy refused / its first copy checked
    std::uint64_t frames_ = 0, frame_draws_ = 0, draws_ = 0, last_draws_ = 0;
    std::uint64_t mipmapped_ = 0, tris_ = 0;
    // B3VITA_GXM_PROBE=1: the GPU's cost split (vertex / pixel work) by a mode switched every 300 frames
    const int probe_lvl_ = [] { const char* e = std::getenv("B3VITA_GXM_PROBE"); return e && *e ? std::atoi(e) : 0; }();
    const bool probe_ = probe_lvl_ == 1;
    // B3VITA_GXM_PROBE=2 (a measurement: the picture changes): 300-frame windows in turn normal, no sky (phase 0), no
    // full-screen specular (2), no blended 3D (3), no effects (4), no post-fog items (5): each phase's GPU cost
    int skip_phase_ = -1;
    const char* probe3_text() const {
        static const char* const t[6] = {" [probe3: normal]", " [probe3: no 2D draws]", " [probe3: 2D textures white]", " [probe3: no upscale]",
                                         " [probe3: no x scale blend]", " [probe3: 2D unblended]"};
        return t[probe3_ % 6];
    }
    const char* probe2_text() const {
        switch (skip_phase_) {
            case 0: return " [probe2: no sky]";
            case 2: return " [probe2: no specular]";
            case 3: return " [probe2: no blended]";
            case 4: return " [probe2: no effects]";
            case 5: return " [probe2: no post-fog]";
            default: return " [probe2: normal]";
        }
    }
    int probe_mode_ = 0;
    // ---- The race's 3D by pass: B3VITA_GXM_PROBE=4 (a measurement; the picture changes) ------------------------------
    // From the first race frame (>= B3VITA_GXM_PROBE_RACE 3D draws, default 300, and a car), windows of B3VITA_GXM_PROBE_N
    // frames (default 16; the first 2 not counted) cycle through kP4Windows cuts, one log line per window.
    static constexpr int kP4Windows = 29;   // + 26 alpha-tested without discard, 27 alpha-tested white (discard kept), 28 PUNCH P only
                                            // + 14 ALATE off, 15 CARVAR off, 16 half triangles, 17 no small draws, 18 1/256 area, 19 cars without env pass,
                                            // 20 no blended car parts, 21 no cars beyond 15 m, 22 CARFAST off, 23 FOGALU off, 24 VTRIM off, 25 CARVV off
    const char* p4_name(int w) const {
        static const char* const t[kP4Windows] = {
            "normal", "no sky", "no full-screen specular", "no blended 3D", "no shadows / pre-fog effects", "no post-fog objects",
            "no particles / sparks / popcorn / coronas", "no cars", "no track instances (props)", "no alpha-tested draws",
            "no fog", "3D textures white", "quarter area", "sky early (B3VITA_GPU_SKYLATE off)",
            "alpha-tested in list order (B3VITA_GPU_ALATE off)", "car uber shader (B3VITA_GPU_CARVAR off)",
            "half the triangles (first half of each 3D draw)", "no 3D draws under 64 triangles",
            "3D at 1/256 area (vertex + draw cost, ~no pixels)", "cars without their env pass", "no blended car parts (glass, Fresnel / fade)",
            "no cars beyond 15 m", "car env polynomial off (B3VITA_GPU_CARFAST off)", "fog by its table (B3VITA_GPU_FOGALU off)",
            "mesh vertex outputs untrimmed (B3VITA_GPU_VTRIM off)", "car_v uber only (B3VITA_GPU_CARVV off)",
            gpu960_p4_name(26), gpu960_p4_name(27), gpu960_p4_name(28)};
        return t[w % kP4Windows];
    }
    const int p4_len_ = [] { const char* e = std::getenv("B3VITA_GXM_PROBE_N"); return e && *e ? std::max(6, std::atoi(e)) : 16; }();
    const int p4_min_ = [] { const char* e = std::getenv("B3VITA_GXM_PROBE_RACE"); return e && *e ? std::max(1, std::atoi(e)) : 300; }();
    // B3VITA_GXM_PROBE_FIRST=<w> (default 0): the cycle starts at window w
    const int p4_first_ = [] { const char* e = std::getenv("B3VITA_GXM_PROBE_FIRST"); return e && *e ? std::max(0, std::atoi(e)) % kP4Windows : 0; }();
    // B3VITA_GXM_PROBE_ALT=1: the windows alternate normal / a cut, so every cut has a normal window on each side
    const bool p4_alt_ = [] { const char* e = std::getenv("B3VITA_GXM_PROBE_ALT"); return e && *e == '1'; }();
    // B3VITA_GXM_PROBE_SET=<w>,<w>,...: only these cuts, alternating with normal windows
    const std::vector<int> p4_set_ = [] {
        std::vector<int> v;
        if (const char* e = std::getenv("B3VITA_GXM_PROBE_SET"))
            for (const char* q = e; *q;) {
                char* end = nullptr;
                const long w = std::strtol(q, &end, 10);
                if (end == q) break;
                if (w > 0 && w < kP4Windows) v.push_back(int(w));
                q = *end ? end + 1 : end;
            }
        return v;
    }();
    int p4_win(std::uint64_t g) const {
        if (!p4_set_.empty()) return g % 2 == 0 ? 0 : p4_set_[(g / 2) % p4_set_.size()];
        if (!p4_alt_) return int((g + std::uint64_t(p4_first_)) % kP4Windows);
        if (g % 2 == 0) return 0;
        const int f0 = p4_first_ > 0 ? p4_first_ - 1 : 0;
        return 1 + int((g / 2 + std::uint64_t(f0)) % std::uint64_t(kP4Windows - 1));
    }
    float p4_eye_[3] = {0, 0, 0};   // the frame's eye (window 21)
    int p4_filter_ = 0;         // 1 post-fog objects, 2 post-fog effects, 3 cars, 4 track instances, 5 alpha-tested
    int p4_slot_ = -1;           // this frame's accumulator slot (window % 3; -1: not counted)
    bool p4_sky_early_ = false;  // the window that turns sky-late off
    bool p4_started_ = false;
    std::uint64_t p4_n_ = 0, p4_printed_ = 0, p4_off_ = 0;   // race frames seen; windows printed; non-race frames in a row
    std::uint64_t p4_draws_[3] = {}, p4_tris_[3] = {}, p4_frames_[3] = {};
    std::uint64_t p4_rep_[3] = {};   // counted frames that repeat the previous frame's scene (scene_repeat_)
    bool p4_half_ = false;   // window 16 draws the first half of each 3D draw's triangles
    // ---- B3VITA_GPU_CLASSLOG=<n> (default 300 with B3VITA_GXM_PROBE=4, else 0) ----------------------------------------
    // Every n-th race frame, one line: the 3D draws, triangles and vertices (index range: an upper bound) by class, and the
    // draws by size. The list as given (the probe's cuts and the alpha-late order not applied).
    const int classlog_ = [] {
        const char* e = std::getenv("B3VITA_GPU_CLASSLOG");
        if (e && *e) return std::max(0, std::atoi(e));
        const char* p = std::getenv("B3VITA_GXM_PROBE");
        return p && std::atoi(p) == 4 ? 300 : 0;
    }();
    // Also on the race's first frames, plus "area by class" (screen area per class, before hidden-surface removal) and
    // "cars" (parts by distance band, the nearest 8 one by one). B3VITA_GPU_CLASSAREA=0: no area (reads every vertex).
    const bool classarea_ = [] { const char* e = std::getenv("B3VITA_GPU_CLASSAREA"); return !(e && *e == '0'); }();
    std::uint64_t cl_race_ = 0;
    // scene_sign() marks a frame whose camera and car placements equal the previous frame's (scene_repeat_): not a new race
    // frame for the class log (tagged "a repeat"); probe 4 counts them per window
    bool scene_repeat_ = false;
    std::uint64_t scene_sig_ = 0, cl_repeats_ = 0;
    void scene_sign(const FrameParams& fp, const Items& items) {
        std::uint64_t h = 1469598103934665603ull;
        auto mix = [&h](const void* p, std::size_t n) {
            const unsigned char* b = static_cast<const unsigned char*>(p);
            for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        mix(fp.view_proj, sizeof fp.view_proj);
        const std::uint64_t n = items.size();
        mix(&n, sizeof n);
        for (const DrawItem& it : items)
            if (it.shading == Shading::kCar) mix(&it.model[12], 3 * sizeof(float));
        scene_repeat_ = frames_ > 0 && h == scene_sig_;
        scene_sig_ = h;
    }
    double clip_area(const FrameParams& fp, const DrawItem& it) const {
        if (!classarea_ || it.shading == Shading::kSky || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return 0.0;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return 0.0;
        float M[16];   // column-major view_proj x model
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                float s = 0.0f;
                for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[c * 4 + k];
                M[c * 4 + r] = s;
            }
        const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const Vertex* vv = static_cast<const Vertex*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        double a = 0.0;
        for (std::uint32_t i = 0; i + 2 < it.index_count; i += 3) {
            float sx[3], sy[3];
            bool ok = true;
            for (int j = 0; j < 3 && ok; ++j) {
                const std::uint32_t q = x[i + std::uint32_t(j)];
                if (q >= nv) { ok = false; break; }
                const float* p = vv[q].pos;
                const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
                if (!(cw > 1e-3f)) { ok = false; break; }
                sx[j] = std::clamp(cx / cw, -1.0f, 1.0f);
                sy[j] = std::clamp(cy / cw, -1.0f, 1.0f);
            }
            if (ok) a += 0.5 * std::fabs(double((sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0])));
        }
        return a / 4.0;
    }
    void class_log(const FrameParams& fp, const Items& items) {
        static const char* const kName[8] = {"track", "instances", "lines", "sky", "blended track", "cars", "effects", "post-fog"};
        std::uint64_t d[8] = {}, t[8] = {}, v[8] = {}, sd[5] = {}, st[5] = {};
        double ar[8] = {};
        std::size_t n3d = 0;
        bool car = false;
        for (const DrawItem& it : items) if (!it.overlay) { ++n3d; car = car || it.shading == Shading::kCar; }
        if (n3d < std::size_t(p4_min_) || !car) return;
        const bool rep = scene_repeat_;   // a repeat is not a new race frame
        if (rep) ++cl_repeats_;
        const std::uint64_t rf = rep ? cl_race_ : ++cl_race_;
        static const std::uint64_t kStart[] = {1, 10, 20, 30, 45, 60, 75, 90, 120, 150, 180};
        bool at_start = false;
        for (std::uint64_t s : kStart) at_start = at_start || (!rep && rf == s);
        if (!at_start && frames_ % std::uint64_t(classlog_) != 0) return;
        if (rep) std::printf("[b3gfx] class log (gpu12) frame %llu: a repeat of the previous frame's scene (race frame %llu; %llu repeats so far)\n",
                             (unsigned long long)frames_, (unsigned long long)rf, (unsigned long long)cl_repeats_);
        // The cars by distance band (< 8, < 15, < 30, >= 30 m) and one by one
        struct CarRow { float key[3]; float dist; std::uint64_t d, t, b; double a; };
        std::vector<CarRow> carrows;
        std::uint64_t bc[4] = {}, bd[4] = {}, bt[4] = {}, bb[4] = {};
        double ba[4] = {};
        for (const DrawItem& it : items) {
            if (it.overlay || !it.index_count || it.indices >= buffers_.size()) continue;
            int c = 0;
            if (it.post_fog) c = 7;
            else if (it.effect) c = 6;
            else if (it.shading == Shading::kCar) c = 5;
            else if (it.shading == Shading::kSky) c = 3;
            else if (is_line(it)) c = 2;
            else if (it.blend == Blend::kAlpha) c = 4;
            else if (it.instance[3] >= 0.0f) c = 1;
            const std::uint64_t tr = it.index_count / 3;
            ++d[c];
            t[c] += tr;
            const Buf& ib = buffers_[it.indices];
            if (std::size_t(it.first_index + it.index_count) * 4 <= ib.cap) {
                const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
                std::uint32_t lo = 0xFFFFFFFFu, hi = 0;
                for (std::uint32_t i = 0; i < it.index_count; ++i) { lo = std::min(lo, x[i]); hi = std::max(hi, x[i]); }
                v[c] += hi - lo + 1;
            }
            const int b = tr < 16 ? 0 : tr < 64 ? 1 : tr < 256 ? 2 : tr < 1024 ? 3 : 4;
            ++sd[b];
            st[b] += tr;
            const double a = clip_area(fp, it);
            ar[c] += a;
            if (c == 5) {
                const float dx = it.model[12] - fp.eye[0], dy = it.model[13] - fp.eye[1], dz = it.model[14] - fp.eye[2];
                const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                const int band = dist < 8.0f ? 0 : dist < 15.0f ? 1 : dist < 30.0f ? 2 : 3;
                const bool bl = car_blended(it);
                ++bd[band];
                bt[band] += tr;
                bb[band] += bl;
                ba[band] += a;
                const float* key = it.car().view_dir;
                CarRow* row = nullptr;
                for (CarRow& r : carrows) if (std::memcmp(r.key, key, sizeof r.key) == 0) { row = &r; break; }
                if (!row) {
                    carrows.push_back(CarRow{{key[0], key[1], key[2]}, dist, 0, 0, 0, 0.0});
                    row = &carrows.back();
                    ++bc[band];
                }
                row->dist = std::min(row->dist, dist);
                ++row->d;
                row->t += tr;
                row->b += bl;
                row->a += a;
            }
        }
        std::string line;
        char buf[200];
        for (int c = 0; c < 8; ++c) {
            std::snprintf(buf, sizeof buf, "%s%s %llu d %.1f k t %.1f k v", c ? "; " : "", kName[c], (unsigned long long)d[c], double(t[c]) / 1e3, double(v[c]) / 1e3);
            line += buf;
        }
        std::printf("[b3gfx] draw classes (gpu9) frame %llu (race frame %llu): %s | by size: <16 %llu (%.1f k t), <64 %llu (%.1f k), <256 %llu (%.1f k), <1024 %llu (%.1f k), >=1024 %llu (%.1f k)\n",
                    (unsigned long long)frames_, (unsigned long long)rf, line.c_str(), (unsigned long long)sd[0], double(st[0]) / 1e3, (unsigned long long)sd[1], double(st[1]) / 1e3,
                    (unsigned long long)sd[2], double(st[2]) / 1e3, (unsigned long long)sd[3], double(st[3]) / 1e3, (unsigned long long)sd[4], double(st[4]) / 1e3);
        if (classarea_) {
            line.clear();
            for (int c = 0; c < 8; ++c) {
                if (c == 3) std::snprintf(buf, sizeof buf, "; sky -");
                else std::snprintf(buf, sizeof buf, "%s%s %.2f", c ? "; " : "", kName[c], ar[c]);
                line += buf;
            }
            std::printf("[b3gfx] area by class (gpu11) race frame %llu: %s screens (before hidden-surface removal)\n", (unsigned long long)rf, line.c_str());
        }
        std::sort(carrows.begin(), carrows.end(), [](const CarRow& x, const CarRow& y) { return x.dist < y.dist; });
        static const char* const kBand[4] = {"<8 m", "<15 m", "<30 m", ">=30 m"};
        line.clear();
        for (int k = 0; k < 4; ++k) {
            std::snprintf(buf, sizeof buf, "%s%s %llu cars %llu d %.1f k t %llu blended %.2f scr", k ? "; " : "", kBand[k], (unsigned long long)bc[k],
                          (unsigned long long)bd[k], double(bt[k]) / 1e3, (unsigned long long)bb[k], ba[k]);
            line += buf;
        }
        line += " | nearest:";
        for (std::size_t k = 0; k < carrows.size() && k < 8; ++k) {
            const CarRow& r = carrows[k];
            std::snprintf(buf, sizeof buf, "%s %.1f m %llu d %.1f k t %llu b %.2f scr", k ? ";" : "", double(r.dist), (unsigned long long)r.d, double(r.t) / 1e3,
                          (unsigned long long)r.b, r.a);
            line += buf;
        }
        std::printf("[b3gfx] cars (gpu11) race frame %llu: %zu cars, %llu draws | %s\n", (unsigned long long)rf, carrows.size(), (unsigned long long)d[5], line.c_str());
        if (classarea_) aopq3_census(fp, items, rf);   // (b3gfx_gxm_gpu960.inc)
        if (classarea_) g15_census(fp, items, rf);     // (b3gfx_gxm_gpu15.inc, B3VITA_GPU_TEXCENSUS)
        if (classarea_) g19_census(fp, items, rf);     // (b3gfx_gxm_gpu19.inc): the off-frame draws by class
    }
    static bool car_blended(const DrawItem& it) {   // a car part drawn blended (the CAROPQ test fails)
        const CarParams& c = it.car();
        return c.alpha_as || c.fix != 128.0f || c.fade != 1.0f;
    }
    bool p4_skip(const DrawItem& it) const {
        switch (p4_filter_) {
            case 7: return it.shading == Shading::kCar && car_blended(it);   // window 20
            case 8: {   // window 21, car parts whose origin is over 15 m from the eye
                if (it.shading != Shading::kCar) return false;
                const float dx = it.model[12] - p4_eye_[0], dy = it.model[13] - p4_eye_[1], dz = it.model[14] - p4_eye_[2];
                return dx * dx + dy * dy + dz * dz > 225.0f;
            }
            case 1: return it.post_fog && !it.effect;
            case 2: return it.post_fog && it.effect;
            case 3: return it.shading == Shading::kCar;
            case 4: return it.shading == Shading::kTrack && it.instance[3] >= 0.0f && !it.effect && !it.post_fog;
            case 6: return it.index_count < 192 && !it.effect && !it.post_fog && it.shading != Shading::kSky;   // draws under 64 triangles
            case 5: {   // draw_item's alpha-test choice (before the AOPQ proof)
                const unsigned test = it.gs_test;
                if (it.shading == Shading::kCar || is_line(it)) return false;
                if (it.shading == Shading::kSimple) return it.blend == Blend::kAlphaTest && it.alpha_ref > 0.0f;
                return (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1;
            }
            default: return false;
        }
    }
    void p4_print(std::uint64_t g) {   // window g's line (its slot g % 3), then the slot is free
        const int sl = int(g % 3);
        char part[2][64];
        for (int i = 0; i < 2; ++i) {
            const std::uint64_t ns = p4acc_[sl][i].ns.exchange(0), n = p4acc_[sl][i].n.exchange(0), mx = p4acc_[sl][i].max.exchange(0);
            if (n) std::snprintf(part[i], sizeof part[i], "%.2f ms (max %.1f, %u)", double(ns) / double(n) / 1e6, double(mx) / 1e6, unsigned(n));
            else std::snprintf(part[i], sizeof part[i], "-");
        }
        const double fr = p4_frames_[sl] ? double(p4_frames_[sl]) : 1.0;
        std::printf("[b3gfx] probe4 (gpu7, race) window %llu (cycle %llu) %2d %s: 3D %s, present %s; %.0f draws, %.1f k triangles a frame "
                    "(%llu frames counted, %llu of them repeats of the previous frame's scene; frame %llu)\n",
                    (unsigned long long)g, (unsigned long long)(g / kP4Windows), p4_win(g), p4_name(p4_win(g)), part[0], part[1],
                    double(p4_draws_[sl]) / fr, double(p4_tris_[sl]) / fr / 1e3, (unsigned long long)p4_frames_[sl],
                    (unsigned long long)p4_rep_[sl], (unsigned long long)frames_);
        p4_draws_[sl] = p4_tris_[sl] = p4_frames_[sl] = p4_rep_[sl] = 0;
        p4_printed_ = g + 1;
    }
    void probe4_frame(const FrameParams& fp, const Items& items) {
        for (int k = 0; k < 3; ++k) p4_eye_[k] = fp.eye[k];   // window 21's distances
        probe_mode_ = 0;
        skip_phase_ = -1;
        p4_filter_ = 0;
        p4_sky_early_ = false;
        alate_force_off_ = carvar_force_off_ = false;
        p4_half_ = false;
        p4_car_noenv_ = carfast_force_off_ = false;
        fogalu_force_off_ = false;
        vtrim_force_off_ = carvv_force_off_ = false;
        p4_nodiscard_ = p4_atwhite_ = p4_ponly_ = false;
        p4_slot_ = -1;
        std::size_t n3d = 0;
        bool car = false;
        for (const DrawItem& it : items)
            if (!it.overlay) {
                ++n3d;
                car = car || it.shading == Shading::kCar;
            }
        if (n3d < std::size_t(p4_min_) || !car) {
            // after the race: the last window's line once its GPU samples are in
            if (p4_n_ && ++p4_off_ == 4) {
                const std::uint64_t last = (p4_n_ - 1) / std::uint64_t(p4_len_);
                if (p4_printed_ <= last) p4_print(last);
            }
            return;
        }
        p4_off_ = 0;
        if (!p4_started_) {
            p4_started_ = true;
            std::printf("[b3gfx] probe4 (gpu7, B3VITA_GXM_PROBE=4): race view from frame %llu (%zu 3D draws, a car): %d windows of %d frames "
                        "(first 2 not counted), cycling from here\n",
                        (unsigned long long)frames_, n3d, kP4Windows, p4_len_);
        }
        const std::uint64_t f = p4_n_++, g = f / std::uint64_t(p4_len_);
        const int idx = int(f % std::uint64_t(p4_len_)), win = p4_win(g);
        if (idx == 0) {   // the slot after this one is cleared for the next window (it held window g - 2, printed)
            const int nx = int((g + 1) % 3);
            for (Part& x : p4acc_[nx]) { x.ns = 0; x.n = 0; x.max = 0; }
            p4_draws_[nx] = p4_tris_[nx] = p4_frames_[nx] = p4_rep_[nx] = 0;
        }
        if (idx == 4 && g > 0 && p4_printed_ <= g - 1) p4_print(g - 1);
        static const int kSkip[kP4Windows] = {-1, 0, 2, 3, 4, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                              -1, -1, -1};
        static const int kFilter[kP4Windows] = {0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 7, 8, 0, 0, 0, 0, 0, 0, 0};
        static const int kMode[kP4Windows] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 1, 0, 0, 0, 0, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        skip_phase_ = kSkip[win];
        p4_filter_ = kFilter[win];
        probe_mode_ = kMode[win];
        p4_sky_early_ = win == 13;
        alate_force_off_ = win == 14;
        carvar_force_off_ = win == 15;
        p4_half_ = win == 16;
        p4_car_noenv_ = win == 19;
        carfast_force_off_ = win == 22;
        fogalu_force_off_ = win == 23;
        vtrim_force_off_ = win == 24;
        carvv_force_off_ = win == 25;
        p4_nodiscard_ = win == 26;
        p4_atwhite_ = win == 27;
        p4_ponly_ = win == 28;
        if (idx >= 2) p4_slot_ = int(g % 3);
    }
    // ---- B3VITA_GPU_SKYLATE (default 1; under B3VITA_GXM_FAST) --------------------------------------------------------
    // The sky is drawn after the opaque phase's leading run of plain opaque draws instead of first, so its blended cloud
    // layers are not shaded under the whole world. Exact: the sky is at depth 0 (= the clear) and tests GEQUAL, so it lands
    // exactly where no earlier draw wrote depth.
    const int skylate_ = [] { const char* e = std::getenv("B3VITA_GPU_SKYLATE"); return e && *e ? std::atoi(e) : 1; }();
    bool sky_force_off_ = false;   // the self-test's reference
    std::uint64_t sky_run_ = 0, sky_p1_ = 0, sky_moved_ = 0, sky_scenes_ = 0;
    unsigned sky_runs_ = 0, sky_bad_ = 0;
    bool sky_late_on() const { return skylate_ > 0 && fast_ && !sky_force_off_ && !p4_sky_early_; }
    static bool sky_late_plain(const DrawItem& it) {   // a phase-1 draw that neither blends nor reads the frame
        return it.shading != Shading::kCar && !is_line(it) && it.blend != Blend::kAlpha && !it.effect && !it.post_fog && !it.overlay;
    }
    // ---- B3VITA_GPU_ALATE (60 mode default; under B3VITA_GXM_FAST) -----------------------------------------------------
    // The opaque phase's alpha-tested (discard) draws are held to the end of their run of plain draws, so hidden-surface
    // removal is not broken by each discard. Only coplanar ties can differ; the 30 FPS mode keeps list order.
    const int alate_ = [] { const char* e = std::getenv("B3VITA_GPU_ALATE"); return e && *e ? std::atoi(e) : (sixty_mode() ? 1 : 0); }();
    bool alate_force_off_ = false;   // the self-test's reference / probe 4's window
    std::vector<std::uint32_t> defer_;
    std::uint64_t alate_moved_ = 0, alate_scenes_ = 0;
    unsigned alate_runs_ = 0, alate_bad_ = 0, carvar_runs_ = 0, carvar_bad_ = 0, carfast_runs_ = 0, carfast_bad_ = 0;
    unsigned fogalu_runs_ = 0, fogalu_bad_ = 0;
    bool alate_on() const { return alate_ > 0 && fast_ && !alate_force_off_; }
    // draw_item's choice: the draw keeps its alpha test (a discard) after the AOPQ proof (the same tests, no counters)
    bool item_discards(const DrawItem& it) {
        if (it.overlay || it.shading == Shading::kCar || is_line(it)) return false;
        const int model = int(it.shading);
        const unsigned test = it.gs_test;
        const float aref = it.blend == Blend::kAlphaTest ? it.alpha_ref : 0.0f;
        const bool atest = model == 0 ? aref > 0.0f : model <= 2 ? (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1 : false;
        if (!atest) return false;
        if (!(aopq_ && fast_)) return true;
        const bool game = it.shading != Shading::kSimple;
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], game ? it.blend_fix : it.tint[3]};
        const float params[4] = {aref, it.lighting, 0.0f, float(model)};
        Tex& tx = probe_mode_ == 3 ? white_ : (it.texture < textures_.size() ? textures_[it.texture] : white_);
        const bool textured = (model == 1 || model == 2) && it.textured;
        if (rd_scope_) return !rd_atest_rec(it, model, test, textured, tx, tint, params);   // (B3VITA_GXM_REC_DEDUP): its answer kept
        return !atest_passes(it, model, test, textured, tx, tint, params);
    }
#include "b3gfx_gxm_punch.inc"   // the alpha-tested draws' punch pre-pass and order
#include "b3gfx_gxm_gpu960.inc"  // the A/B harness, PUNCH 3, the census, PALMIP, MIPNEAREST
#include "b3gfx_gxm_atsplit.inc"  // the alpha-tested draws split by triangle (B3VITA_GPU_ATSPLIT)
#include "b3gfx_gxm_gpu14.inc"    // the varyings iterated in half precision (B3VITA_GPU_HVARY)
#include "b3gfx_gxm_gpu16.inc"    // the car env per vertex (B3VITA_GPU_CARVENV), the blurred frame's one 3D scene (B3VITA_GPU_BLURONE)
#include "b3gfx_gxm_gpu15.inc"    // the texture census, the start texture bench, MIP1 (B3VITA_GPU_TEXCENSUS / TEXBENCH / MIP1)
#include "b3gfx_gxm_gpu18.inc"    // the fragment programs' cuts, exact (B3VITA_GPU_SHCUT)
#include "b3gfx_gxm_gpu19.inc"    // the draws beyond the frame, counted by class and left out (B3VITA_GXM_OFFCULL)
#include "b3gfx_gxm_recdedup.inc"  // the recording's exact cuts (B3VITA_GXM_REC_DEDUP)
#include "b3gfx_gxm_crashgpu.inc"  // the crash frame's GPU by class (B3VITA_GPU_CRASHSPLIT), the effects' discard cut (B3VITA_GPU_FXNODISC)
#include "b3gfx_gxm_gpuvx.inc"     // the crash frame's vertex side (VEXPOSE, CRASHSPLIT_VONLY, VCENSUS, CARZ0, MSFLUSH_PHASE)
#include "b3gfx_gxm_propcard.inc"  // alpha-tested instanced cards left out by depth / fog / density (B3NATIVE_PROP_CARD_*; options, not exact)
#include "b3gfx_gxm_rlimit.inc"    // alpha-kept blends RGB only (B3VITA_GPU_SPEC_RGB / LINE_RGB), the 300-frame block deferred (B3VITA_STATS_DEFER)
#include "b3gfx_gxm_fxhalf.inc"    // the crash's post-fog effects at 1/2 size, composited (B3NATIVE_FX_HALFRES; optional, not exact)
#include "b3gfx_gxm_popgpu.inc"    // the crash debris sprites expanded on the GPU (B3NATIVE_POPCORN_GPU; optional, not exact)
#include "b3gfx_gxm_hudtrim.inc"   // the HUD's blended draws clipped to their textures' non-zero alpha (B3VITA_GPU_HUDTRIM)
#include "b3gfx_gxm_blurring.inc"  // the blurred present's copy as centre (copy_f) + ring (copy_blur_f) (B3VITA_GPU_BLURRING)
#include "b3gfx_gxm_dtrg.inc"      // the specular census (B3VITA_GPU_SPEC_CENSUS), the specular depth-tested (B3VITA_GPU_SPEC_DEPTH)
    bool in_scene_ = false;
    std::uint64_t cpu_ns_ = 0, wait_ns_ = 0;   // the 300-frame window's CPU time in draw_frame and the display-queue wait
    // B3VITA_GPU_TIME=<n>: the GPU's own time, every n-th frame (0: off)
    const int gpu_every_ = [] { const char* e = std::getenv("B3VITA_GPU_TIME"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::uint64_t gpu_ns_ = 0;
    unsigned gpu_n_ = 0;

    // ---- The 3D at a lower size (60 FPS mode) ----
    // B3VITA_3D_SCALE=<width> (320..959; height keeps the aspect) is read only with B3NATIVE_PRESENT=60, default 960
    // (full size); 0 or 960: full size. The 30 FPS modes always draw at 960 x 544.
    const int low_w_ = [] {
        const char* pm = std::getenv("B3NATIVE_PRESENT");
        if (!(pm && std::strcmp(pm, "60") == 0)) return 0;
        const int w = res3d_env_w();   // unset = 960 (full size: b3gfx_gxm_full.inc)
        return w >= 320 && w < kW ? (w & ~7) : 0;
    }();
    struct Low {
        int w = 0, h = 0;
        bool ok = false;
        SceGxmRenderTarget* rt = nullptr;
        Block col, depth;
        SceGxmColorSurface surf{};
        SceGxmDepthStencilSurface ds{};
        SceGxmTexture tex{};
        bool tiled = false;
    } low_;
    std::uint64_t low_frames_ = 0;
    // ---- B3VITA_GPU_O5 (60 mode): the merged present drawn at 720 x 408 into the display buffer, scaled up by the display ----
    // Not exact (the HUD's resolution). Non-low frames present at 960. If the display refuses the buffer the run goes back
    // to the 960 merged present.
    static constexpr unsigned kO5Pitch = 768;
    // Default on in the 60 mode (it acts only with the 720 low-size 3D, so the 30 mode is unchanged); B3VITA_GPU_O5=0 / 1 decides
    const bool o5_ = [] { const char* e = std::getenv("B3VITA_GPU_O5"); return e && *e ? *e == '1' : true; }();
    bool o5_ready_ = false;
    bool disp_small_[kMaxBufs] = {};
    SceGxmRenderTarget* o5_rt_ = nullptr;
    SceGxmColorSurface o5_surf_[kMaxBufs] = {};
    std::uint64_t o5_frames_ = 0;
    bool o5_on() const { return o5_ready_ && !g_o5_refused.load(std::memory_order_relaxed); }
    void make_o5() {
        if (!o5_ || !low_.ok) return;
        if (low_.w != 720 || low_.h != 408) {
            std::printf("[b3gfx] S84 O5: the 3D is %dx%d, not 720x408 (a display size): off\n", low_.w, low_.h);
            return;
        }
        SceGxmRenderTargetParams rp{};
        rp.width = 720;
        rp.height = 408;
        rp.scenesPerFrame = 1;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        if (create_rt(rp, &o5_rt_, "720x408 present") < 0) {
            std::printf("[b3gfx] S84 O5: no render target: off\n");
            return;
        }
        for (int i = 0; i < nbufs_; ++i)
            if (sceGxmColorSurfaceInit(&o5_surf_[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                       SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, 720, 408, kO5Pitch, disp_[i].base) < 0) {
                std::printf("[b3gfx] S84 O5: no 720x408 surface: off\n");
                return;
            }
        o5_ready_ = true;
        std::printf("[b3gfx] S84 O5 (B3VITA_GPU_O5): race frames presented at 720x408 (pitch %u), scaled up by the display\n", kO5Pitch);
    }
    // ---- The 720 one-scene frame (B3VITA_GPU_O5ONE, default 1; acts only with O5) ------------------------------------
    // The 3D, the rest of the 2D stage and the present in one scene straight into the display buffer (no 720 store / copy).
    // B3VITA_GPU_O5ONE_VERIFY (default 1) compares the first frame both ways offscreen; any difference keeps two scenes.
    // Not with B3VITA_GXM_FRAMEUB=1 or without the frame-level 2D classify.
    const int o5one_ = [] { const char* e = std::getenv("B3VITA_GPU_O5ONE"); return e && *e ? std::atoi(e) : 1; }();
    const int o5one_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_O5ONE_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 1; }();
    int o5one_state_ = 0;   // 0 not checked yet, 1 checked identical, 2 off (a difference / no offscreen target)
    unsigned o5one_runs_ = 0, o5one_bad_ = 0, o5one_tries_ = 0;
    std::uint64_t o5one_frames_ = 0;
    // The frame both ways at low_.w x low_.h offscreen (not live: no notifications); true: this frame may go as one scene
    bool o5one_check(const FrameParams& fp, const Items& items) {
        if (o5one_verify_ == 0) {   // (no check asked: on unchecked)
            o5one_state_ = 1;
            return true;
        }
        if (o5one_runs_ == 0 && o5one_tries_ == 0) release_all_offscreen();   // the self-tests' targets, once
        Off* o = offscreen_target(low_.w, low_.h);
        if (!o) {
            if (++o5one_tries_ >= 3 && o5one_state_ == 0) {
                o5one_state_ = 2;
                std::printf("[b3gfx] WP-A O5 one-scene check (B3VITA_GPU_O5ONE_VERIFY) frame %llu: NOT CHECKED (no offscreen target): O5's two scenes kept\n",
                            (unsigned long long)frames_);
                std::fflush(stdout);
            }
            return o5one_state_ == 1;
        }
        const int w = low_.w, h = low_.h;
        const std::size_t bytes = std::size_t(o->stride) * std::size_t(h) * 4;
        auto read = [&](std::vector<std::uint8_t>& out) {
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        const bool lp = live_pass_;
        live_pass_ = false;
        std::vector<std::uint8_t> ref, got;
        std::memset(o->out.base, 0x5A, bytes);
        scene_pass(low_.rt, &low_.surf, &low_.ds, w, h, fp, items, 1);   // the 3D scene, then the 2D + present scene
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        read(ref);
        std::memset(o->out.base, 0xA5, bytes);   // (a scene that wrote nothing cannot match)
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 4, nullptr, nullptr, fp.present_scale);   // the one scene
        sceGxmFinish(ctx_);
        read(got);
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        std::size_t differ = 0, rgb = 0;
        int maxd = 0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            const int d = std::abs(int(ref[i]) - int(got[i]));
            differ += d != 0;
            rgb += d != 0 && (i & 3) != 3;
            maxd = std::max(maxd, d);
        }
        ++o5one_runs_;
        if (differ) {
            ++o5one_bad_;
            o5one_state_ = 2;
        } else if (o5one_state_ == 0) o5one_state_ = 1;
        std::printf("[b3gfx] WP-A O5 one-scene check (B3VITA_GPU_O5ONE_VERIFY %d) frame %llu: %s (%zu bytes differ, %zu of them RGB, max %d; "
                    "%zu 2D draws, %zu at the 3D's end; %u of %u checks differed)%s\n",
                    o5one_verify_, (unsigned long long)frames_, differ ? "DIFFER" : "identical", differ, rgb, maxd, o2d_cover_.size(), low2d_n_,
                    o5one_bad_, o5one_runs_, o5one_state_ == 2 ? ": O5's two scenes kept for the run" : "");
        std::fflush(stdout);
        if (o5one_verify_ == 1) release_offscreen(w, h);   // the start check alone: its target back
        return o5one_state_ == 1;
    }
    // ---- sceGxmMidSceneFlush in scenes with 3D (B3VITA_GPU_MSFLUSH=<n>, default 128; 0 off) --------------------------
    // A flush hands the draws so far to the GPU so their vertex work overlaps the recording (latency, not throughput).
    // Default uniform buffers are preserved across it and the state cache is forgotten. Not 2D-only scenes, not FRAMEUB.
    // B3VITA_GPU_MSFLUSH_VERIFY (default 1): the first frame drawn offscreen with and without, compared byte for byte.
    const unsigned msf_n_env_ = [] { const char* e = std::getenv("B3VITA_GPU_MSFLUSH"); return e && *e ? unsigned(std::max(0, std::atoi(e))) : 128u; }();
    unsigned msf_n_ = msf_n_env_;   // the frame's (B3VITA_GPU_AB=MSFLUSH alternates it with 128)
    const int msf_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_MSFLUSH_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 1; }();
    int msf_state_ = 0;   // 0 not checked yet (the live scenes wait for the check), 1 checked, 2 off
    bool msf_off_ = false, msf_scene_ = false;
    std::uint64_t msf_at_ = 0, msf_count_ = 0, msf_last_ = 0, msf_err_ = 0, msf_next_ = 0;
    unsigned msf_runs_ = 0, msf_bad_ = 0, msf_tries_ = 0;
    void msf_tick() {
        WalkScope ws(this, kDspWMsf);
        if (draws_ - msf_at_ < msf_n_) return;
        msf_at_ = draws_;
        if (msf_state_ == 0 && live_pass_ && msf_verify_ > 0) return;   // (live flushes only after the check)
        if (!ta_kick(false)) return;   // (B3VITA_GPU_TA_GATE): held while the frame before is on the GPU
        const int r = sceGxmMidSceneFlush(ctx_, SCE_GXM_MIDSCENE_PRESERVE_DEFAULT_UNIFORM_BUFFERS, nullptr, nullptr);
        if (r < 0) {
            ++msf_err_;
            if (msf_state_ != 2) {
                msf_state_ = 2;
                std::printf("[b3gfx] WP-A mid-scene flush refused (0x%08X): off\n", unsigned(r));
            }
            msf_scene_ = false;
            return;
        }
        ++msf_count_;
        gt_kick(false);   // (B3VITA_GPU_TRUE): vertex work kicked
        msfk_forget();   // state_forget(), or with B3VITA_GPU_MSF_KEEP only the uniform reuse
        st_reassert();   // PUNCH 3 exact: the stencil state set again
    }
    // ---- B3VITA_GPU_TA_GATE=<ms> (default 0): one frame on the GPU at a time while the GPU binds ---------------------
    // When the last finished frame's GPU busy is over <ms> and the previous frame's present is not done at this frame's
    // first kick, the frame's mid-scene flushes are skipped and its first EndScene waits (0.25 ms naps, at most 34 ms;
    // 3 timeouts turn the gate off). Only when work is handed to the GPU moves. Needs B3VITA_GPU_NOTIFY.
    const double ta_ms_ = [] { const char* e = std::getenv("B3VITA_GPU_TA_GATE"); return e && *e ? std::max(0.0, std::atof(e)) : 0.0; }();
    std::atomic<std::uint64_t> ta_busy_ns_{0};   // (gpu_watch) the last finished frame's busy
    std::uint64_t ta_frame_ = ~0ull, ta_pk_ = 0, ta_pk_fr_ = ~0ull;   // (submitter) the frame decided; the last present's notification and frame
    bool ta_engaged_ = false, ta_open_ = true, ta_dead_ = false;
    unsigned ta_tout_run_ = 0;
    struct TaCnt {
        std::uint64_t frames = 0, bound = 0, gated = 0, skipped = 0, waited = 0, wait_ns = 0, wait_max = 0, timeouts = 0, nosig = 0;
        void add(const TaCnt& o) {
            frames += o.frames; bound += o.bound; gated += o.gated; skipped += o.skipped; waited += o.waited;
            wait_ns += o.wait_ns; wait_max = std::max(wait_max, o.wait_max); timeouts += o.timeouts; nosig += o.nosig;
        }
    } ta_w_, ta_t_;
    struct TaBusy { std::atomic<std::uint64_t> ns{0}, n{0}, max{0}; } ta_gb_[2], ta_gbt_[2];   // [0] gated frames, [1] the others (gpu_watch)
    void ta_present(std::uint64_t k) {   // (submitter) the frame's present EndScene carried notification k
        if (ta_ms_ <= 0.0 || !live_pass_) return;
        ta_pk_ = k;
        ta_pk_fr_ = frames_;
    }
    bool ta_prev_done() const {   // the frame before this one (frames_ - 1) done on the GPU
        if (std::max(g_frame_shown.load(std::memory_order_acquire), g_gpu_frame_done.load(std::memory_order_acquire)) >= frames_) return true;
        if (ta_pk_ && ta_pk_fr_ + 1 == frames_) {
            const unsigned v = gnote_[ta_pk_ % kNotes];
            return v == unsigned(ta_pk_) || (v > unsigned(ta_pk_) && v != 0);
        }
        return false;   // (no present of the frame before seen: the stamps above only)
    }
    // end: an EndScene (waits); else a mid-scene flush (false: skip it). true: the kick may go
    bool ta_kick(bool end) {
        if (ta_ms_ <= 0.0 || !live_pass_ || ta_dead_) return true;
        if (ta_frame_ != frames_) {   // the frame's first kick: decide
            ta_frame_ = frames_;
            ta_open_ = true;
            ta_engaged_ = false;
            ++ta_w_.frames;
            if (double(ta_busy_ns_.load(std::memory_order_relaxed)) > ta_ms_ * 1e6) {
                ++ta_w_.bound;
                if (!gpu_notify_ || !gnote_) ++ta_w_.nosig;
                else if (!ta_prev_done()) {
                    ta_engaged_ = true;
                    ta_open_ = false;
                    ++ta_w_.gated;
                }
            }
        }
        if (ta_open_) return true;
        if (ta_prev_done()) {
            ta_open_ = true;
            return true;
        }
        if (!end) {
            ++ta_w_.skipped;
            return false;
        }
        const std::uint64_t t0 = now_ns();
        bool ok = false;
        for (int i = 0; i < 136; ++i) {   // (0.25 ms naps, at most 34 ms)
            sceKernelDelayThread(250);
            if ((ok = ta_prev_done())) break;
        }
        const std::uint64_t w = now_ns() - t0;
        ++ta_w_.waited;
        ta_w_.wait_ns += w;
        ta_w_.wait_max = std::max(ta_w_.wait_max, w);
        ta_open_ = true;
        if (ok) ta_tout_run_ = 0;
        else {
            ++ta_w_.timeouts;
            if (++ta_tout_run_ >= 3) {
                ta_dead_ = true;
                std::printf("[b3gfx] RACE-2VB TA-GATE: 3 waits in a row ran out (34 ms; frame %llu): off for the run\n", (unsigned long long)frames_);
                std::fflush(stdout);
            }
        }
        return true;
    }
    void ta_note(std::uint64_t busy, bool gated) {   // (gpu_watch) a frame's busy: the gate's signal
        if (ta_ms_ <= 0.0) return;
        ta_busy_ns_.store(busy, std::memory_order_relaxed);
        for (TaBusy* b : {&ta_gb_[gated ? 0 : 1], &ta_gbt_[gated ? 0 : 1]}) {
            b->ns.fetch_add(busy, std::memory_order_relaxed);
            b->n.fetch_add(1, std::memory_order_relaxed);
            if (busy > b->max.load(std::memory_order_relaxed)) b->max.store(busy, std::memory_order_relaxed);
        }
    }
    void ta_line(bool at_exit) {
        if (ta_ms_ <= 0.0) return;
        ta_t_.add(ta_w_);
        const TaCnt& c = at_exit ? ta_t_ : ta_w_;
        TaBusy* bs = at_exit ? ta_gbt_ : ta_gb_;
        double bm[2], bx[2];
        unsigned long long bn[2];
        for (int i = 0; i < 2; ++i) {
            const std::uint64_t ns = at_exit ? bs[i].ns.load() : bs[i].ns.exchange(0), n = at_exit ? bs[i].n.load() : bs[i].n.exchange(0),
                                mx = at_exit ? bs[i].max.load() : bs[i].max.exchange(0);
            bm[i] = n ? double(ns) / double(n) / 1e6 : 0.0;
            bx[i] = double(mx) / 1e6;
            bn[i] = (unsigned long long)n;
        }
        std::printf("[b3gfx] RACE-2VB TA-GATE (B3VITA_GPU_TA_GATE %.1f ms; %s) frames %llu: GPU bound %llu (last busy over %.1f), gated %llu "
                    "(mid-scene flushes held %llu), waited at the EndScene %llu: %.2f ms a gated frame (max %.1f, timeouts %llu), no done signal %llu; "
                    "GPU busy gated frames %.2f ms (%llu, max %.1f), the others %.2f ms (%llu, max %.1f)%s\n",
                    ta_ms_, at_exit ? "at exit, since the start" : "the last 300 frames", (unsigned long long)c.frames, (unsigned long long)c.bound,
                    ta_ms_, (unsigned long long)c.gated, (unsigned long long)c.skipped, (unsigned long long)c.waited,
                    c.gated ? double(c.wait_ns) / double(c.gated) / 1e6 : 0.0, double(c.wait_max) / 1e6, (unsigned long long)c.timeouts,
                    (unsigned long long)c.nosig, bm[0], bn[0], bx[0], bm[1], bn[1], bx[1], ta_dead_ ? "; OFF (timeouts)" : "");
        std::fflush(stdout);
        ta_w_ = TaCnt{};
    }
    void msf_check(const FrameParams& fp, const Items& items) {
        std::size_t n3d = 0;   // (a frame with too few draws for a flush is not drawn twice: menus)
        for (const DrawItem& it : items) n3d += !it.overlay;
        if (n3d < std::size_t(msf_n_) * 2) return;
        std::vector<std::uint8_t> a, b;
        msf_off_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, a);
        msf_off_ = false;
        const std::uint64_t f0 = msf_count_;
        const bool d = draw_offscreen(kW, kH, fp, items, b);
        const std::uint64_t used = msf_count_ - f0;
        if ((c && d && used == 0 && msf_state_ != 2) || (!(c && d) && ++msf_tries_ < 3)) {   // (no flush in it / no target: 60 frames on)
            msf_next_ = frames_ + 60;
            return;
        }
        std::size_t differ = 0;
        for (std::size_t i = 0; c && d && i < a.size() && i < b.size(); ++i) differ += a[i] != b[i];
        if (msfk_verdict(c && d, differ, used)) return;   // a keep that differed is off; the flushes checked again
        ++msf_runs_;
        if (!(c && d) || differ || msf_state_ == 2) {
            ++msf_bad_;
            msf_state_ = 2;
        } else if (msf_state_ == 0) msf_state_ = 1;
        std::printf("[b3gfx] WP-A mid-scene flush check (B3VITA_GPU_MSFLUSH %u, _VERIFY %d) frame %llu: %llu flushes in the frame: %s (%zu bytes differ; "
                    "%u of %u checks bad)%s\n",
                    msf_n_, msf_verify_, (unsigned long long)frames_, (unsigned long long)used,
                    !(c && d) ? "NOT CHECKED" : differ ? "DIFFER" : msf_err_ ? "REFUSED" : "identical", differ, msf_bad_, msf_runs_,
                    msf_state_ == 2 ? ": flushes off" : "");
        std::fflush(stdout);
    }
    // ---- The 300-frame line (one scene, the flushes, the clocks read back) ----
    void wpa_line() {
        std::printf("[b3gfx] WP-A: O5 one scene (B3VITA_GPU_O5ONE %d) %llu of 300 frames, check %s; mid-scene flushes (B3VITA_GPU_MSFLUSH %u) "
                    "%.1f a frame, check %s%s; clocks ARM %d, bus %d, GPU %d, GPU crossbar %d MHz\n",
                    o5one_, (unsigned long long)o5one_frames_,
                    o5one_state_ == 1 ? "identical" : o5one_state_ == 2 ? "failed (two scenes)" : "pending", msf_n_,
                    double(msf_count_ - msf_last_) / 300.0, msf_state_ == 1 ? "identical" : msf_state_ == 2 ? "failed (off)" : "pending",
                    msf_err_ ? " (refused)" : "", scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
                    scePowerGetGpuXbarClockFrequency());
        o5one_frames_ = 0;
        msf_last_ = msf_count_;
    }
    void make_low() {
        Low& l = low_;
        l.w = dyn_make_w_ ? dyn_make_w_ : low_w_;   // (720 while dyn_make720 runs)
        l.h = (int(float(l.w) * float(kH) / float(kW) + 0.5f) + 1) & ~1;
        const unsigned stride = align_up(unsigned(l.w), 8u), RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        const unsigned dw = align_up(unsigned(l.w), SCE_GXM_TILE_SIZEX), dh = align_up(unsigned(l.h), SCE_GXM_TILE_SIZEY);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(l.w);
        rp.height = std::uint16_t(l.h);
        rp.scenesPerFrame = 1;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        GpuTag gt_mem1_low3d(kGpuTagLow3d);   // the census's tag
        auto block = [&](unsigned bytes, Block& b) {
            return gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, RW, b) || gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, b);
        };
        if (create_rt(rp, &l.rt, "3D low") < 0 || !block(4u * stride * unsigned(l.h), l.col) || !block(4u * dw * dh, l.depth)) {
            std::printf("[b3gfx] 3D at %dx%d: no target (full size instead)\n", l.w, l.h);
            return;
        }
        sceGxmColorSurfaceInit(&l.surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(l.w), unsigned(l.h), stride, l.col.base);
        sceGxmTextureInitLinear(&l.tex, l.col.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(l.w), unsigned(l.h), 0);
        sceGxmTextureSetMinFilter(&l.tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&l.tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&l.tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&l.tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        ds_init(&l.ds, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, dh, l.depth.base, true, &st_blk_low_);
        l.ok = true;
        std::printf("[b3gfx] 3D drawn at %dx%d, upscaled to %dx%d with the 2D at full size (sixty R5, B3VITA_3D_SCALE)\n", l.w, l.h, kW, kH);
        if (tiled_ > 0) low_tiled();
    }
    // B3VITA_GPU_TILED (default 1): the 60 mode's low-size 3D target and the GS frame in GXM's tiled layout (32 x 32 tiles):
    // whole-block stores and tile-local bilinear reads. A start check compares linear vs tiled; a difference keeps linear.
    // 2: on without the check; 0: linear.
    const int tiled_ = [] { const char* e = std::getenv("B3VITA_GPU_TILED"); return e && *e ? std::atoi(e) : 1; }();
    // A tiled twin of a linear w x h colour target (its render target `rt`, depth `ds`, the linear surface `lin` over
    // `lin_base` with rows of `ls` pixels): a new block, the tiled surface `ts` and texture `tt` (with `filter`, clamped),
    // checked unless tiled_ is 2. Returns 1 identical (tb, ts, tt made), -1 differ, -2 a call failed, 0 no memory.
    int tiled_twin(SceGxmRenderTarget* rt, SceGxmDepthStencilSurface* ds, int w, int h, SceGxmColorSurface* lin, const void* lin_base, unsigned ls,
                   SceGxmTextureFilter filter, Block& tb, SceGxmColorSurface& ts, SceGxmTexture& tt) {
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        const unsigned tw = align_up(unsigned(w), 32u), th = align_up(unsigned(h), 32u);
        GpuTag gt_mem1_tiled(kGpuTagTiled);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * tw * th, RW, tb) && !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * tw * th, RW, tb))
            return 0;
        int state = 0;
        if (sceGxmColorSurfaceInit(&ts, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_TILED, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), tw, tb.base) < 0 ||
            sceGxmTextureInitTiled(&tt, tb.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 0) < 0)
            state = -2;
        else {
            sceGxmTextureSetMinFilter(&tt, filter);
            sceGxmTextureSetMagFilter(&tt, filter);
            sceGxmTextureSetUAddrMode(&tt, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&tt, SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
        if (state == 0 && tiled_ == 2) state = 1;
        Block pb;
        if (state == 0 && gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * ls * unsigned(h), SCE_GXM_MEMORY_ATTRIB_READ, pb)) {
            std::uint32_t seed = 4242u;
            std::uint32_t* px = static_cast<std::uint32_t*>(pb.base);
            for (std::size_t i = 0; i < std::size_t(ls) * unsigned(h); ++i) {
                seed = seed * 1664525u + 1013904223u;
                px[i] = seed ^ (seed >> 13);
            }
            SceGxmTexture pt{};
            sceGxmTextureInitLinear(&pt, pb.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 0);
            sceGxmTextureSetUAddrMode(&pt, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&pt, SCE_GXM_TEXTURE_ADDR_CLAMP);
            // The layout is checked point-sampled (a texel-centre bilinear sample of a 720-wide texture is not exact); a bilinear
            // target gets its own off-centre check below, as the upscale samples it
            auto filt = [&](SceGxmTextureFilter f) {
                for (SceGxmTexture* t : {&pt, &tt}) {
                    sceGxmTextureSetMinFilter(t, f);
                    sceGxmTextureSetMagFilter(t, f);
                }
            };
            filt(SCE_GXM_TEXTURE_FILTER_POINT);
            float shift[2] = {0.0f, 0.0f};
            auto pass = [&](SceGxmColorSurface* cs, const SceGxmTexture* src) {   // src copied 1:1 into cs
                cur_w_ = w;
                cur_h_ = h;
                sceGxmBeginScene(ctx_, 0, rt, nullptr, nullptr, nullptr, cs, ds);
                state_forget();
                set_full_viewport();
                if (shift[0] != 0.0f || shift[1] != 0.0f)
                    sceGxmSetViewport(ctx_, w * 0.5f + shift[0], w * 0.5f, h * 0.5f + shift[1], -h * 0.5f, 0.0f, 1.0f);
                const float one[4] = {1, 0, 0, 0};
                fullscreen(copy_f_, BlendKey{}, "scale", one, src, false);
                sceGxmEndScene(ctx_, nullptr, nullptr);
                sceGxmFinish(ctx_);
                cur_w_ = kW;
                cur_h_ = kH;
            };
            auto read = [&](std::vector<std::uint8_t>& out) {   // the linear target's pixels
                out.resize(std::size_t(w) * unsigned(h) * 4);
                const std::uint8_t* q = static_cast<const std::uint8_t*>(lin_base);
                for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * unsigned(w) * 4, q + std::size_t(y) * ls * 4, std::size_t(w) * 4);
            };
            std::vector<std::uint8_t> ref, got;
            pass(lin, &pt);
            read(ref);
            pass(lin, &tt);   // (the linear target's texels replaced first: a tiled round trip that wrote nothing cannot match)
            pass(&ts, &pt);
            pass(lin, &tt);
            read(got);
            auto report = [&](const char* what) {   // the first difference and the count (for the log)
                std::size_t n = 0, first = ref.size();
                for (std::size_t i = 0; i < ref.size() && i < got.size(); ++i)
                    if (ref[i] != got[i]) { ++n; if (first == ref.size()) first = i; }
                std::printf("[b3gfx] tiled %dx%d (gpu4): %s check: %zu bytes differ, first at x %zu y %zu\n", w, h, what, n,
                            (first / 4) % std::size_t(w), (first / 4) / std::size_t(w));
            };
            state = ref == got ? 1 : -1;
            if (state < 0) report("point-sampled layout");
            if (state > 0 && filter == SCE_GXM_TEXTURE_FILTER_LINEAR) {   // (ts now holds pt's texels exactly)
                filt(SCE_GXM_TEXTURE_FILTER_LINEAR);
                shift[0] = 0.37f;
                shift[1] = 0.29f;
                pass(lin, &pt);
                read(ref);
                for (int y = 0; y < h; ++y) std::memset(static_cast<std::uint8_t*>(const_cast<void*>(lin_base)) + std::size_t(y) * ls * 4, 0xA5, std::size_t(w) * 4);
                pass(lin, &tt);
                read(got);
                if (ref != got) {
                    state = -3;
                    report("bilinear");
                }
            }
            filt(filter);
            gpu_free(pb);
        }
        if (state <= 0) gpu_free(tb);
        return state;
    }
    static const char* tiled_text(int state, int sw) {
        return sw == 2 && state > 0 ? "skipped (2)" : state > 0 ? "identical" : state == -1 ? "DIFFER" : state == -3 ? "DIFFER (bilinear only)" : state == -2 ? "NOT RUN (a call failed)" : "NOT RUN (no memory)";
    }
    void low_tiled() {
        Low& l = low_;
        Block tb;
        SceGxmColorSurface ts{};
        SceGxmTexture tt{};
        const int state = tiled_twin(l.rt, &l.ds, l.w, l.h, &l.surf, l.col.base, align_up(unsigned(l.w), 8u), SCE_GXM_TEXTURE_FILTER_LINEAR, tb, ts, tt);
        if (state > 0) {
            gpu_free(l.col);
            l.col = tb;
            l.surf = ts;
            l.tex = tt;
            l.tiled = true;
        }
        std::printf("[b3gfx] tiled 3D target (gpu3, B3VITA_GPU_TILED): start check %s: %s\n", tiled_text(state, tiled_), l.tiled ? "on" : "off (linear)");
        std::fflush(stdout);
    }
    // The GS frame (scene_surf_) tiled the same way (960 x 544 is 30 x 17 tiles: no padding)
    bool scene_tiled_ = false;
    void scene_tiled() {
        Block tb;
        SceGxmColorSurface ts{};
        SceGxmTexture tt{};
        const int state = tiled_twin(rt_, &ds_, kW, kH, &scene_surf_, scene_.base, kStride, SCE_GXM_TEXTURE_FILTER_POINT, tb, ts, tt);
        if (state > 0) {
            gpu_free(scene_);
            scene_ = tb;
            scene_surf_ = ts;
            scene_tex_ = tt;
            scene_tiled_ = true;
        }
        std::printf("[b3gfx] tiled GS frame (gpu3, B3VITA_GPU_TILED): start check %s: %s\n", tiled_text(state, tiled_), scene_tiled_ ? "on" : "off (linear)");
        std::fflush(stdout);
    }
#include "b3gfx_gxm_full.inc"   // the 60 mode's one-scene 960 frame, the size hook, P4 textures (b3gfx_gxm_full.inc)
#include "b3gfx_gxm_msaa.inc"   // the one-scene 960 frame multisampled (B3VITA_MSAA=2|4; optional, not exact)
#include "b3gfx_gxm_dynres.inc"   // the 3D size per frame, 960 <-> 720 (B3NATIVE_DYNRES)

    // ---- The GPU's time a frame (B3VITA_GPU_NOTIFY=0: off) -------------------------------------------------------------
    // Each live scene's EndScene carries a fragment notification; a thread in sceGxmNotificationWait stamps completions.
    // A frame's GPU time = completion - max(its 3D EndScene call, the previous completion); a scene's time likewise.
    static constexpr int kNotes = 64;
    static constexpr int kParts = 8;   // gpart_: 0 whole, 1 3D, 2 2D + upscale, 3 present, 4 vertex tail, 5 O5 one scene, 6 3D fragment after its vertex, 7 reprojected
    // B3VITA_GPU_VNOTE (default 1): a vertex notification on each live 3D scene (kind 4: the vertex / tiling work left at the
    // EndScene); its fragment time after that is kind 6. A vertex end already passed is stamped late (an upper bound).
    const bool vnote_ = [] { const char* e = std::getenv("B3VITA_GPU_VNOTE"); return !(e && *e == '0'); }();
    std::atomic<std::uint64_t> vnote_late_{0};
    // B3VITA_GPU_WAITPREV=1 (a measurement): frame N-2's present is waited for in the fence stage, so cmd_scene is the CPU's
    // recording alone and fence the GPU's back-pressure
    const bool waitprev_ = [] { const char* e = std::getenv("B3VITA_GPU_WAITPREV"); return e && *e == '1'; }();
    std::uint64_t present_k_[4] = {};
    bool live_pass_ = false;
    struct Part { std::atomic<std::uint64_t> ns{0}, n{0}, max{0}; } gpart_[kParts];
    Part p4acc_[3][2];   // probe 4: per window slot (window % 3), the 3D scene (or the whole scene) and the present
    bool gpu_notify_ = [] { const char* e = std::getenv("B3VITA_GPU_NOTIFY"); return !(e && *e == '0'); }();
    volatile unsigned int* gnote_ = nullptr;
    std::uint64_t g_submitted_n_ = 0, scene3d_end_ns_ = 0, gnote_ns_ = 0;
    unsigned gnote_n_ = 0;
    bool zbf_frame_ = false;   // draw_frame's frame is on the zoom-blur path (its present's Pending tagged)
    struct Pending { std::uint64_t k, call_ns, frame_ns; int kind; int p4 = -1; bool vfrag = false; std::uint8_t fk = 0; std::int8_t buf = -1; std::int8_t cg = -1; std::int8_t cgw = -1;   // cgw: the CRASHSPLIT_GV window
                     std::uint8_t ab = 0; std::uint32_t fr = 0;
                     std::uint64_t kick = 0, pre = 0; std::int8_t sl = -1; bool gc = false; bool zb = false; bool tg = false; };   // tg gated, zb zoom-blur frame, gc crash frame, sl scene label (-1: from kind), ab / fr A/B parity and frame, buf, fk frame kind, kick / pre (B3VITA_GPU_TRUE)
    // B3VITA_GPU_TRUE=1 (read-only timing): the GPU's own time a frame, by frame kind, as two bounds: "from the first kick"
    // (less the display wait and the idle gaps between scenes: an upper bound) and "scenes after their EndScene" (a lower
    // bound). B3VITA_DYNQ turns it on (its controller's signal, b3gfx_gxm_dynres.inc).
    const bool gtrue_ = [] {
        const char* e = std::getenv("B3VITA_GPU_TRUE");
        const char* q = std::getenv("B3VITA_DYNQ");
        return (e && *e == '1') || (q && (*q == '1' || *q == '2'));
    }();
    std::uint64_t gt_kick_ns_ = 0, gt_pre_ns_ = 0;   // (render / submitter thread)
    void gt_kick(bool notified) {   // before an EndScene / after a mid-scene flush of the live frame
        if (!gtrue_ || !live_pass_) return;
        const std::uint64_t t = now_ns();
        if (!gt_kick_ns_) gt_kick_ns_ = t;
        if (!notified && !gt_pre_ns_) gt_pre_ns_ = t;
    }
    static constexpr int kGbBinsT = 160;   // (= kGbBins below: gb_pct reads that many)
    struct GTrue {
        std::atomic<std::uint64_t> n{0}, kick{0}, chain{0}, old{0}, kmax{0}, cmax{0};
        std::atomic<std::uint32_t> hk[kGbBinsT] = {}, hc[kGbBinsT] = {};
    } gtrue_acc_[5];   // ([4] crash frames of any kind, beside their kind's row)
    void gtrue_add(int fk, std::uint64_t kick, std::uint64_t chain, std::uint64_t old) {   // (the GPU watch thread)
        GTrue& g = gtrue_acc_[fk];
        g.n.fetch_add(1, std::memory_order_relaxed);
        g.kick.fetch_add(kick, std::memory_order_relaxed);
        g.chain.fetch_add(chain, std::memory_order_relaxed);
        g.old.fetch_add(old, std::memory_order_relaxed);
        if (kick > g.kmax.load(std::memory_order_relaxed)) g.kmax.store(kick, std::memory_order_relaxed);
        if (chain > g.cmax.load(std::memory_order_relaxed)) g.cmax.store(chain, std::memory_order_relaxed);
        g.hk[std::min<std::uint64_t>(kick / 250000u, kGbBinsT - 1)].fetch_add(1, std::memory_order_relaxed);
        g.hc[std::min<std::uint64_t>(chain / 250000u, kGbBinsT - 1)].fetch_add(1, std::memory_order_relaxed);
    }
    void gtrue_line() {
        if (!gtrue_) return;
        static const char* const knames[5] = {"other", "tick", "in-between (whole)", "reprojected", "crash frames (any kind; also in their kind)"};
        char kt[5][300];
        bool any = false;
        for (int i = 0; i < 5; ++i) {
            GTrue& g = gtrue_acc_[i];
            const std::uint64_t n = g.n.exchange(0), k = g.kick.exchange(0), c = g.chain.exchange(0), o = g.old.exchange(0),
                                km = g.kmax.exchange(0), cm = g.cmax.exchange(0);
            std::uint32_t hk[kGbBinsT], hc[kGbBinsT];
            for (int b = 0; b < kGbBinsT; ++b) {
                hk[b] = g.hk[b].exchange(0);
                hc[b] = g.hc[b].exchange(0);
            }
            kt[i][0] = 0;
            if (!n) continue;
            any = true;
            const double dn = double(n);
            std::snprintf(kt[i], sizeof kt[i], " %s %u frames: from the first kick median %.2f / p95 %.2f / mean %.2f / max %.1f ms, scenes after "
                          "their EndScene median %.2f / p95 %.2f / mean %.2f / max %.1f ms, WP-A busy mean %.2f ms;", knames[i], unsigned(n),
                          gb_pct(hk, n, 0.5), gb_pct(hk, n, 0.95), double(k) / dn / 1e6, double(km) / 1e6, gb_pct(hc, n, 0.5),
                          gb_pct(hc, n, 0.95), double(c) / dn / 1e6, double(cm) / 1e6, double(o) / dn / 1e6);
        }
        if (any)
            std::printf("[b3gfx] WP-0 true GPU time (B3VITA_GPU_TRUE 1; no queue, no display wait, no idle between scenes; kick = upper, "
                        "scenes = lower bound):%s%s%s%s%s\n", kt[1], kt[2], kt[3], kt[0], kt[4]);
    }
    // The GPU by frame kind (b3rmark::g_kind: 0 other, 1 tick, 2 in-between whole, 3 reprojected): [kind][0] the frame,
    // [kind][1] its scenes' chained times. Also the GPU busy less the display-buffer wait, with a 0.25 ms histogram.
    static constexpr int kGbBins = 160;   // 0.25 ms bins up to 40 ms (the last: 40 ms and more)
    static_assert(kGbBins == kGbBinsT, "WP-0's histograms share gb_pct");
    struct GBusy {
        std::atomic<std::uint64_t> busy{0}, wait{0}, n{0}, waited{0}, known{0}, max{0};
        std::atomic<std::uint32_t> hist[kGbBins] = {};
    } gbusy_[4];
    void gbusy_add(int fk, std::uint64_t busy, std::uint64_t wait, bool known) {
        GBusy& g = gbusy_[fk];
        g.busy.fetch_add(busy, std::memory_order_relaxed);
        g.wait.fetch_add(wait, std::memory_order_relaxed);
        g.n.fetch_add(1, std::memory_order_relaxed);
        if (wait) g.waited.fetch_add(1, std::memory_order_relaxed);
        if (known) g.known.fetch_add(1, std::memory_order_relaxed);
        if (busy > g.max.load(std::memory_order_relaxed)) g.max.store(busy, std::memory_order_relaxed);
        g.hist[std::min<std::uint64_t>(busy / 250000u, kGbBins - 1)].fetch_add(1, std::memory_order_relaxed);
    }
    static double gb_pct(const std::uint32_t* h, std::uint64_t n, double q) {   // ms: the bin's top
        const std::uint64_t want = std::uint64_t(double(n) * q + 0.5);
        std::uint64_t c = 0;
        for (int i = 0; i < kGbBins; ++i)
            if ((c += h[i]) >= std::max<std::uint64_t>(want, 1)) return double(i + 1) * 0.25;
        return double(kGbBins) * 0.25;
    }
    void gbusy_line() {
        static const char* const knames[4] = {"other", "tick", "in-between (whole)", "reprojected"};
        char kt[4][200];
        bool any = false;
        for (int i = 0; i < 4; ++i) {
            GBusy& g = gbusy_[i];
            const std::uint64_t n = g.n.exchange(0), busy = g.busy.exchange(0), wait = g.wait.exchange(0), waited = g.waited.exchange(0),
                                known = g.known.exchange(0), mx = g.max.exchange(0);
            std::uint32_t h[kGbBins];
            for (int b = 0; b < kGbBins; ++b) h[b] = g.hist[b].exchange(0);
            kt[i][0] = 0;
            if (!n) continue;
            any = true;
            std::snprintf(kt[i], sizeof kt[i], " %s %u frames: busy %.2f ms (median %.2f, p95 %.2f, max %.1f), display wait %.2f ms a frame "
                          "(%u frames waited; %u of known buffer);", knames[i], unsigned(n), double(busy) / double(n) / 1e6,
                          gb_pct(h, n, 0.5), gb_pct(h, n, 0.95), double(mx) / 1e6, double(wait) / double(n) / 1e6, unsigned(waited), unsigned(known));
        }
        if (any) std::printf("[b3gfx] WP-A GPU busy (display wait apart; b3rmark::g_kind, notified):%s%s%s%s\n", kt[1], kt[2], kt[3], kt[0]);
    }
    Part gkind_[4][2];   // kind 3: the present (frame_ns: its 3D's end); p4: probe 4's slot; vfrag: a vertex notification (kind 4) just before it
    std::deque<Pending> g_pending_;
    std::mutex gmu_;
    std::condition_variable gcv_;
    bool g_stop_ = false;
    std::thread gpu_th_;
    struct DoneRing {   // single producer (the thread), single consumer (draw_frame)
        std::uint64_t v[64] = {};
        std::atomic<unsigned> head{0}, tail{0};
        void push(std::uint64_t x) {
            const unsigned h = head.load(std::memory_order_relaxed);
            if (h - tail.load(std::memory_order_acquire) >= 64) return;   // full: dropped
            v[h % 64] = x;
            head.store(h + 1, std::memory_order_release);
        }
        bool pop(std::uint64_t& x) {
            const unsigned t = tail.load(std::memory_order_relaxed);
            if (t == head.load(std::memory_order_acquire)) return false;
            x = v[t % 64];
            tail.store(t + 1, std::memory_order_release);
            return true;
        }
    } gpu_done_;
#include "b3gfx_gxm_menu60.inc"   // the menu movie's colour conversion on the GPU (B3NATIVE_MOVIE_GPUCSC)
#include "b3gfx_gxm_scenes60.inc"   // every live scene timed (B3VITA_GPU_SCENETIME), the blur's buffers in CDRAM (B3VITA_GXM_ZOOMBLUR_CDRAM)
    // B3VITA_GPU_WATCH=<core>:<priority> (default 3:64, the highest; "old": unpinned): a busy core would stamp completions
    // late. The thread only waits and stamps.
    void gpu_watch() {
        b3vita_thread_label("gpu_watch");
        {
            int core = 3, prio = 0x40;
            const char* e = std::getenv("B3VITA_GPU_WATCH");
            if (e && std::strcmp(e, "old") == 0) core = -1;
            else if (e && *e) std::sscanf(e, "%d:%d", &core, &prio);
            int rc_a = 0, rc_p = 0;
            if (core >= 0 && core <= 3)
                rc_a = sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, core == 0 ? SCE_KERNEL_CPU_MASK_USER_0
                                                                                   : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                                                                                   : core == 2 ? SCE_KERNEL_CPU_MASK_USER_2
                                                                                               : 0x00080000);
            if (core >= 0 && prio >= 64 && prio <= 191) rc_p = sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio);
            std::printf("[b3gfx] GPU watch thread (r9A, B3VITA_GPU_WATCH %s): core %d, priority 0x%X (affinity %s, priority %s)\n",
                        e && *e ? e : "3:64", core, unsigned(sceKernelGetThreadCurrentPriority()), rc_a < 0 ? "REFUSED" : "ok",
                        rc_p < 0 ? "REFUSED" : "ok");
            std::fflush(stdout);
        }
        std::uint64_t prev_done = 0, prev_any = 0, vdone = 0;
        std::uint64_t gt_chain = 0, gt_idle = 0;   // (B3VITA_GPU_TRUE): this frame's scenes so far
        bool gt_any = false;
        auto add = [this](int kind, std::uint64_t d) {
            Part& g = gpart_[kind];
            g.ns.fetch_add(d, std::memory_order_relaxed);
            g.n.fetch_add(1, std::memory_order_relaxed);
            if (d > g.max.load(std::memory_order_relaxed)) g.max.store(d, std::memory_order_relaxed);
        };
        for (;;) {
            Pending p;
            {
                std::unique_lock<std::mutex> lk(gmu_);
                gcv_.wait(lk, [this] { return g_stop_ || !g_pending_.empty(); });
                if (g_pending_.empty()) return;
                p = g_pending_.front();
                g_pending_.pop_front();
            }
            volatile unsigned int* a = gnote_ + (p.k % kNotes);
            SceGxmNotification n;
            n.address = a;
            n.value = unsigned(p.k);
            const bool passed = *a == unsigned(p.k);
            if (!passed) {
                // (a word already holding a later frame: this one was overwritten after a lag of kNotes frames; skip it)
                if (*a > unsigned(p.k) && *a != 0) {
                    prev_done = prev_any = vdone = 0;
                    if (sc_on_) sc_skip();
                    gt_chain = gt_idle = 0;
                    gt_any = false;
                    continue;
                }
                sceGxmNotificationWait(&n);
            }
            const std::uint64_t done = now_ns();
            if (p.kind == 4) {   // a 3D scene's vertex end (not in the fragment chain)
                if (done > p.call_ns) {
                    add(4, done - p.call_ns);
                    if (ab_on_) abw_tail_ += done - p.call_ns;
                }
                if (passed) vnote_late_.fetch_add(1, std::memory_order_relaxed);
                if (vx_on_) vx_vnote(passed, done, prev_any, p.call_ns);   // (B3VITA_GPU_VEXPOSE)
                vdone = done;
                continue;
            }
            if (sc_on_) sc_scene(p, done);   // every fragment completion on one timeline (b3gfx_gxm_scenes60.inc)
            if (p.kind == 8) continue;       // (the blur scenes: in no older timer)
            if (p.vfrag && vdone && prev_any) {   // its fragment work after its vertex end
                const std::uint64_t fs = std::max(vdone, prev_any);
                if (done > fs) {
                    add(6, done - fs);
                    if (ab_on_) abw_frag_ += done - fs;
                }
            }
            vdone = 0;
            const int fk = p.fk < 4 ? p.fk : 0;
            if (gtrue_) {   // this scene's chained time; the GPU's idle before its first kick (not the frame's first scene)
                const std::uint64_t ps = std::max(p.call_ns, prev_any);
                if (prev_any && done > ps) gt_chain += done - ps;
                const std::uint64_t k1 = p.pre ? std::min(p.pre, p.call_ns) : p.call_ns;
                if (gt_any && prev_any && k1 > prev_any) gt_idle += k1 - prev_any;
                gt_any = true;
            }
            if (p.kind == 3 || p.kind == 5 || p.kind == 7) {   // (5: the one scene is the frame; 7: the reprojected frame)
                {   // frame fr + 1 (draw_frame's frame id: frames_ is counted up after its scenes) done on the GPU
                    const std::uint64_t f1 = std::uint64_t(p.fr) + 1;
                    std::uint64_t was = g_gpu_frame_done.load(std::memory_order_relaxed);
                    while (f1 > was && !g_gpu_frame_done.compare_exchange_weak(was, f1, std::memory_order_release, std::memory_order_relaxed)) {}
                    g_gpu_done_ns[f1 % kFlipRing].store(done, std::memory_order_relaxed);   // the flip log's gd
                    g_gpu_done_fr[f1 % kFlipRing].store(f1, std::memory_order_release);
                }
                const std::uint64_t start = std::max(p.frame_ns, prev_done);
                if (prev_done && done > start) {
                    gpu_done_.push(done - start);
                    if (ab_on_) abw_frame(p.ab, p.fr, done - start);   // (B3VITA_GPU_AB)
                    Part& g = gkind_[fk][0];
                    g.ns.fetch_add(done - start, std::memory_order_relaxed);
                    g.n.fetch_add(1, std::memory_order_relaxed);
                    if (done - start > g.max.load(std::memory_order_relaxed)) g.max.store(done - start, std::memory_order_relaxed);
                    // The part spent waiting for the display buffer (let go of after the GPU could have started this scene)
                    std::uint64_t wt = 0;
                    if (p.buf >= 0 && p.buf < 8) {
                        const std::uint64_t fr = g_buf_free_ns[p.buf].load(std::memory_order_acquire);
                        const std::uint64_t ps = std::max(std::max(p.call_ns, prev_any), start);
                        if (fr > ps && fr < done) wt = fr - ps;
                    }
                    gbusy_add(fk, done - start - wt, wt, p.buf >= 0);
                    cg_add(p.cg, p.cgw, done - start - wt);   // (B3VITA_GPU_CRASHSPLIT)
                    if (vx_on_) vx_frame(done - start - wt, p.gc);   // (B3VITA_GPU_VEXPOSE)
                    std::uint64_t dq_gt = 0;   // the frame's true GPU time and flags (1 measured, 2 GPU-bound)
                    unsigned dq_fl = 0;
                    if (gtrue_) {   // from the frame's first kick (not before the previous frame's present done)
                        const std::uint64_t ks = std::max(p.kick ? p.kick : start, prev_done);
                        const std::uint64_t span = done > ks ? done - ks : 0, cut = wt + gt_idle;
                        gtrue_add(fk, span > cut ? span - cut : 0, gt_chain > wt ? gt_chain - wt : 0, done - start - wt);
                        if (p.gc) gtrue_add(4, span > cut ? span - cut : 0, gt_chain > wt ? gt_chain - wt : 0, done - start - wt);
                        dq_gt = span > cut ? span - cut : 0;
                        // GPU-bound: the frame's first kick came while the GPU still had the previous frame, and no idle gap between its scenes
                        dq_fl = 1u | (p.kick && p.kick < prev_done && gt_idle < dq_idle_ns_ ? 2u : 0u) | (p.zb ? 4u : 0u);   // (4: zoom blur)
                    }
                    dyn_note(p.k, p.kind, done - start - wt, dq_gt, dq_fl);   // the dynres controller's GPU time
                    pg_note(done - start - wt);                 // the pacer's GPU gate (display_info's gpu_p90_ms)
                    pl_gpu_note(std::uint64_t(p.fr) + 1, done - start - wt);   // (B3VITA_PLAYLOG: the flip id, as f1 above)
                    ta_note(done - start - wt, p.tg);           // the gate's GPU signal, gated / other busy
                    zbg_busy_ns_.store(done - start - wt, std::memory_order_relaxed);   // (B3VITA_GXM_ZOOMBLUR_GOV)
                }
                prev_done = done;
                gt_chain = gt_idle = 0;   // the next frame's scenes
                gt_any = false;
            }
            const std::uint64_t pstart = std::max(p.call_ns, prev_any);
            if (prev_any && done > pstart) {
                const std::uint64_t d = done - pstart;
                add(p.kind, d);
                gkind_[fk][1].ns.fetch_add(d, std::memory_order_relaxed);   // (n: the frames, from [fk][0])
                if (p.p4 >= 0 && p.p4 < 3 && (p.kind == 0 || p.kind == 1 || p.kind == 3)) {   // probe 4: the window's scenes
                    Part& w = p4acc_[p.p4][p.kind == 3 ? 1 : 0];
                    w.ns.fetch_add(d, std::memory_order_relaxed);
                    w.n.fetch_add(1, std::memory_order_relaxed);
                    if (d > w.max.load(std::memory_order_relaxed)) w.max.store(d, std::memory_order_relaxed);
                }
            }
            prev_any = done;
        }
    }
};

}  // namespace

std::unique_ptr<Device> Device::create(SDL_Window*, const Options& opt, std::string* err) {
    auto d = std::make_unique<GxmDevice>();
    if (!d->init(opt, err)) return nullptr;
    return d;
}

std::unique_ptr<Device> create_headless(const Options&, std::string* err, SDL_Window** hidden, const char** how) {
    if (hidden) *hidden = nullptr;
    if (how) *how = "none";
    if (err) *err = "no offscreen device on the Vita";
    return nullptr;
}

}  // namespace b3gfx

// The next `frames` VBlanks' frames saved as B3VITA_SHOTS saves them (taken at the next frame end; at most 16 a request)
extern "C" void b3vita_shot_request(unsigned frames) {
    g_shot_request.fetch_add(frames > 16u ? 16u : frames, std::memory_order_acq_rel);
}

// The GPU phycont arena's use for the meter's hb line (vita_main.cpp; KB; all 0 while off / unmade)
extern "C" void b3vita_phy_stats(unsigned* used_kb, unsigned* peak_kb, unsigned* size_kb) {
    b3gfx::phy_arena().stats(used_kb, peak_kb, size_kb);
}

// The GPU part of the memory census (vita_main.cpp b3vita_mem_census, the meter thread): live KB / blocks by tag and
// location, the pool, the arena's free ranges, the movie blocks, the floor's refusals. Atomics and own locks only.
extern "C" int b3vita_gpu_census(char* out, unsigned cap) {
    using namespace b3gfx;
    int n = 0;
    auto put = [&](const char* fmt, auto... a) {
        if (n >= 0 && unsigned(n) < cap) {
            const int k = std::snprintf(out + n, cap - unsigned(n), fmt, a...);
            if (k > 0) n = std::min(int(cap) - 1, n + k);
        }
    };
    static const char* const kWhere[4] = {"", "CDRAM", "phycont arena", "user memory"};
    for (int w = 1; w <= 3; ++w) {
        unsigned tot = 0, cnt = 0;
        for (int t = 0; t < kGpuTagCount; ++t) {
            tot += g_gpu_kb[t][w].load(std::memory_order_relaxed);
            cnt += g_gpu_n[t][w].load(std::memory_order_relaxed);
        }
        put("%sGPU %s %u KB in %u (", w == 1 ? "" : " | ", kWhere[w], tot, cnt);
        bool first = true;
        for (int t = 0; t < kGpuTagCount; ++t) {
            const unsigned kb = g_gpu_kb[t][w].load(std::memory_order_relaxed), c = g_gpu_n[t][w].load(std::memory_order_relaxed);
            if (!c) continue;
            put("%s%s %u/%u", first ? "" : ", ", kGpuTagName[t], kb, c);
            first = false;
        }
        put(")");
    }
    unsigned pu = 0, pp = 0, ps = 0, largest = 0, refused = 0;
    int ranges = 0;
    phy_arena().stats(&pu, &pp, &ps);
    phy_arena().free_ranges(&largest, &ranges, &refused);
    put(" | phycont arena %u of %u KB (peak %u), %d free ranges, largest %u KB, %u refused", pu, ps, pp, ranges, largest, refused);
    const PoolStat& P = g_pool_stat;
    const unsigned long long reserved = (unsigned long long)(g_gpu_kb[kGpuTagPool][1].load() + g_gpu_kb[kGpuTagPool][2].load() +
                                                             g_gpu_kb[kGpuTagPool][3].load());
    const unsigned long long used = P.used.load(std::memory_order_relaxed) >> 10;
    put(" | pool (B3VITA_MEM_POOL_FIT %d): %llu KB in blocks (CDRAM %u, arena %u, user memory %u), %llu KB handed out, %llu KB at the "
        "blocks' ends; fit: %u ends reused (%llu KB), %u smaller CDRAM blocks, %u arena blocks, %u user blocks, %u refused, %u refused at "
        "once; %u releases",
        pool_fit_on() ? 1 : 0, reserved, g_gpu_kb[kGpuTagPool][1].load(), g_gpu_kb[kGpuTagPool][2].load(), g_gpu_kb[kGpuTagPool][3].load(),
        used, reserved > used ? reserved - used : 0ull, P.tail_hits.load(), P.tail_bytes.load() >> 10,
        P.cdram_small.load(), P.phy_blocks.load(), P.user_blocks.load(), P.refused.load(), P.skipped.load(), P.releases.load());
    {
        unsigned k[4] = {}, f[4] = {};
        {
            std::lock_guard<std::mutex> l(zc::mu);
            for (const auto& b : zc::all) ++k[b.kind & 3];
            for (const auto& b : zc::free_list) ++f[b.kind & 3];
        }
        put(" | movie blocks (%u KB each; CDRAM %u KB): CDRAM %u (%u free), arena %u (%u free), heap %u (%u free), memblocks %u (%u free)",
            unsigned(zc::kBlock >> 10), unsigned(zc::kCdramBlock >> 10), k[zc::kCdram], f[zc::kCdram], k[zc::kPhy], f[zc::kPhy], k[zc::kHeap],
            f[zc::kHeap], k[zc::kMem], f[zc::kMem]);
    }
    {
        unsigned tot = 0;
        for (int t = 0; t < kGpuTagCount; ++t) tot += g_gpu_floor_refused[t].load(std::memory_order_relaxed);
        if (tot) {
            put(" | floor refusals %u (%llu KB):", tot, g_gpu_floor_kb.load());
            for (int t = 0; t < kGpuTagCount; ++t)
                if (const unsigned c = g_gpu_floor_refused[t].load(std::memory_order_relaxed)) put(" %s %u", kGpuTagName[t], c);
        }
    }
    return n;
}

// GXM's flips so far and the first one's process time (us; 0: none yet)
// PLAY, before the game starts (vita_main.cpp): 1 when this eboot's shaders were never all built here: the game waits in
// b3vita_shader_build_wait. B3VITA_SHADER_BUILD=0: off.
extern "C" int b3vita_shader_build_begin(const char* id) {
    const char* e = std::getenv("B3VITA_SHADER_BUILD");
    const char* w = std::getenv("B3VITA_GXM_WARMUP");
    if ((e && *e == '0') || (w && *w == '0') || !b3gfx::g_cache_on || !id || !*id) return 0;
    char have[96] = {};
    if (std::FILE* f = std::fopen((b3gfx::cache_dir() + "/built.txt").c_str(), "r")) {
        if (std::fscanf(f, "%95[^\r\n]", have) != 1) have[0] = 0;
        std::fclose(f);
    }
    if (std::strcmp(have, id) == 0) return 0;
    b3gfx::g_first_build_id = id;
    b3gfx::g_first_build.store(1);
    std::printf("[b3gfx] BUILDING CACHE: no finished shader build of eboot %s (built.txt: %s): made now, the game waits\n", id,
                have[0] ? have : "none");
    return 1;
}
// the game thread, each VBlank: held while the first build runs (or for 120 s at most before the device takes it up)
extern "C" void b3vita_shader_build_wait() {
    for (int naps = 0; b3gfx::g_first_build.load() != 0; ++naps) {
        if (b3gfx::g_first_build.load() == 1 && naps >= 6000) return;
        sceKernelDelayThread(20000);
    }
}
extern "C" std::uint64_t b3vita_gxm_flips() { return b3gfx::g_boot_flips.load(std::memory_order_acquire); }
extern "C" std::uint64_t b3vita_gxm_first_flip_us() { return b3gfx::g_boot_first_flip_us.load(std::memory_order_relaxed); }
