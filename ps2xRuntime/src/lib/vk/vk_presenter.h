#pragma once
// Vulkan presenter: public interface (no Vulkan, raylib or D3D types here).
//
// Matches the IPresenter idea of the Vulkan plan (scratchpad/agents/vulkan.md section 1). The game side keeps
// raylib/GLFW for the window and input; this presenter draws into a WS_CHILD|WS_DISABLED child HWND laid over
// the parent's client area (input falls through to the parent) and presents with a Vulkan swapchain.
//
// Two picture sources:
//   drawNative()  - CPU RGBA8 pixels (UploadFrame output: movies, PS2 resolution), uploaded through a
//                   persistently mapped staging ring.
//   drawHiRes()   - zero-copy: the GS renderer's D3D11 ring of 5 shared RGBA8 textures (legacy KMT handles),
//                   imported into Vulkan once per ring generation. Slot hand-off goes through ISharedFrameSource,
//                   which the game implements over gshires::shareRing/takeLatchedSlot/waitSlot/releaseSlot
//                   (see vk_gshires_source.cpp) and the sandbox implements over its own D3D11 device.
//
// Threading: every call from one thread (the window thread). ISharedFrameSource::releaseSlot is called from
// beginFrame()/endFrame()/shutdown() once the GPU finished reading that slot.

#include <cstdint>
#include <memory>
#include <vector>

namespace mokvk
{
    constexpr uint32_t kMaxShareSlots = 16u;

    struct Rect
    {
        float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
    };

    struct SharedRing
    {
        uint32_t generation = 0u, width = 0u, height = 0u, count = 0u;
        void *handles[kMaxShareSlots] = {}; // legacy (KMT) shared handles from IDXGIResource::GetSharedHandle
        // Set when the producer draws with Vulkan: handles are VkImages of the shared device (vk_shared_device.h), concurrent
        // between its queue families, in layout GENERAL. Two, because a ring can be made of two renderers' (mok_high_fps.cpp).
        std::shared_ptr<void> vulkanOwner[2];
    };

    struct SharedFrame
    {
        int slot = -1;
        uint32_t ringGen = 0u;
        uint64_t fence = 0u;
        uint32_t width = 0u, height = 0u; // used part of the slot (top-left corner of the ring texture)
        uint32_t besideHeight = 0u;       // height of the pictures it takes turns with, which it should look like; 0 = its own
    };

    class ISharedFrameSource
    {
    public:
        virtual ~ISharedFrameSource() = default;
        virtual bool shareRing(SharedRing &out) = 0;
        // 1 = new slot (pinned until releaseSlot), -1 = this frame has no hi-res picture, 0 = nothing new.
        virtual int takeLatchedSlot(SharedFrame &out) = 0;
        virtual bool waitSlot(const SharedFrame &frame, uint32_t milliseconds) = 0; // producer GPU finished it
        virtual void releaseSlot(int slot, uint32_t ringGen) = 0;
    };

    struct FrameMotion; // fg/frame_motion.h

    enum class Filter : int
    {
        Nearest = 0,
        Bilinear = 1,
    };

    enum class AntiAlias : int
    {
        Off = 0,
        Smaa = 2,
    };

    // Same passes and order as the OpenGL chain (mok_pc_settings.cpp presentFrame): at the source resolution
    // anti-aliasing (SMAA) then CAS sharpening; then into dst either the supersampling downsample (the
    // source is more than 5% larger than dst), Catmull-Rom bicubic, or a plain bilinear / point copy. With an
    // HDR swapchain the frame is composed in SDR first and mapped to scRGB (port of kHdrFs).
    struct PresentParams
    {
        Rect dst;                     // destination rectangle in window pixels (letterbox / 16:9 rect)
        Rect src;                     // source rectangle in picture pixels; width/height 0 = whole picture
        Filter filter = Filter::Bilinear; // final copy when neither bicubic nor the downsample applies
        bool bicubic = false;         // "HIGH QUALITY" upscaling
        AntiAlias aa = AntiAlias::Off;
        float sharpen = 0.0f;         // CAS strength: 0 off, 0.3 low, 0.6 medium, 1.0 high
        bool hdr = false;             // highlight expansion when the swapchain is HDR (else SDR at paper white)
        float paperNits = 200.0f;     // HDR paper white
        float peakNits = 1000.0f;     // HDR peak (the caller applies any menu fade: peak = paper * peakRatio)
        float knee = 0.55f;           // HDR highlight knee (same as kHdrFs)
        bool srgbCurve = true;        // HDR linearisation: sRGB (true) or gamma 2.2
        float clearR = 0.0f, clearG = 0.0f, clearB = 0.0f; // bars around dst
    };

