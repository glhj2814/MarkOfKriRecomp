// See mok_vk_game.h. raylib only (its names clash with windows.h).
#include "mok_vk_game.h"

#include "mok_vk_settings.h"
#include "vk_gshires_source.h"
#include "vk_presenter.h"

#include "../mok_fps_counter.h"
#include "runtime/gs/gs_hires.h"
#include "runtime/mok_high_fps.h"
#include "runtime/mok_pc_settings.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// Of the picture writer inside raylib.
extern "C" int stbi_write_force_png_filter, stbi_write_png_compression_level;

namespace mokvkgame
{
namespace
{
    // Not a smart pointer on purpose: on std::exit() without shutdown() the driver cleans up, and no destructor
    // runs after the driver or the GS renderer has gone.
    mokvk::IPresenter *g_presenter = nullptr;
    bool g_failed = false;
    int g_waitFrames = 0;
    double g_frameEnd = 0.0;
    double g_hdrMissingSince = -1.0;
    bool g_hdrRetried = false;

    // What frame generation needs from the window (runtime/mok_high_fps.h).
    struct Generation final : mokhfps::Generator
    {
        mokvk::PresentParams params; // of this pass
        const char *blocked() override
        {
            const char *why = nullptr;
            return g_presenter->canGenerate(&why) ? nullptr : "THIS GRAPHICS CARD CANNOT DO IT";
        }
        bool generate(const mokvk::SharedFrame &newer, const mokvk::FrameMotion &motion) override
        {
            return g_presenter->generate(mokhfps::source(), newer, motion, params);
        }
        bool ready(uint32_t ms) override { return g_presenter->generatedReady(ms); }
    } g_generation;

    bool envOn(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] == '1';
    }

    void fallBack(const char *why)
    {
        std::fprintf(stderr, "[vk] %s: falling back to the OpenGL renderer\n", why);
        shutdown();
        g_failed = true;
    }

    bool start(uint64_t luid)
    {
        g_presenter = mokvk::createVulkanPresenter().release();
        mokvk::InitParams ip;
        ip.parentHwnd = GetWindowHandle();
        ip.width = std::max(1, GetRenderWidth());
        ip.height = std::max(1, GetRenderHeight());
        ip.adapterLuid = luid;
        ip.validation = envOn("PS2X_VK_VALIDATION");
        ip.vsync = mokpc::vsyncSetting();
        ip.hdr = false; // the first frame switches it on when it is wanted
        // PS2X_VK_FAIL=init, or a frame count: rehearses the fallback.
        if (const char *fail = std::getenv("PS2X_VK_FAIL"))
            ip.testFailFrame = std::string(fail) == "init" ? -1 : std::max(0, std::atoi(fail));
        if (!g_presenter->init(ip))
        {
            fallBack("Vulkan could not start");
            return false;
        }
        mokhfps::windowReady(true);
        mokhfps::setGenerator(&g_generation);
        gshires::setZeroCopy(true); // the GS thread fills the shared ring instead of reading pictures back
        std::fprintf(stderr, "[vk] Vulkan renderer on %s (%s)\n", g_presenter->stats().deviceName, g_presenter->stats().presentMode);
        g_frameEnd = GetTime();
        return true;
    }

    // Windows HDR is on and HDR is wanted, but the swapchain stays SDR: the surface can lag behind a Windows switch, so
    // it is made again once; if that does not help OpenGL takes over (it shows HDR through Direct3D).
    bool hdrStuck(bool wanted)
    {
        if (!wanted || g_presenter->hdrActive())
        {
            g_hdrMissingSince = -1.0;
            g_hdrRetried = false;
            return false;
        }
        const double now = GetTime();
        if (g_hdrMissingSince < 0.0)
            g_hdrMissingSince = now;
        if (!g_hdrRetried && now - g_hdrMissingSince > 2.0)
        {
            g_hdrRetried = true;
            g_presenter->setHdr(false);
            g_presenter->setHdr(true);
        }
        return now - g_hdrMissingSince > 4.0;
    }

