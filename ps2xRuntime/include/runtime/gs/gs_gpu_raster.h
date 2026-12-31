#pragma once

// GPU rasterizer for the GS (Direct3D 11 compute). GS local memory lives in a GPU buffer and every
// primitive is drawn by a compute shader that repeats the CPU rasterizer's arithmetic operation for
// operation (no fused multiply-adds, divisions rounded exactly), so both draw the same pixels.
//
// The CPU copy of GS memory stays the one transfers, CLUT loads and presentation use. Pages move
// between the two copies on demand: CpuRead/CpuWrite before the CPU touches a range, and pages the
// CPU wrote are uploaded before the next draw.
//
// Primitives are collected into a batch and drawn in one dispatch, one thread per pixel of a 16x16
// tile, each tile walking its primitives in submission order. That keeps every pixel's order; Queue
// draws the batch first whenever a new primitive would read memory the batch writes, write memory it
// reads, or address a written page through a different layout.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct GSGpuPrim
{
    uint32_t hdr[4];  // kind (0 point, 2 triangle, 3 sprite), state index, CLUT base (~0 = none), 0
    int32_t box[4];   // inclusive pixel bounds x0 y0 x1 y1, already clipped to the scissor
    float vx[4];      // triangle: x0 x1 x2 winding
    float vy[4];      // triangle: y0 y1 y2 1/|denominator|
    uint32_t zlo[4];  // triangle: z of each vertex as double bits; sprite/point: z as u32 in zlo[0]
    uint32_t zhi[4];
    uint32_t col[4];  // RGBA per vertex (sprite/point: [0]); [3] = fog per vertex, a byte each
    float s[4];
    float t[4];
    float q[4];
    uint32_t uv[4];   // u | v << 16 per vertex
    float aux[4];     // sprite: u0 v0 u1 v1 texel coordinates
    float aux2[4];    // sprite: width, height (float), unclipped x0, y0 (int bits)
};

// A primitive with the work that needs nothing but itself already done, on any thread (GSCpuBackend::PreparePrim).
struct GSPrimitiveBatch;
struct GSPreparedPrim
{
    const GSPrimitiveBatch *batch;
    bool sameState; // as the primitive before it in the same list
    bool draws;     // false: outside the scissor, or no pixel in it
    // For a renderer that draws several pictures at once (GSGpuRaster::SetBodies), in the list of the first of them:
    bool drawsAny;      // it draws in one of the pictures at least
    uint32_t index;     // in the lists
    int32_t reach[4];   // a box around its boxes in all of them; else its box
    // Set for a kMoving one: where the first picture has it, for the few that are drawn on the CPU.
    const GSPrimitiveBatch *(*inPlace)(const GSPreparedPrim &);
    GSGpuPrim prim;
};

// How a triangle came to where it is, for the shader that works out where it is in between (gs_vk_move.hlsl).
struct GSOlderPrim
{
    float dx[3];
    uint32_t how; // 1: textured with S, T and Q; 2: the texture coordinates agree
    float dy[3];
    uint32_t shift; // XYOFFSET in pixels, x | y << 16
    uint32_t zlo[4], zhi[4];
    uint32_t col[4];
    float s[4], t[4], q[4];
};

struct GSGpuState
{
    uint32_t frame[4];   // frame block base, fbw (>= 1), psm, fbmsk
    uint32_t zbuf[4];    // z block base, psm, zmask, z test method (0 never, 1 always, 2 gequal, 3 greater)
    uint32_t pipe[4];    // TEST, blend selects (a | b<<2 | c<<4 | d<<6 | fix<<8), flags, fog RGB
    uint32_t scissor[4]; // x0 x1 y0 y1
    uint32_t tex[4];     // tbp0, tbw, psm, tcc | tfx<<8 | linear<<16
    uint32_t tex2[4];    // texture width, height, wrapU | wrapV<<8, ta0 | aem<<8 | ta1<<16
    uint32_t region[4];  // minU maxU minV maxV
};

namespace GSGpuFlags
{
    constexpr uint32_t kAbe = 1u << 0;
    constexpr uint32_t kPabe = 1u << 1;
    constexpr uint32_t kFbaSetsAlpha = 1u << 2;
    constexpr uint32_t kDestAlphaRead = 1u << 3;
    constexpr uint32_t kFge = 1u << 4;
    constexpr uint32_t kIip = 1u << 5;
    constexpr uint32_t kTme = 1u << 6;
    constexpr uint32_t kFst = 1u << 7;
}