    struct InitParams
    {
        void *parentHwnd = nullptr;  // HWND of the raylib/GLFW window (a child window is created over it)
        int width = 0, height = 0;   // client size in pixels
        uint64_t adapterLuid = 0;    // LUID of the GS renderer's GPU (gshires::adapterLuid()); 0 = first discrete GPU
        bool validation = false;     // enable VK_LAYER_KHRONOS_validation when it is installed
        bool vsync = true;           // FIFO; false = MAILBOX, else IMMEDIATE
        bool hdr = false;            // ask for an scRGB FP16 swapchain (falls back to SDR when unsupported)
        const char *cacheDir = nullptr; // folder for vk_pipeline_cache.bin (nullptr = beside the exe)
        int testFailFrame = 0;          // tests: < 0 = init fails, N > 0 = failed() after N frames, 0 = off
    };

    struct Stats
    {
        double initMs = 0.0, lastFrameCpuMs = 0.0, lastAcquireMs = 0.0, lastWaitSlotMs = 0.0, lastSubmitMs = 0.0, lastPresentMs = 0.0, lastFenceMs = 0.0;
        double lastImageMs = 0.0; // the part of lastFenceMs until the display gave the image back
        double lastResetMs = 0.0, lastTakeMs = 0.0, lastRecordMs = 0.0, lastRanMs = 0.0; // steps of the last frame; the time its thread really ran
        uint64_t frames = 0, swapchainRecreates = 0, ringImports = 0;
        uint64_t generated = 0;            // pictures made by frame generation
        double generateMs[3] = {};         // GPU ms of the last one: motion, FSR, 2D items
        bool hdrActive = false, pipelineCacheHit = false, kmtImportSupported = false, ntImportSupported = false;
        char deviceName[256] = {};
        char presentMode[32] = {};
    };

    class IPresenter
    {
    public:
        virtual ~IPresenter() = default;
        virtual bool init(const InitParams &params) = 0;
        virtual void resize(int width, int height) = 0;
        virtual void setVsync(bool on) = 0;          // swapchain recreate (FIFO vs MAILBOX/IMMEDIATE)
        virtual void setHdr(bool on) = 0;            // swapchain recreate (scRGB FP16 vs B8G8R8A8)
        virtual void beginFrame() = 0;
        virtual void drawNative(const uint8_t *rgba, uint32_t width, uint32_t height) = 0;
        // Takes the latched slot from the source (waits for the producer's GPU) and makes it the frame's picture.
        // Returns false when there is no hi-res picture for this frame (then call drawNative).
        virtual bool drawHiRes(ISharedFrameSource &source) = 0;
        // A small opaque picture (the FPS counter) drawn 1:1 over this frame with its top left corner at x, y in
        // window pixels. Between beginFrame() and endFrame(). It is uploaded again only when `version` changes.
        // With an HDR swapchain it goes into the SDR composite, so it follows paper white.
        virtual void drawOverlay(const uint8_t *rgba, uint32_t width, uint32_t height, int x, int y, uint32_t version) = 0;
        virtual void endFrame(const PresentParams &params) = 0;
        // Screenshot in two steps: request before endFrame(); that endFrame copies the composed SDR swapchain image
        // (top-down RGBA8) and takeScreenshot() returns it afterwards. With an HDR swapchain it is the SDR composite
        // that the HDR mapping reads. takeScreenshot() returns false when that endFrame showed nothing (ask again).
        virtual void requestScreenshot() = 0;
        virtual bool takeScreenshot(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height) = 0;
        // Frame generation (fg/vk_frame_gen.h). generate(): outside beginFrame/endFrame, starts making the picture halfway
        // between the one on screen and `newer` (a finished picture of the ring drawHiRes imported last, still the
        // caller's). false: nothing to show this time (first picture, a cut, not possible); the next one may work.
        virtual bool canGenerate(const char **why) = 0;
        virtual bool generate(ISharedFrameSource &source, const SharedFrame &newer, const FrameMotion &motion, const PresentParams &params) = 0;
        virtual bool generatedReady(uint32_t milliseconds) = 0; // the GPU has finished it
        virtual void drawGenerated() = 0;                       // instead of drawHiRes; same PresentParams in endFrame
        virtual void shutdown() = 0;
        virtual const Stats &stats() const = 0;
        virtual bool hdrActive() const = 0;
        // A Vulkan call failed in a way this presenter cannot recover from (the reason was logged). Nothing is shown
        // any more: call shutdown(), which hands every shared slot back, and use the other renderer.
        virtual bool failed() const = 0;
        virtual const char *name() const = 0;
    };

    std::unique_ptr<IPresenter> createVulkanPresenter();

    // Optional log sink (default: stderr with a "[vk] " prefix).
    using LogFn = void (*)(const char *line);
    void setLogSink(LogFn fn);
}