    // <PS2X_SHOT_FILE>.win.req -> <PS2X_SHOT_FILE>.win.png: the whole window picture (with HDR, before HDR mapping).
    const char *shotFile()
    {
        static const char *s = std::getenv("PS2X_SHOT_FILE");
        return s;
    }
    bool shotRequested()
    {
        static uint32_t poll = 0u;
        static bool pending = false; // a frame that showed nothing (swapchain remade) leaves the request open
        if (!shotFile())
            return false;
        std::error_code ec;
        if (pending || (++poll % 15u) == 0u)
            pending = std::filesystem::exists(std::string(shotFile()) + ".win.req", ec);
        return pending;
    }
    void saveShot()
    {
        std::vector<uint8_t> px;
        uint32_t w = 0u, h = 0u;
        if (!g_presenter->takeScreenshot(px, w, h))
            return;
        Image img{px.data(), static_cast<int>(w), static_cast<int>(h), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        ExportImage(img, (std::string(shotFile()) + ".win.png").c_str());
        std::error_code ec;
        std::filesystem::remove(std::string(shotFile()) + ".win.req", ec);
    }

    // MOK_CAPTURE_DIR=<folder>: a window picture every half second while someone plays, <folder>/0001.png and on. The copy is taken one
    // pass later, when the card is done with it, and a low-priority thread of its own writes the file; a turn is left out while it is busy.
    struct Capture
    {
        const char *dir = std::getenv("MOK_CAPTURE_DIR");
        double next = 0.0;
        bool pending = false;
        int count = 0;
        std::atomic<bool> busy{false};
        std::thread writer;

        bool due()
        {
            if (!dir || !dir[0] || pending || busy || count >= 5000 || GetTime() < next)
                return false;
            next = GetTime() + 0.5;
            return pending = true;
        }
        void take()
        {
            if (!pending)
                return;
            pending = false;
            std::vector<uint8_t> px;
            uint32_t w = 0u, h = 0u;
            const double t0 = GetTime();
            if (!g_presenter->takeScreenshot(px, w, h))
                return;
            const double copied = GetTime() - t0;
            char name[16];
            std::snprintf(name, sizeof(name), "/%04d.png", ++count);
            if (writer.joinable())
                writer.join();
            busy = true;
            writer = std::thread([this, px = std::move(px), w, h, copied, file = std::string(dir) + name]() mutable {
                mokhfps::lowPriorityThread();
                Image img{px.data(), static_cast<int>(w), static_cast<int>(h), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                const double t1 = GetTime();
                stbi_write_force_png_filter = 1; // a quarter of the work for files a little larger
                stbi_write_png_compression_level = 5;
                ExportImage(img, file.c_str());
                if (count % 20 == 1)
                    std::fprintf(stderr, "[capture] picture %d: copied in %.1f ms, written in %.0f ms\n", count, copied * 1000.0, (GetTime() - t1) * 1000.0);
                busy = false;
            });
        }
        void stop()
        {
            if (writer.joinable())
                writer.join();
        }
    } *g_capture = new Capture; // never destroyed: std::exit() must not meet a running thread

    // What EndDrawing does after the swap: hold the 60 fps of SetTargetFPS(60), then poll window and input events.
    void endOfFrame()
    {
        if (mokhfps::enabled())
        {
            mokhfps::loopEnd();
            g_frameEnd = GetTime();
            PollInputEvents();
            return;
        }
        const double left = 1.0 / 60.0 - (GetTime() - g_frameEnd);
        if (left > 0.0)
            WaitTime(left);
        g_frameEnd = GetTime();
        PollInputEvents();
    }

    void frameLog()
    {
        static const bool on = envOn("PS2X_PC_DEBUG");
        if (!on)
            return;
        static double cpu = 0.0, acquire = 0.0, slot = 0.0;
        static uint32_t frames = 0u;
        const mokvk::Stats &s = g_presenter->stats();
        cpu += s.lastFrameCpuMs;
        acquire += s.lastAcquireMs;
        slot += s.lastWaitSlotMs;
        if (++frames < 300u)
            return;
        std::fprintf(stderr, "[frame] vulkan ms per frame: cpu %.2f (acquire %.2f, wait for the GS %.2f), %s, hdr %d, swapchains %llu\n", cpu / frames,
                     acquire / frames, slot / frames, s.presentMode, s.hdrActive ? 1 : 0, static_cast<unsigned long long>(s.swapchainRecreates));
        cpu = acquire = slot = 0.0;
        frames = 0u;
    }
}

bool requested()
{
    return !g_failed && mokpc::rendererVulkan();
}

bool active() { return g_presenter != nullptr; }

bool update()
{
    if (g_presenter)
        return true;
    if (!requested())
        return false;
    const uint64_t luid = gshires::adapterLuid();
    if (luid != 0u)
        return start(luid);
    // The GS renderer may not exist yet; OpenGL shows the picture meanwhile. As in mok_hires_present.cpp, give up
    // after a while: without a GPU renderer there is no GPU to share with.
    if (++g_waitFrames > 600)
        fallBack("the GS renderer does not run on a GPU");
    return false;
}

bool frame(const uint8_t *native, uint32_t texWidth, uint32_t texHeight, uint32_t width, uint32_t height, bool nativeOnly, uint64_t tick)
{
    if (!g_presenter)
        return false;
    mokvk::IPresenter &p = *g_presenter;
    // The real drawable size (in fullscreen it can differ from the size that was asked for).
    const int sw = std::max(1, GetRenderWidth()), sh = std::max(1, GetRenderHeight());
    const mokpc::PresenterSettings s = mokpc::presenterSettings();
    p.resize(sw, sh);
    p.setVsync(s.vsync);
    p.setHdr(s.hdr);

    const Rectangle dst = mokpc::presentRect(static_cast<float>(sw), static_cast<float>(sh));
    mokpc::presenterInput(dst);
    mokvk::PresentParams pp;
    pp.dst = {dst.x, dst.y, dst.width, dst.height};
    pp.filter = s.upscale == 1 ? mokvk::Filter::Nearest : mokvk::Filter::Bilinear;
    pp.bicubic = s.upscale == 2;
    pp.aa = s.aa == 2 ? mokvk::AntiAlias::Smaa : mokvk::AntiAlias::Off;
    pp.sharpen = s.sharpen;
    pp.hdr = s.hdr;
    pp.paperNits = s.paperNits;
    pp.peakNits = s.paperNits * s.peakRatio;
    pp.knee = s.knee;
    pp.srgbCurve = s.srgbCurve;

    // High frame rates (runtime/mok_high_fps.h): this pass may show nothing at its start, and extra pictures after it.
    // Switched off, its source hands on the game's pictures as they come.
    static uint32_t s_pass = 0u;
    if ((s_pass++ % 30u) == 0u)
        mokhfps::setDisplay(GetMonitorRefreshRate(GetCurrentMonitor()), GetWindowHandle());
    const bool showNow = mokhfps::loopBegin(nativeOnly);
    mokpc::FpsPanel fps;
    const bool counter = mokpc::fpsPanel(dst, static_cast<float>(sw), static_cast<float>(sh), tick, p.hdrActive(), fps);
    const mokvk::Rect wholePicture = pp.src;
    g_generation.params = pp;
    const auto draw = [&](bool lowRes, bool withCounter) {
        p.beginFrame();
        pp.src = wholePicture;
        if (!lowRes && mokhfps::extraIsGenerated())
            p.drawGenerated();
        else if (lowRes || !p.drawHiRes(mokhfps::supported() ? mokhfps::source() : mokvk::gshiresSource()))
        {
            p.drawNative(native, texWidth, texHeight);
            pp.src = {0.0f, 0.0f, static_cast<float>(std::max(1u, width)), static_cast<float>(std::max(1u, height))};
        }
        if (withCounter)
            p.drawOverlay(fps.rgba, static_cast<uint32_t>(fps.width), static_cast<uint32_t>(fps.height), fps.x, fps.y, fps.version);
    };
    const auto shown = [&] {
        const mokvk::Stats &t = p.stats();
        mokhfps::mark("sent", t.lastFenceMs, t.lastWaitSlotMs, t.lastAcquireMs + t.lastSubmitMs + t.lastPresentMs, t.lastFrameCpuMs, t.lastResetMs, t.lastTakeMs, t.lastRecordMs, t.lastRanMs, t.lastImageMs);
        mokhfps::presented(t.lastAcquireMs + t.lastImageMs);
    };
    g_capture->take();
    const bool shot = showNow && shotRequested();
    const bool capture = showNow && !shot && g_capture->due();
    if (showNow)
    {
        draw(nativeOnly, counter && (!shot || mokpc::fpsInShots()));
        if (shot || capture)
            p.requestScreenshot();
        p.endFrame(pp);
        shown();
    }
    while (!p.failed() && mokhfps::nextExtra())
    {
        draw(false, counter);
        p.endFrame(pp);
        shown();
    }
    if (shot && !p.failed())
        saveShot();

    if (p.failed())
        fallBack("Vulkan stopped");
    else if (hdrStuck(s.hdr))
        fallBack("Windows HDR is on but the Vulkan driver offers no HDR surface");
    else
        frameLog();
    endOfFrame();
    return g_presenter != nullptr;
}

void shutdown()
{
    if (!g_presenter)
        return;
    g_capture->stop();
    g_presenter->shutdown(); // saves vk_pipeline_cache.bin, releases the shared slots
    delete g_presenter;
    g_presenter = nullptr;
    mokhfps::setGenerator(nullptr);
    mokhfps::windowReady(false);
    gshires::setZeroCopy(false); // mok_hires_present.cpp switches it on again if OpenGL can share the ring
}
}