class GSGpuRaster
{
public:
    // A wrapped page range (8 KiB pages, 512 of them) and, for 32-bit-per-pixel layouts, the bits of
    // each word touched; key names the layout a target addresses the pages through (0 for reads).
    struct PageAccess
    {
        uint32_t first = 0;
        uint32_t count = 0;
        uint32_t mask = 0xFFFFFFFFu;
        uint32_t key = 0;
    };

    // Null when no Direct3D 11 device with double-precision shader support is available.
    static std::unique_ptr<GSGpuRaster> Create(uint8_t *vram);
    virtual ~GSGpuRaster();

    // Before the CPU reads or writes a page range of its copy. planesFollow: the CPU is about to draw a
    // primitive that is also queued with Queue(..., shadowOnly = true), so the higher-resolution planes
    // keep their pixels (the queued primitive redraws them there) instead of taking the CPU's native copy.
    virtual void CpuRead(uint32_t first, uint32_t count);
    virtual void CpuWrite(uint32_t first, uint32_t count, bool planesFollow = false);
    void CpuReadAll() { CpuRead(0u, 512u); }

    // clut: 256 expanded palette entries or null; clutKey identifies its contents (same key, same table).
    // shadowOnly: draw the primitive in the higher-resolution planes only (the CPU drew it in GS memory,
    // after CpuWrite(..., true)); ignored at native resolution.
    virtual void Queue(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey,
               const PageAccess *writes, uint32_t writeCount, const PageAccess *reads, uint32_t readCount,
               bool shadowOnly = false);
    virtual void Flush();
    virtual uint32_t PendingPrimitives() const;

    virtual bool IsVulkan() const { return false; } // ShareInfo then holds VkImages
    virtual const char *AdapterName() const;
    virtual void PrintStats(double perSecond);

    // Higher internal resolution: besides the bit-exact GS memory, S*S "planes" of GS memory are
    // drawn, plane (sx + sy*S) holding what each pixel looks like sampled at sub-pixel (sx, sy).
    // GS memory itself (what the game reads back) is unchanged. Call on the GS thread.
    virtual uint32_t SetScale(uint32_t scale); // returns the scale in effect (1 when unsupported)
    virtual uint32_t Scale() const;
    // Anisotropic filtering in the higher-resolution planes (1 = off, up to 16 samples).
    virtual void SetAniso(uint32_t samples);
    // The w x h rectangle at (x, y) of a buffer (psm, base block, width in 64-pixel units), at S times
    // the resolution, as RGBA8 (alpha opaque). False when the scale is 1 or the format is not a colour target.
    virtual bool Resolve(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                 std::vector<uint8_t> &out);
    // A slower or integrated GPU (for greying out the heaviest settings).
    virtual bool LowEndAdapter() const;
    virtual uint32_t HighestScale() const; // gshires::highestScale()
    virtual bool HiResShadersReady() const; // compiled in the background at start-up

    // ---- Zero-copy hand-off of the resolved picture (GPU only, no CPU readback) ----
    // A ring of RGBA8 textures shared with the window's OpenGL context. The GS thread resolves into a
    // slot and signals a fence; the window waits on the fence, then samples the slot through
    // WGL_NV_DX_interop on its own Direct3D device.
    static constexpr uint32_t kShareSlots = 8u; // at 240 pictures a second five were often all taken
    struct ShareInfo
    {
        uint32_t generation = 0u; // changes whenever the ring is made again (size or scale change)
        uint32_t width = 0u, height = 0u;
        void *handles[kShareSlots] = {};
        uint64_t adapterLuid = 0u;
        // Set by the Vulkan renderer: handles are VkImages (RGBA8, layout GENERAL between uses) of the process's shared Vulkan
        // device; whoever samples them keeps this until its GPU is done with them. Null: Direct3D 11 shared handles.
        std::shared_ptr<void> vulkanOwner;
    };
    // GS thread. Width and height are in output pixels (already multiplied by the scale).
    virtual bool EnsureShareRing(uint32_t width, uint32_t height);
    // Several pictures at once that differ only in where the primitives are (mok_high_fps.cpp): one of everything that is
    // worked out from the drawing state, and for each picture a "body" of its own, which is GS memory on the GPU and commands.
    // Each starts as a copy of the first. Returns how many there are now; 1 is the ordinary renderer. The lists hold the same
    // primitives in the same order and stay as they are until everything is drawn; `list` is that of the pictures after the first.
    static constexpr uint32_t kMaxBodies = 3u;
    virtual uint32_t SetBodies(uint32_t count, const GSPreparedPrim *const (&list)[kMaxBodies - 1u])
    {
        (void)count, (void)list;
        return 1u;
    }
    // With several bodies: the lists hold only what the CPU has to work out for each picture (kEachReady in hdr[3]). Of the others
    // `lead`, the first list, has the newer picture's, and those with kMoving are moved by the GPU: to at[body], from what
    // `older` says at the same index. Null: every list is complete. False: not possible (yet).
    static constexpr uint32_t kMoving = 1u << 29, kEachReady = 1u << 28;
    virtual bool SetMoving(const float *at, const GSPreparedPrim *lead, const GSOlderPrim *older)
    {
        (void)at, (void)lead, (void)older;
        return false;
    }
    // ResolveToSlot for the picture of one body. In order: what comes first is drawn first.
    virtual bool ResolveBodyToSlot(uint32_t body, uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t &fenceValue)
    {
        return body == 0u && ResolveToSlot(slot, psm, baseBlock, bw, x, y, w, h, fenceValue);
    }
    // Calls work(0) to work(count - 1), on several threads if there are any; back when all are done. Unset: one after the other.
    std::function<void(uint32_t count, const std::function<void(uint32_t)> &work)> parallel;
    // GS thread: resolves the displayed buffer into a ring slot; fenceValue says when it is done.
    virtual bool ResolveToSlot(uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w,
                       uint32_t h, uint64_t &fenceValue);
    // Any thread.
    virtual bool GetShareInfo(ShareInfo &out) const;
    virtual uint64_t AdapterLuid() const;
    virtual bool FenceReached(uint64_t value) const;
    // GPU work since the last call: time of the two passes, and how long the GS thread waited because the
    // high-resolution queue was two displayed frames behind.
    struct Load
    {
        double nativeMs = 0.0, sharpMs = 0.0, waitMs = 0.0;
    };
    virtual Load TakeLoad();
    virtual bool WaitFence(uint64_t value, uint32_t milliseconds) const; // window thread only
    // GS thread: newest write generation of the pages a display rectangle covers (content key).
    virtual uint64_t SpanGeneration(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const;
    // Pages of the rectangle holding only the native copy (CPU-written since drawn at the higher resolution), and all its pages.
    // Hash of every higher-resolution plane (tests: did a change to the high-resolution pass alter its picture?).
    virtual uint64_t HashPlanes();
    // The displayed pages for the PS2-resolution spare picture, without waiting for the GPU: patches dst (a
    // copy of GS memory) with the newest finished copy of these pages and starts the next one. False when a
    // page has no copy yet: the caller reads them back the slow way.
    // CPU writes that replace every byte of these pages: nothing drawn there has to be read back.
    virtual void CpuReplace(uint32_t first, uint32_t count);
    // Pages the GPU drew, copied as they are now without waiting; false when GS memory already has them (or
    // more than 4 pages). slot: the copy's number, never one
    // of the slots in busy (one bit each, kDeferSlots). TakeDeferred waits for that copy and puts its pages into a GS memory image.
    static constexpr uint32_t kDeferSlots = 8u;
    virtual bool DeferRead(uint32_t first, uint32_t count, uint32_t busy, uint32_t &slot);
    virtual bool TakeDeferred(uint32_t slot, uint8_t *image);
    // Who asks for the next read-backs (statistics, PS2X_GS_STATS=1): a reason and what it touches.
    virtual void SetReadbackTag(uint32_t why, uint32_t base, uint32_t psm, uint32_t width, uint32_t height);
    virtual bool CapturePages(const uint8_t (&want)[512], uint8_t *dst);
    virtual uint32_t NativePages(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t &total) const;
    // First page of the rectangle holding only the native copy, or ~0u (diagnostics).
    virtual uint32_t FirstNativePage(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const;

    struct Impl;

protected:
    GSGpuRaster(); // for another renderer behind the same interface (gs_vk_raster.cpp), which overrides everything

private:
    explicit GSGpuRaster(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m;
};

namespace GSMem
{
    // The page lookup tables the CPU addressing uses, in the order C32 Z32 C16 C16S Z16 Z16S P8 P4.
    const void *SwizzleTableData(uint32_t which, size_t &bytes);
}
