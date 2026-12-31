// PC Settings for the Mark of Kri port: see include/runtime/mok_pc_settings.h.
//
// Guest addresses used here (SCUS_971.40):
//   0x358200 sysCDFile::Open(sysFILE *ret, this, name, mode, ...)  ret+8 = size, ret+0x20 = disc LBN
//   0x3583f8 sysCDFile::Read(this, buffer, size, sysFILE *)        returns bytes read
//   0x2a75e8 fe_Print(thread, line, ScriptThread *, StaticHash<name, dvar> &vars, bool &)
//            script variables: vars+0 entries, +4 count; entry = 0x48 bytes:
//            name[32], text[32], float value (+0x40), type (+0x44)
//   Movies: the picture stays 4:3 while the MPEG decoder hands out pictures (sceMpegGetPicture).
//   Widescreen, same values as the PCSX2 16:9 patch for this game:
//   0x3506e0 tCamera::Build      camera+0x2C 1.0 -> 1.328125 (read after its call to 0x3623c0)
//   0x2e0888 engSetDefaultCamera camera+0x30/+0x34 2040 -> 1528
//   0x100230 level start         level settings (*(gp-0x2f2c))+0x88 400 -> 300

#include "runtime/mok_pc_settings.h"
#include "runtime/mok_addons.h"
#include "runtime/mok_hud_aspect.h"
#include "runtime/mok_controls.h"
#include "runtime/mok_glyphs.h"
#include "runtime/mok_high_fps.h"
#include "runtime/mok_loading.h"
#include "runtime/mok_studio_video.h"
#include "runtime/mok_volume.h"
#include "runtime/mok_modern_camera.h"
#include "runtime/mok_presets.h"
#include "runtime/mok_quit.h"
#include "runtime/mok_renderers.h"
#include "mok_hdr.h"
#include "mok_fps_counter.h"
#include "vk/mok_vk_game.h"
#include "vk/mok_vk_settings.h"
#include "runtime/gs/gs_hires.h"
#include "runtime/ee_frame_rate.h"
#include "runtime/mok_pad_direct.h"
#include "runtime/gs/gs_ray_tracing.h"
#include "runtime/ee_scheduler.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"

#include "raylib.h"
#include "rlgl.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

extern std::atomic<int64_t> g_mokIntroStartedMs; // ps2_runtime.cpp, test runs only
std::atomic<uint32_t> g_mokLevelStarts{0u}; // for the input trace and its playback, Pad.cpp
namespace ps2_stubs
{
    bool memoryCardWriteBusy(); // Kernel/Stubs/MemoryCard.cpp
}
namespace mokpc
{
namespace
{
    // ---------------------------------------------------------------------------------------
    // Settings
    // ---------------------------------------------------------------------------------------
    struct Resolution
    {
        int w;
        int h;
        const char *text;
    };
    const Resolution kResolutions[] = {
        {1280, 720, "1280 X 720"},
        {1600, 900, "1600 X 900"},
        {1920, 1080, "1920 X 1080"},
        {2560, 1440, "2560 X 1440"},
        {3840, 2160, "3840 X 2160"},
        {960, 720, "960 X 720"},
        {1440, 1080, "1440 X 1080"},
        {2560, 1080, "2560 X 1080"}, // ultrawide (experimental)
        {3440, 1440, "3440 X 1440"},
        {5120, 1440, "5120 X 1440"},
    };
    constexpr int kResolutionCount = static_cast<int>(sizeof(kResolutions) / sizeof(kResolutions[0]));

    enum Key
    {
        kWindowMode,
        kResolution,
        kAspect,
        kVsync,
        kMonitor,
        kFilter,
        kMovies,
        kGfxAA,
        kGfxSharpen,
        kGfxHdr,
        kGfxHdrPeak,
        kGfxHdrPaper,
        kGfxHdrGamma,
        kGfxRenderRes,
        kGfxAniso,
        kGfxFrameRate,
        kGfxFrameGen,
        kGfxAutoRes,
        kGfxRtOcclusion, // the three in the order of mokaddon::kRayTracing
        kGfxRtShadows,
        kGfxRtReflections,
        kFpsCounter,
        kGfxPreset,
        kAudioMaster,
        kAudioMovies,
        kAudioBackground,
        kHudShape,
        kKeyCount
    };
    struct KeyDef
    {
        const char *name;
        int def;
    };
    const KeyDef kKeys[kKeyCount] = {
        {"display.window_mode", 0}, // 0 windowed, 1 borderless fullscreen, 2 fullscreen
        {"display.resolution", 0},  // index into kResolutions
        {"display.aspect", 0},      // 0 16:9, 1 4:3, 2 ultrawide: fill the window (experimental)
        {"display.vsync", 1},       // 1 on
        {"display.monitor", 0},
        {"display.filter", 0},      // upscaling: 0 smooth (bilinear, as PCSX2), 1 sharp pixels, 2 high quality (bicubic)
        {"display.movies", 0},      // 0 fill the screen (as PCSX2 widescreen shows them), 1 original 4:3
        {"graphics.aa", 0},         // see kAaCount
        {"graphics.sharpen", 0},    // 0 off, 1 low, 2 medium, 3 high (contrast-adaptive sharpening)
        {"graphics.hdr", 0},        // 0 off, 1 on (needs Windows HDR on for the monitor)
        {"graphics.hdr_peak", 0},   // index into kHdrPeak (0 = what the monitor reports)
        {"graphics.hdr_paper", 0},  // index into kHdrPaper (0 = Windows SDR content brightness)
        {"graphics.hdr_gamma", 0},  // 0 sRGB (as Windows shows SDR games with HDR on), 1 pure 2.2 (CRT-like)
        {"graphics.render_res", 0}, // internal resolution: 0 native (PS2), 1 2x, 2 3x, 3 4x, 4 5x, 5 6x, 6 8x
        {"graphics.aniso", 0},      // anisotropic filtering: 0 standard, 1 2x, 2 4x, 3 8x, 4 16x
        {"graphics.frame_rate", 1}, // index into kFrameRates: 0 30 fps (the PS2's timing), 1 60 fps (faster EE clock, governed), more
        {"graphics.frame_generation", 0}, // FSR frame generation: 0 off, 1 on (60 -> 120, Vulkan only; vk/fg/)
        {"graphics.auto_res", 1},   // automatic resolution: 0 off, 1 lower the internal resolution while the GPU falls behind
        {mokaddon::kRayTracing[0], 0}, // ray tracing (experimental), each 0 off, 1 on: soft shading where things meet
        {mokaddon::kRayTracing[1], 0}, // shadows
        {mokaddon::kRayTracing[2], 0}, // reflections in water
        {"fps_counter", 0},         // on-screen counter: 0 off, 1 FPS, 2 FPS, frame time, vblanks and speed
        {mokpreset::kPresetKey, mokpreset::kCustom}, // mok_presets.h
        {"audio.master", mokvol::kSteps}, // 0 off to 10 as loud as the original (mok_volume.h)
        {"audio.movies", mokvol::kSteps}, // the same, only while a movie plays, on top of audio.master
        {"audio.background", 1},          // 0 silent while another window is in front, 1 plays on
        {"display.hud", 0},               // 0 as wide as the picture (as PCSX2 widescreen), 1 the original's shape, in the middle
    };
    constexpr Key kPresetKeys[] = {kGfxRenderRes, kGfxAutoRes, kGfxAA, kGfxSharpen, kFilter, kGfxAniso, kGfxFrameRate}; // as mokpreset::kKeys
    static_assert(std::size(kPresetKeys) == mokpreset::kCount);
    // Above 60 the game still runs at 60; the pictures between are made by mok_high_fps.cpp (Vulkan only).
    const int kFrameRates[] = {30, 60, 90, 120, 144, 240, mokhfps::kDisplayRate};
    constexpr int kFrameRateCount = static_cast<int>(sizeof(kFrameRates) / sizeof(kFrameRates[0]));
    const char *frameRateText(int v)
    {
        static const char *t[] = {"30 FPS", "60 FPS", "90 FPS", "120 FPS", "144 FPS", "240 FPS", "UNLOCKED"};
        return t[std::clamp(v, 0, kFrameRateCount - 1)];
    }
    constexpr int kAnisoCount = 5;
    const char *anisoText(int v)
    {
        static const char *t[] = {"STANDARD", "AF 2X", "AF 4X", "AF 8X", "AF 16X"};
        return t[std::clamp(v, 0, kAnisoCount - 1)];
    }
    uint32_t anisoSamples(int v) { return v <= 0 ? 1u : (1u << std::clamp(v, 1, 4)); }
    // graphics.aa: 0 off, 1 not used (older files: read as SMAA), 2 SMAA, 3 supersampling 4X (2x2), 4 9X (3x3), 5 16X (4x4).
    constexpr int kAaCount = 6;
    constexpr int kAaUnused = 1;
    constexpr int kAaSmaa = 2;
    constexpr int kAaSsaaFirst = 3;
    // Supersampling factor per axis (1 = none).
    int ssaaAxis(int aa) { return aa >= kAaSsaaFirst ? aa - kAaSsaaFirst + 2 : 1; }
    const char *aaText(int v)
    {
        static const char *t[] = {"OFF", "SMAA", "SMAA", "SSAA 4X", "SSAA 9X", "SSAA 16X"};
        return t[std::clamp(v, 0, kAaCount - 1)];
    }
    constexpr int kRenderResCount = 7;
    int renderResScale(int v)
    {
        static constexpr int t[kRenderResCount] = {1, 2, 3, 4, 5, 6, 8};
        return t[std::clamp(v, 0, kRenderResCount - 1)];
    }
    const char *renderResText(int v)
    {
        static const char *t[kRenderResCount] = {"NATIVE", "2X", "3X", "4X", "5X (UNTESTED)", "6X (UNTESTED)", "8X (UNTESTED)"};
        return t[std::clamp(v, 0, kRenderResCount - 1)];
    }
    // The internal resolution the GS draws at: the larger of RENDER RESOLUTION and supersampling.
    uint32_t wantedInternalScale(int renderRes, int aa, int aniso)
    {
        uint32_t s = static_cast<uint32_t>(renderResScale(renderRes));
        s = std::max<uint32_t>(s, static_cast<uint32_t>(ssaaAxis(aa))); // SSAA 4X/9X/16X = 2/3/4 per axis
        if (aniso > 0)
            s = std::max<uint32_t>(s, 2u); // anisotropic filtering runs in the higher-resolution pass
        return s;
    }
    void pushGsGraphics(); // defined below getValue
    const int kHdrPeak[] = {0, 400, 600, 800, 1000, 1500, 2000, 4000};
    const int kHdrPaper[] = {0, 80, 100, 150, 200, 250, 300, 400};
    constexpr int kHdrPeakCount = 8;
    constexpr int kHdrPaperCount = 8;
    // HDR availability, from the window thread (mokhdr::Reason) and what the monitor reports.
    std::atomic<int> g_hdrReason{mokhdr::kReasonNoDxgi};
    std::atomic<float> g_hdrAutoPeak{1000.0f};
    std::atomic<float> g_hdrAutoPaper{200.0f};
    // Which page's RESET TO DEFAULTS covers a setting.
    bool keyOnGraphicsPage(int k)
    {
        return k == kFilter || k == kGfxAA || k == kGfxSharpen || k == kGfxHdr || k == kGfxHdrPeak || k == kGfxHdrPaper ||
               k == kGfxFrameGen || k == kGfxHdrGamma || k == kGfxRenderRes || k == kGfxAniso || k == kGfxFrameRate ||
               k == kGfxAutoRes || k == kGfxRtOcclusion || k == kGfxRtShadows || k == kGfxRtReflections || k == kGfxPreset;
    }

    bool keyOnAudioPage(int k) { return k == kAudioMaster || k == kAudioMovies || k == kAudioBackground; }

    std::mutex g_mutex;
    int g_values[kKeyCount];
    // Add-ons that are not ticked: g_values has the original game's value, g_stored the player's, which stays in the file.
    int g_stored[kKeyCount];
    mokaddon::State g_addons; // read once at start-up
    void applyAddonsLocked()
    {
        for (int i = 0; i < kKeyCount; ++i)
            g_values[i] = g_addons.value(kKeys[i].name, g_stored[i]);
    }
    std::atomic<uint32_t> g_generation{1};
    std::atomic<int> g_monitorCount{1};
    // Time (steady clock, ms) of the last movie picture; a movie counts as playing for 300 ms after.
    std::atomic<int64_t> g_lastMovieFrameMs{-100000};
    int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    bool moviePlaying() { return nowMs() - g_lastMovieFrameMs.load() < 300; }

    // Shape (width / height) of the window's drawing area. In 16:9 mode the picture fills the
    // whole window and the 3D camera is widened to this shape, so a maximised window or another
    // monitor shape shows no side bars and nothing is squashed.
    std::atomic<float> g_screenAspect{16.0f / 9.0f};
    float wideAspect() { return std::clamp(g_screenAspect.load(), 4.0f / 3.0f, 32.0f / 9.0f); }
    // Camera aspect factor: always the PCSX2 16:9 patch value (1.328125), whatever the window shape.
    // Other values (a*0.75 for a 2560x1369 window gives 1.40) send the game's camera into the walls
    // once Rau moves (tavern, 2026-12-21), so the picture is fitted to the window instead.
    // PS2X_WS_EXACT=1 restores the per-window value for investigation (ultrawide work).
    float cameraAspectFactor()
    {
        static const bool exact = [] { const char *e = std::getenv("PS2X_WS_EXACT"); return e && e[0] == '1'; }();
        const float a = wideAspect();
        return (!exact || std::fabs(a - 16.0f / 9.0f) < 0.02f) ? 1.328125f : a * 0.75f;
    }
    std::atomic<int> g_fpsMode{0}; // fps_counter for the window thread, which must not wait for a settings save
    std::atomic<bool> g_widescreen{true};
    std::atomic<bool> g_ultrawide{false};
    std::atomic<bool> g_loaded{false};
    std::atomic<bool> g_rendererVulkan{false}; // the renderer this run uses: read once at start-up
    std::atomic<bool> g_rendererChoice{false}; // renderer=vulkan in the file (the RENDERER row), used next start
    // Ultrawide picture aspect (window shape, 16:9 .. 32:9) when that mode is on and the window is
    // wider than 16:9; otherwise 16:9.
    float ultraAspect()
    {
        const float a = g_screenAspect.load();
        return (g_ultrawide.load() && a > 16.0f / 9.0f + 0.02f) ? std::min(a, 32.0f / 9.0f) : 16.0f / 9.0f;
    }
    // Horizontal camera scale for Build. The camera matches PCSX2 (its 16:9 patch values) in 4:3,
    // 16:9 and at every render resolution; only experimental ultrawide widens it, sideways only, by
    // the window's extra width over 16:9.
    float cameraXScale() { return g_widescreen.load() ? (16.0f / 9.0f) / ultraAspect() : 1.0f; }
    void applyAspectFlags(int aspect)
    {
        g_widescreen.store(aspect != 1);
        g_ultrawide.store(aspect == 2);
    }

    // Whether the renderer for a renderer= word (runtime/mok_renderers.h) is Vulkan. One that is not in this build is
    // replaced by one that is; from: who asked, for the log.
    constexpr unsigned kBuilt = MOK_BUILT_RENDERERS;
    constexpr bool kDefaultVulkan = mokrenderer::defaultOf(kBuilt) == mokrenderer::kVulkan;
    bool usesVulkan(const char *word, const char *from)
    {
        const int wanted = mokrenderer::find(word), used = mokrenderer::effective(wanted, kBuilt);
        if (wanted != mokrenderer::kProcessor && wanted != used)
            std::fprintf(stderr, "[renderer] %s: %s is not in this build (built: %s)\n", from, mokrenderer::kRenderers[wanted].id,
                         mokrenderer::listOf(kBuilt).c_str());
        return used == mokrenderer::kVulkan;
    }

    // The RENDERER row (graphics page). Its value is the text line renderer=opengl|vulkan, not a number
    // in kKeys, so the row uses the one key number past the table. With one renderer there is nothing to choose.
    constexpr int kRendererRow = kKeyCount;
    constexpr bool kRendererChoice = (kBuilt & (kBuilt - 1u)) != 0u;
    bool rendererForced() // PS2X_RENDERER overrides the file
    {
        const char *r = std::getenv("PS2X_RENDERER");
        return r && r[0];
    }
    bool rendererRowEnabled() { return kRendererChoice && !rendererForced(); }
    const char *rendererText(bool vulkan) { return vulkan ? "VULKAN" : "DIRECT3D 11"; }
    // The row's value. A greyed row cannot be selected (so its hint never shows): the value says why.
    std::string rendererValueText()
    {
        if (!kBuilt)
            return "PROCESSOR";
        if (!kRendererChoice)
            return std::string(rendererText(kDefaultVulkan)) + (gshires::available() ? " (NO OTHER)" : " (FAILED)");
        if (rendererForced())
            return std::string(rendererText(g_rendererVulkan.load())) + " (FORCED)";
        return rendererText(g_rendererChoice.load());
    }

    // The AUTOMATIC RESOLUTION row. PS2X_AUTO_RES overrides the setting; the greyed row then says so, as RENDERER does.
    bool autoResForced()
    {
        const char *e = std::getenv("PS2X_AUTO_RES");
        return e && e[0];
    }
    std::string autoResText(int v)
    {
        if (autoResForced())
            return std::getenv("PS2X_AUTO_RES")[0] != '0' ? "ON (FORCED)" : "OFF (FORCED)";
        return v ? "ON" : "OFF";
    }

    // Ray tracing works with 60 real pictures a second or fewer, not with the redrawn ones of the higher rates: they need the
    // GPU. Frame generation takes the place of those rates and draws 60. Whether it can run is known once the Vulkan window
    // shows pictures; until then it counts as running, because the renderer gets ready for ray tracing only at the start.
    std::atomic<bool> g_windowRuns{false};
    bool rayTracingRate(int frameRate, bool frameGeneration)
    {
        return frameRate == 30 || frameRate == 60 || (frameGeneration && (!g_windowRuns.load() || !mokhfps::frameGenerationBlocked()));
    }
    // The RT rows: a greyed row cannot be selected, so its value says why.
    constexpr const char *kRayTracingBlocked[] = {"NEEDS VULKAN", "NOT ON THIS GPU", "NEEDS 2X OR MORE", "NOT ABOVE 60 FPS"};
    const char *rayTracingBlocked(int renderScale, int frameRate, bool frameGeneration)
    {
        if (!g_rendererVulkan.load())
            return kRayTracingBlocked[0];
        if (gsrt::g_support.load() == gsrt::kNone)
            return kRayTracingBlocked[1];
        if (renderScale < 2)
            return kRayTracingBlocked[2];
        return rayTracingRate(frameRate, frameGeneration) ? nullptr : kRayTracingBlocked[3];
    }

    std::filesystem::path settingsPath()
    {
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::current_path(ec);
        if (ec)
            dir = ".";
        return dir / "pc_settings.ini";
    }

    int getValue(Key k)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_values[k];
    }

    void pushRayTracing()
    {
        const int rate = kFrameRates[std::clamp(getValue(kGfxFrameRate), 0, kFrameRateCount - 1)];
        const int features = (getValue(kGfxRtOcclusion) ? gsrt::kOcclusion : 0) | (getValue(kGfxRtShadows) ? gsrt::kShadows : 0) |
                             (getValue(kGfxRtReflections) ? gsrt::kReflections : 0);
        gsrt::setMode(rayTracingRate(rate, getValue(kGfxFrameGen) != 0) ? features : 0);
    }

    void pushGsGraphics()
    {
        const int rate = kFrameRates[std::clamp(getValue(kGfxFrameRate), 0, kFrameRateCount - 1)];
        eeframerate::setTarget(rate == 30 ? 30 : 60);
        mokhfps::setTarget(rate);
        mokhfps::setFrameGeneration(getValue(kGfxFrameGen) != 0 && rate != 30); // needs a new picture every vblank
        // The file may ask for more than this card is offered.
        const uint32_t scale = wantedInternalScale(getValue(kGfxRenderRes), getValue(kGfxAA), getValue(kGfxAniso));
        gshires::setWantedScale(gshires::available() ? std::min(scale, std::max(4u, gshires::highestScale())) : scale);
        gshires::setWantedAniso(anisoSamples(getValue(kGfxAniso)));
        gshires::setAutoRes(getValue(kGfxAutoRes) != 0);
        pushRayTracing();
    }

    // renderer: the new text of the renderer= line, or nullptr to keep the file's line as it is.
    bool saveLocked(const char *renderer = nullptr)
    {
        // The file is shared: controls.* lines belong to mok_controls.cpp and a launcher may add
        // its own keys, so every line this table does not own is kept.
        static const char *kHeader = "# Mark of Kri PC port settings (changed from PC SETTINGS in the game's Options menu)";
        std::lock_guard<std::mutex> fileLock(mokctl::iniFileMutex());
        std::vector<std::string> keep;
        {
            std::ifstream in(settingsPath());
            std::string line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line == kHeader)
                    continue;
                const size_t eq = line.find('=');
                bool owned = false;
                if (eq != std::string::npos)
                {
                    // Also "key = x", which the launcher reads as the same key.
                    std::string key = line.substr(0, eq);
                    key.erase(0, key.find_first_not_of(" \t"));
                    key.erase(key.find_last_not_of(" \t") + 1);
                    for (int i = 0; i < kKeyCount; ++i)
                        owned = owned || key == kKeys[i].name;
                    owned = owned || (renderer && key == "renderer") || key == mokaddon::kOldRayTracing;
                }
                if (!owned)
                    keep.push_back(line);
            }
        }
        // Write a temporary file and swap it in (as mok_controls.cpp and the launcher do), so a crash
        // never leaves half a settings file.
        const std::filesystem::path path = settingsPath();
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        std::error_code ec;
        {
            std::ofstream out(tmp, std::ios::trunc);
            out << kHeader << "\n";
            for (int i = 0; i < kKeyCount; ++i)
                out << kKeys[i].name << "=" << g_stored[i] << "\n";
            if (renderer)
                out << "renderer=" << renderer << "\n";
            for (const std::string &l : keep)
                out << l << "\n";
            out.close();
            if (!out)
            {
                std::fprintf(stderr, "[pcsettings] cannot write %s\n", tmp.string().c_str());
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::fprintf(stderr, "[pcsettings] cannot replace %s (%s)\n", path.string().c_str(), ec.message().c_str());
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    }

    // Graphics presets (mok_presets.h). These three belong to g_mutex.
    mokpreset::Memory g_presetMemory;
    mokpreset::Choice g_presetChoice; // Automatic's last one, for the hint of the row
    mokpreset::Settings presetSettingsLocked()
    {
        mokpreset::Settings s{};
        for (size_t i = 0; i < s.size(); ++i)
            s[i] = g_values[kPresetKeys[i]];
        return s;
    }
    mokpreset::Pc presetPc()
    {
        mokpreset::Pc pc = mokpreset::queryPc(getValue(kMonitor));
        pc.above60 = g_rendererVulkan.load() && g_addons.on("high_fps");
        pc.rateTaken = getValue(kGfxFrameGen) || getValue(kGfxRtOcclusion) || getValue(kGfxRtShadows) || getValue(kGfxRtReflections);
        return pc;
    }
    void choosePresetLocked(int wanted, const mokpreset::Pc &pc)
    {
        mokpreset::Settings s = presetSettingsLocked();
        mokpreset::choose(wanted, g_values[kGfxPreset], s, g_presetMemory, pc);
        g_stored[kGfxPreset] = g_values[kGfxPreset];
        for (size_t i = 0; i < s.size(); ++i)
        {
            const Key k = kPresetKeys[i];
            const int v = g_addons.value(kKeys[k].name, s[i]);
            if (v != g_values[k]) // the hidden value of an add-on that is not ticked stays the player's
                g_values[k] = g_stored[k] = v;
        }
        if (wanted == mokpreset::kAutomatic)
        {
            g_presetChoice = mokpreset::decide(pc);
            std::fprintf(stderr, "[pcsettings] automatic graphics: %s\n", g_presetChoice.reason.c_str());
        }
    }
    void setPreset(int wanted)
    {
        const mokpreset::Pc pc = wanted == mokpreset::kAutomatic ? presetPc() : mokpreset::Pc();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            choosePresetLocked(wanted, pc);
            saveLocked();
        }
        pushGsGraphics();
        g_generation.fetch_add(1);
    }

    // Only the file changes: the running renderer stays until the game is started again.
    void setRendererChoice(bool vulkan)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_rendererChoice.load() == vulkan)
                return;
            g_rendererChoice.store(vulkan);
            saveLocked(vulkan ? "vulkan" : "opengl");
        }
        g_generation.fetch_add(1);
    }

    void setValue(Key k, int v)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_values[k] == v)
                return;
            g_values[k] = v;
            g_stored[k] = v;
            if (mokpreset::breaks(g_values[kGfxPreset], kKeys[k].name))
                g_values[kGfxPreset] = g_stored[kGfxPreset] = mokpreset::kCustom;
            saveLocked();
        }
        if (k == kAspect)
            applyAspectFlags(getValue(kAspect));
        if (k == kFpsCounter)
            g_fpsMode.store(v);
        if (k == kGfxRtOcclusion || k == kGfxRtShadows || k == kGfxRtReflections)
            pushRayTracing();
        if (k == kGfxFrameGen || k == kGfxRenderRes || k == kGfxAA || k == kGfxAniso || k == kGfxFrameRate || k == kGfxAutoRes)
            pushGsGraphics();
        g_generation.fetch_add(1);
        if ((k == kMonitor || k == kGfxFrameGen || k == kGfxRtOcclusion || k == kGfxRtShadows || k == kGfxRtReflections) &&
            getValue(kGfxPreset) == mokpreset::kAutomatic)
            setPreset(mokpreset::kAutomatic); // it depends on them
    }

    void resetAudioDefaults()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < kKeyCount; ++i)
            if (keyOnAudioPage(i))
                g_values[i] = g_stored[i] = kKeys[i].def;
        saveLocked();
    }

    // Puts the settings shown on one page (graphics or display) back to their defaults.
    void resetPageDefaults(bool graphicsPage)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (int i = 0; i < kKeyCount; ++i)
                if (keyOnGraphicsPage(i) == graphicsPage && !keyOnAudioPage(i))
                    g_stored[i] = kKeys[i].def;
            applyAddonsLocked();
            if (graphicsPage)
                g_values[kGfxPreset] = g_stored[kGfxPreset] = mokpreset::find(presetSettingsLocked(), g_addons);
            // Back to the build's default renderer; a greyed RENDERER row leaves the file's line alone.
            const bool renderer = graphicsPage && rendererRowEnabled() && g_rendererChoice.load() != kDefaultVulkan;
            if (renderer)
                g_rendererChoice.store(kDefaultVulkan);
            saveLocked(renderer ? mokrenderer::wordOf(mokrenderer::defaultOf(kBuilt)) : nullptr);
        }
        pushGsGraphics();
        applyAspectFlags(getValue(kAspect));
        g_fpsMode.store(getValue(kFpsCounter));
        g_generation.fetch_add(1);
        if (getValue(kGfxPreset) == mokpreset::kAutomatic) // the display page: another monitor
            setPreset(mokpreset::kAutomatic);
    }

    // ---------------------------------------------------------------------------------------
    // Guest memory helpers
    // ---------------------------------------------------------------------------------------
    inline uint32_t rd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }
    inline void wr32(uint8_t *rdram, uint32_t a, uint32_t v)
    {
        std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4);
    }
    inline float rdF(const uint8_t *rdram, uint32_t a)
    {
        float v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }
    inline void wrF(uint8_t *rdram, uint32_t a, float v)
    {
        std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4);
    }
    std::string rdStr(const uint8_t *rdram, uint32_t a, size_t maxLen = 512)
    {
        std::string s;
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char c = static_cast<char>(rdram[(a + i) & PS2_RAM_MASK]);
            if (!c)
                break;
            s.push_back(c);
        }
        return s;
    }
    inline void returnTo(R5900Context *ctx) { ctx->pc = GPR_U32(ctx, 31); }

    // Runs the original of a hooked function, then done(). The original can hand control to the scheduler before it
    // is finished; the rest then runs later, from the function table, and nothing of the hook is left on the host
    // stack. In that case the table entry of the return address is taken over until the call really returns there.
    struct UnfinishedCall
    {
        uint32_t sp;
        std::function<void()> done;
    };
    struct ReturnPoint
    {
        PS2Runtime::RecompiledFunction original = nullptr;
        std::vector<UnfinishedCall> calls;
    };
    std::unordered_map<uint32_t, ReturnPoint> g_returnPoints; // only the thread that runs game code uses this

    void lateReturn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        auto it = g_returnPoints.find(pc);
        if (it == g_returnPoints.end())
            return; // cannot happen: entries stay as long as this function is in the table
        const PS2Runtime::RecompiledFunction original = it->second.original;
        std::vector<UnfinishedCall> &calls = it->second.calls;
        for (size_t i = calls.size(); i-- > 0u;)
        {
            if (calls[i].sp != GPR_U32(ctx, 29))
                continue; // another thread or a deeper call passing the same address
            const std::function<void()> done = std::move(calls[i].done);
            calls.erase(calls.begin() + static_cast<std::ptrdiff_t>(i));
            done();
            static const bool debug = std::getenv("PS2X_PC_DEBUG") != nullptr;
            static uint32_t count = 0u;
            if (debug && ((++count) <= 3u || count % 1000u == 0u))
                std::fprintf(stderr, "[pcsettings] hooked call finished late, back at 0x%x (%u so far)\n", pc, count);
            break;
        }
        if (calls.empty())
        {
            runtime->registerFunction(pc, original);
            g_returnPoints.erase(it);
        }
        original(rdram, ctx, runtime);
    }

    template <typename Done>
    void callThen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction function, Done done)
    {
        const uint32_t ra = GPR_U32(ctx, 31), sp = GPR_U32(ctx, 29);
        function(rdram, ctx, runtime);
        if (ctx->pc == ra && GPR_U32(ctx, 29) == sp)
        {
            done();
            return;
        }
        if (!runtime->hasFunction(ra))
            return;
        ReturnPoint &point = g_returnPoints[ra];
        if (!point.original)
        {
            point.original = runtime->lookupFunction(ra);
            runtime->registerFunction(ra, &lateReturn);
        }
        // A call that never came back (its thread was ended) left an entry with the same stack: this one replaces it.
        point.calls.erase(std::remove_if(point.calls.begin(), point.calls.end(),
                                         [&](const UnfinishedCall &call) { return call.sp == sp; }),
                          point.calls.end());
        point.calls.push_back({sp, std::function<void()>(done)});
    }

    bool iequals(const char *a, const char *b)
    {
        for (;; ++a, ++b)
        {
            const int ca = std::toupper(static_cast<unsigned char>(*a));
            const int cb = std::toupper(static_cast<unsigned char>(*b));
            if (ca != cb)
                return false;
            if (!ca)
                return true;
        }
    }

    // Script variables (StaticHash<StaticString<32>, dvar>).
    struct Vars
    {
        uint8_t *rdram;
        uint32_t hash;

        uint32_t find(const char *name) const
        {
            const uint32_t entries = rd32(rdram, hash);
            const uint32_t count = rd32(rdram, hash + 4);
            if (!entries || count > 8192)
                return 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t e = entries + i * 0x48u;
                const char *n = reinterpret_cast<const char *>(rdram + (e & PS2_RAM_MASK));
                if (iequals(n, name))
                    return e;
            }
            return 0;
        }
        float num(const char *name) const
        {
            // "Set x,0" keeps the value as text (type 0); Get*/GetPad store a float (type 1).
            const uint32_t e = find(name);
            if (!e)
                return 0.0f;
            if (rd32(rdram, e + 0x44) == 1u)
                return rdF(rdram, e + 0x40);
            return static_cast<float>(std::atof(rdStr(rdram, e + 0x20, 32).c_str()));
        }
        void setNum(const char *name, float v) const
        {
            if (const uint32_t e = find(name))
            {
                std::memset(rdram + ((e + 0x20) & PS2_RAM_MASK), 0, 32);
                wrF(rdram, e + 0x40, v);
                wr32(rdram, e + 0x44, 1u);
            }
        }
        void setText(const char *name, const std::string &text) const
        {
            if (const uint32_t e = find(name))
            {
                uint8_t *p = rdram + ((e + 0x20) & PS2_RAM_MASK);
                std::memset(p, 0, 32);
                std::memcpy(p, text.data(), std::min<size_t>(text.size(), 31));
                wr32(rdram, e + 0x44, 0u);
            }
        }
    };

    bool debugOn()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_PC_DEBUG"); return v && v[0] == '1'; }();
        return on;
    }
    void dumpVar(const Vars &vars, const char *name)
    {
        const uint32_t e = vars.find(name);
        if (!e)
        {
            std::fprintf(stderr, "[pcsettings:dbg] %s missing\n", name);
            return;
        }
        std::fprintf(stderr, "[pcsettings:dbg] %s @%08x text='%s' f=%g bits=%08x type=%u\n", name, e,
                     rdStr(vars.rdram, e + 0x20, 32).c_str(), rdF(vars.rdram, e + 0x40), rd32(vars.rdram, e + 0x40),
                     rd32(vars.rdram, e + 0x44));
    }

    // ---------------------------------------------------------------------------------------
    // Menu model
    // ---------------------------------------------------------------------------------------
    constexpr int kRows = 8;      // rows the script draws
    constexpr int kRowY0 = -112;  // must match the script below
    constexpr int kRowDY = 26;
    constexpr int kLabelX = -260; // left edge used before the layout is worked out
    constexpr float kRowScale = 0.75f;
    constexpr float kHintScale = 0.6f;
    constexpr float kColumnGap = 48.0f;

    // Approximate advance of the game's menu font at scale 1, in text units (640 across the
    // screen). Used only to centre lines, so a few units off is fine.
    float textWidth(const std::string &t, float scale)
    {
        float w = 0.0f;
        for (size_t i = 0; i < t.size(); ++i)
        {
            const char c = t[i];
            if (c == '~')
            {
                const size_t e = t.find('~', i + 1);
                if (e != std::string::npos)
                {
                    w += 24.0f; // a button icon
                    i = e;
                    continue;
                }
            }
            if (c == ' ')
                w += 10.0f;
            else if (c == 'I' || c == '1' || c == '.' || c == ',' || c == ':')
                w += 8.0f;
            else if (c == 'M' || c == 'W')
                w += 19.0f;
            else
                w += 16.0f;
        }
        return w * scale;
    }

    // Where the current page's lines start (filled by fillVars, read by the mouse test).
    struct Layout
    {
        float labelX = kLabelX;
        float right = 300.0f;
    };
    Layout g_layout;

    enum class RowKind
    {
        Link,
        Choice,
        Action,
        Binding // CONTROLS pages: cross captures a new key/button, square clears it
    };
    struct Row
    {
        std::string label;
        std::string value;
        std::string hint0;
        std::string hint1;
        RowKind kind = RowKind::Choice;
        bool enabled = true;
        int key = -1;     // Choice: setting key
        int target = -1;  // Link: page
        int choices = 0;  // Choice: number of values
        int ctlId = -1;   // CONTROLS pages: mokctl option id (Choice) or action (Binding)
    };

    enum Page
    {
        kPageRoot = 0,
        kPageDisplay = 1,
        kPageGraphics = 2,
        // CONTROLS pages, modelled by mok_controls.cpp (kPageControls + mokctl::Page).
        kPageControls = 3,
        kPageKeys = 4,
        kPagePad = 5,
        kPageAudio = 6
    };
    void resetShownPage(int page)
    {
        if (page == kPageAudio)
            resetAudioDefaults();
        else
            resetPageDefaults(page == kPageGraphics);
    }
    bool controlsPage(int page) { return page >= kPageControls && page <= kPagePad; }
    mokctl::Page ctlPage(int page) { return static_cast<mokctl::Page>(page - kPageControls); }
    int parentPage(int page) { return (page == kPageKeys || page == kPagePad) ? kPageControls : kPageRoot; }

    std::vector<Row> buildControlsRows(int page)
    {
        std::vector<Row> rows;
        for (const mokctl::MenuRow &m : mokctl::menuRows(ctlPage(page)))
        {
            Row r;
            r.label = m.label;
            r.value = m.value;
            r.hint0 = m.hint0;
            r.hint1 = m.hint1;
            r.enabled = m.enabled;
            r.choices = m.choices;
            r.ctlId = m.id;
            switch (m.kind)
            {
            case mokctl::RowKind::Link:
                r.kind = RowKind::Link;
                r.target = kPageControls + m.link;
                break;
            case mokctl::RowKind::Choice:
                r.kind = RowKind::Choice;
                break;
            case mokctl::RowKind::Binding:
                r.kind = RowKind::Binding;
                break;
            case mokctl::RowKind::Action:
                r.kind = RowKind::Action;
                break;
            }
            rows.push_back(r);
        }
        return rows;
    }

    struct MenuState
    {
        bool open = false;
        bool first = true;
        int context = 0; // 0 title screen, 1 pause menu
        int page = kPageRoot;
        int sel = 0;
        int top = 0;
        uint32_t prevKeys = 0;
        // Buttons gathered by "Print PcKey<n>" since the last PcInput (one script variable, pc_k,
        // is read eight times instead of keeping eight: the game's variable table is small).
        uint32_t keyAccum = 0;
        bool usageReported = false;
        std::chrono::steady_clock::time_point holdStart{};
        std::chrono::steady_clock::time_point lastRepeat{};
        uint32_t mouseMoveSeen = 0;
        uint32_t clickLSeen = 0;
        uint32_t clickRSeen = 0;
        uint32_t wheelSeen = 0;
    };
    MenuState g_menu;

    // Mouse, from the presenter (window thread), in the game's text coordinates.
    std::atomic<float> g_mouseX{0.0f};
    std::atomic<float> g_mouseY{0.0f};
    std::atomic<uint32_t> g_mouseMoves{0};
    std::atomic<uint32_t> g_clicksL{0};
    std::atomic<uint32_t> g_clicksR{0};

    // QUIT TO DESKTOP (mok_quit.h).
    mokquit::Question g_quitQuestion;
    mokquit::Request g_quitRequest;

    std::string windowModeText(int v)
    {
        static const char *t[] = {"WINDOWED", "BORDERLESS FULLSCREEN", "FULLSCREEN"};
        return t[std::clamp(v, 0, 2)];
    }

    const char *upscalingText(int v)
    {
        static const char *t[] = {"SMOOTH", "SHARP PIXELS", "HIGH QUALITY"};
        return t[std::clamp(v, 0, 2)];
    }
    const char *fpsCounterText(int v)
    {
        static const char *t[] = {"OFF", "FPS", "DETAILS"};
        return t[std::clamp(v, 0, 2)];
    }
    const char *sharpenText(int v)
    {
        static const char *t[] = {"OFF", "LOW", "MEDIUM", "HIGH"};
        return t[std::clamp(v, 0, 3)];
    }

    std::string presetText(int v)
    {
        std::string t = mokpreset::kNames[std::clamp(v, 0, mokpreset::kPresetCount - 1)];
        std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return t;
    }

    std::vector<Row> buildGraphicsRows()
    {
        std::vector<Row> rows;
        if (mokpreset::shown(g_addons))
        {
            static const char *kHints[mokpreset::kPresetCount][2] = {
                {"", ""}, // g_presetChoice
                {"THE ORIGINAL RESOLUTION:", "FOR WEAK GRAPHICS CARDS"},
                {"2X, SMOOTH EDGES AND CLEAR", "TEXTURES: FOR MOST CARDS"},
                {"3X AND THE CLEAREST TEXTURES:", "FOR GOOD GRAPHICS CARDS"},
                {"4X AND THE CLEAREST TEXTURES:", "FOR FAST GRAPHICS CARDS"},
                {"YOUR OWN MIX OF THE SETTINGS", "BELOW"},
            };
            std::lock_guard<std::mutex> lock(g_mutex);
            const int v = std::clamp(g_values[kGfxPreset], 0, mokpreset::kPresetCount - 1);
            Row r;
            r.label = "GRAPHICS PRESET";
            r.key = kGfxPreset;
            r.choices = mokpreset::customOffered(v, g_presetMemory) ? mokpreset::kPresetCount : mokpreset::kCustom;
            r.value = presetText(v);
            r.hint0 = v == mokpreset::kAutomatic ? g_presetChoice.hint0 : kHints[v][0];
            r.hint1 = v == mokpreset::kAutomatic ? g_presetChoice.hint1 : kHints[v][1];
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "UPSCALING";
            r.key = kFilter;
            r.choices = 3;
            r.value = upscalingText(getValue(kFilter));
            r.hint0 = "HOW THE PICTURE IS ENLARGED:";
            r.hint1 = "HIGH QUALITY KEEPS IT CLEANEST";
            rows.push_back(r);
        }
        const bool gpu = gshires::available();
        const bool lowEnd = gshires::lowEnd();
        {
            Row r;
            r.label = "RENDER RESOLUTION";
            r.key = kGfxRenderRes;
            r.choices = lowEnd ? 3 : 4;
            while (r.choices < kRenderResCount && !lowEnd && renderResScale(r.choices) <= static_cast<int>(gshires::highestScale()))
                ++r.choices; // for the fastest cards, not tested on many
            if (!gpu)
            {
                r.enabled = false;
                r.value = "NATIVE";
                r.hint0 = "NEEDS THE GPU RENDERER";
                r.hint1 = "(A DIRECT3D 11 GRAPHICS CARD)";
            }
            else
            {
                const int v = std::clamp(getValue(kGfxRenderRes), 0, r.choices - 1);
                r.value = renderResText(v);
                r.hint0 = "DRAWS THE 3D WORLD WITH MORE";
                r.hint1 = v == 0 ? "PIXELS: 512 X 448 AS ON PS2"
                                 : (std::string("PIXELS: ") + std::to_string(512 * renderResScale(v)) + " X " + std::to_string(448 * renderResScale(v)));
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "AUTOMATIC RESOLUTION";
            r.key = kGfxAutoRes;
            r.choices = 2;
            r.value = gpu ? autoResText(getValue(kGfxAutoRes)) : "OFF";
            r.enabled = gpu && !autoResForced();
            r.hint0 = "KEEPS THE GAME SMOOTH: 3X AND";
            r.hint1 = "MORE GO LOWER IN HEAVY SCENES";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "ANTI-ALIASING";
            r.key = kGfxAA;
            // Supersampling needs the GPU renderer; 16X is left out on integrated or small GPUs.
            r.choices = !gpu ? kAaSsaaFirst : (lowEnd ? kAaCount - 1 : kAaCount);
            const int v = std::clamp(getValue(kGfxAA), 0, r.choices - 1);
            r.value = aaText(v);
            if (v >= kAaSsaaFirst)
            {
                const int k = ssaaAxis(v);
                r.hint0 = std::string("EVERY PIXEL FROM ") + std::to_string(k * k) + " SAMPLES:";
                r.hint1 = "THE SMOOTHEST EDGES (SLOWEST)";
            }
            else if (v == kAaSmaa)
            {
                r.hint0 = "SMAA: SHARP, CLEAN EDGES";
                r.hint1 = "AT LITTLE COST";
            }
            else
            {
                r.hint0 = "SMOOTHS JAGGED EDGES; SSAA 4X";
                r.hint1 = lowEnd && gpu ? "16X NEEDS A FASTER GPU" : "TO 16X SUPERSAMPLE FOR THE BEST";
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "SHARPENING";
            r.key = kGfxSharpen;
            r.choices = 4;
            r.value = sharpenText(getValue(kGfxSharpen));
            r.hint0 = "BRINGS OUT TEXTURE DETAIL";
            r.hint1 = "WITHOUT HARSH OUTLINES";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "TEXTURE FILTERING";
            r.key = kGfxAniso;
            r.choices = kAnisoCount;
            if (!gpu)
            {
                r.enabled = false;
                r.value = "STANDARD";
                r.hint0 = "NEEDS THE GPU RENDERER";
                r.hint1 = "(A DIRECT3D 11 GRAPHICS CARD)";
            }
            else
            {
                const int v = std::clamp(getValue(kGfxAniso), 0, kAnisoCount - 1);
                r.value = anisoText(v);
                r.hint0 = "SHARPER TEXTURES ON FLOORS";
                r.hint1 = v > 0 ? "AND WALLS (DRAWS AT 2X OR MORE)" : "AND WALLS SEEN AT AN ANGLE";
            }
            rows.push_back(r);
        }
        struct RtRow
        {
            Key key;
            const char *label, *hint0, *hint1;
        };
        static const RtRow kRtRows[] = {
            {kGfxRtOcclusion, "RT SHADING", "RAY TRACED: SOFT SHADING WHERE", "THINGS MEET (EXPERIMENTAL)"},
            {kGfxRtShadows, "RT SHADOWS", "RAY TRACED SHADOWS IN PLACE OF", "THE ORIGINAL (EXPERIMENTAL)"},
            {kGfxRtReflections, "RT REFLECTIONS", "RAY TRACED: WATER MIRRORS WHAT", "IS AROUND IT (EXPERIMENTAL)"},
        };
        const char *rtBlocked = rayTracingBlocked(static_cast<int>(wantedInternalScale(getValue(kGfxRenderRes), getValue(kGfxAA), getValue(kGfxAniso))),
                                                  kFrameRates[std::clamp(getValue(kGfxFrameRate), 0, kFrameRateCount - 1)], getValue(kGfxFrameGen) != 0);
        for (const RtRow &t : kRtRows)
        {
            Row r;
            r.label = t.label;
            r.key = t.key;
            r.choices = 2;
            const bool on = getValue(t.key) != 0;
            r.enabled = !rtBlocked;
            r.value = rtBlocked ? rtBlocked : on ? "ON" : "OFF";
            r.hint0 = t.hint0;
            r.hint1 = t.hint1;
            if (on && gsrt::g_support.load() == gsrt::kNextStart)
            {
                r.hint0 = "SAVED: RESTART THE GAME";
                r.hint1 = "TO SWITCH RAY TRACING ON";
            }
            rows.push_back(r);
        }
        const int hdrReason = g_hdrReason.load();
        const bool hdrOn = getValue(kGfxHdr) != 0;
        {
            Row r;
            r.label = "HDR";
            r.key = kGfxHdr;
            r.choices = 2;
            if (hdrReason != mokhdr::kReasonOk)
            {
                r.enabled = false;
                r.value = "UNAVAILABLE";
                switch (hdrReason)
                {
                case mokhdr::kReasonWindowsHdrOff:
                    r.hint0 = "TURN ON USE HDR IN";
                    r.hint1 = "WINDOWS DISPLAY SETTINGS";
                    break;
                case mokhdr::kReasonNoInterop:
                    r.hint0 = "THE GRAPHICS DRIVER CANNOT";
                    r.hint1 = "SHARE OPENGL WITH DIRECT3D";
                    break;
                case mokhdr::kReasonPresentFailed:
                    r.hint0 = "HDR COULD NOT START";
                    r.hint1 = "ON THIS MONITOR";
                    break;
                default:
                    r.hint0 = "NO HDR OUTPUT FOUND";
                    r.hint1 = "FOR THIS MONITOR";
                    break;
                }
            }
            else
            {
                r.value = hdrOn ? "ON" : "OFF";
                r.hint0 = "BRIGHTER HIGHLIGHTS ON";
                r.hint1 = "AN HDR MONITOR";
            }
            rows.push_back(r);
        }
        const bool hdrRowsOn = hdrOn && hdrReason == mokhdr::kReasonOk;
        {
            Row r;
            r.label = "PEAK BRIGHTNESS";
            r.key = kGfxHdrPeak;
            r.choices = kHdrPeakCount;
            const int v = kHdrPeak[std::clamp(getValue(kGfxHdrPeak), 0, kHdrPeakCount - 1)];
            r.value = v == 0 ? "AUTO" : std::to_string(v) + " NITS";
            r.enabled = hdrRowsOn;
            r.hint0 = "BRIGHTEST LIGHTS AND FIRE";
            r.hint1 = "MONITOR REPORTS " + std::to_string(static_cast<int>(g_hdrAutoPeak.load())) + " NITS";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "PAPER WHITE";
            r.key = kGfxHdrPaper;
            r.choices = kHdrPaperCount;
            const int v = kHdrPaper[std::clamp(getValue(kGfxHdrPaper), 0, kHdrPaperCount - 1)];
            r.value = v == 0 ? "AUTO" : std::to_string(v) + " NITS";
            r.enabled = hdrRowsOn;
            r.hint0 = "BRIGHTNESS OF NORMAL WHITE";
            r.hint1 = "AUTO FOLLOWS WINDOWS";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "HDR GAMMA";
            r.key = kGfxHdrGamma;
            r.choices = 2;
            r.value = getValue(kGfxHdrGamma) == 0 ? "SRGB" : "2.2";
            r.enabled = hdrRowsOn;
            r.hint0 = "SRGB MATCHES HDR OFF IN WINDOWS";
            r.hint1 = "2.2 GIVES DEEPER SHADOWS";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "FRAME RATE";
            r.key = kGfxFrameRate;
            r.choices = g_rendererVulkan.load() ? kFrameRateCount : 2; // more than 60 needs the Vulkan renderer
            const int v = std::clamp(getValue(kGfxFrameRate), 0, r.choices - 1);
            r.value = frameRateText(v);
            r.hint0 = v ? "60 IN PLAY IF THE PC KEEPS UP;" : "THE ORIGINAL PLAYS AT 60";
            r.hint1 = v ? "MENUS STAY AT 30 AS ON PS2" : "60 RUNS THE PS2 CPU FASTER";
            if (v > 1 && !mokhfps::supported())
            {
                r.hint0 = "STAYS AT 60: IT NEEDS THE GAME";
                r.hint1 = "DRAWN BY THE GRAPHICS CARD";
            }
            else if (v > 1 && wantedInternalScale(getValue(kGfxRenderRes), getValue(kGfxAA), getValue(kGfxAniso)) < 2u)
            {
                r.value = "60: NEEDS 2X";
                r.hint0 = "STAYS AT 60 FOR NOW: IT NEEDS";
                r.hint1 = "RENDER RESOLUTION 2X OR MORE";
            }
            else if (v > 1)
            {
                r.hint0 = v == kFrameRateCount - 1 ? "AS FAST AS THE SCREEN SHOWS;" : "SMOOTHER MOTION, UP TO WHAT THE";
                r.hint1 = v == kFrameRateCount - 1 ? "NEEDS A FAST GPU" : "SCREEN SHOWS; NEEDS A FAST GPU";
            }
            if (v > 1 && getValue(kGfxFrameGen) != 0 && g_rendererVulkan.load() && !mokhfps::frameGenerationBlocked())
            {
                r.hint0 = "NOT USED: FRAME GENERATION IS ON";
                r.hint1 = "AND ALWAYS SHOWS 120";
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "FRAME GENERATION";
            r.key = kGfxFrameGen;
            r.choices = 2;
            const bool on = getValue(kGfxFrameGen) != 0;
            r.value = on ? "ON: 120 FPS" : "OFF";
            r.hint0 = "EXPERIMENTAL: CAN SHOW DOUBLE";
            r.hint1 = "EDGES; FRAME RATE 120 IS CLEANER";
            const char *blocked = g_rendererVulkan.load() ? mokhfps::frameGenerationBlocked() : "NEEDS THE VULKAN RENDERER";
            if (blocked)
            {
                r.enabled = false;
                r.value = "UNAVAILABLE";
                r.hint0 = blocked;
                r.hint1 = "";
            }
            else if (on && getValue(kGfxFrameRate) == 0)
            {
                r.hint0 = "NO EFFECT AT 30 FPS: SET THE";
                r.hint1 = "FRAME RATE TO 60";
            }
            else if (on && wantedInternalScale(getValue(kGfxRenderRes), getValue(kGfxAA), getValue(kGfxAniso)) < 2u)
            {
                r.hint0 = "NO EFFECT FOR NOW: IT NEEDS";
                r.hint1 = "RENDER RESOLUTION 2X OR MORE";
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "RENDERER";
            r.key = kRendererRow;
            r.choices = 2;
            r.value = rendererValueText();
            r.enabled = rendererRowEnabled();
            // Hints are cut at 31 characters (the script's text variables).
            if (!kRendererChoice)
            {
                r.hint0 = "THE ONLY ONE INSTALLED:";
                r.hint1 = "ADD ANOTHER IN THE LAUNCHER";
            }
            else if (!gshires::available())
            {
                r.hint0 = "NO GRAPHICS CARD RENDERER";
                r.hint1 = "STARTED: THE PROCESSOR DRAWS";
            }
            else if (rendererForced())
            {
                r.hint0 = "SET BY THE ENVIRONMENT";
                r.hint1 = "VARIABLE (PS2X RENDERER)";
            }
            else if (g_rendererChoice.load() != g_rendererVulkan.load())
            {
                r.hint0 = "SAVED: RESTART THE GAME";
                r.hint1 = "TO SWITCH THE RENDERER";
            }
            else
            {
                r.hint0 = "GRAPHICS API FOR THE PICTURE";
                r.hint1 = "RESTART THE GAME TO CHANGE IT";
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.kind = RowKind::Action;
            r.label = "RESET TO DEFAULTS";
            r.hint0 = "PUT EVERY GRAPHICS SETTING";
            r.hint1 = "BACK TO ITS DEFAULT";
            rows.push_back(r);
        }
        return rows;
    }

    std::string volumeText(int v) { return v <= 0 ? "OFF" : std::to_string(std::min(v, mokvol::kSteps) * 10); }

    std::vector<Row> buildAudioRows()
    {
        std::vector<Row> rows;
        const auto add = [&](const char *label, Key key, int choices, std::string value, const char *hint0, const char *hint1) {
            Row r;
            r.label = label;
            r.key = key;
            r.choices = choices;
            r.value = std::move(value);
            r.hint0 = hint0;
            r.hint1 = hint1;
            rows.push_back(r);
        };
        add("MASTER VOLUME", kAudioMaster, mokvol::kSteps + 1, volumeText(getValue(kAudioMaster)), "EVERYTHING YOU HEAR. MUSIC AND",
            "SOUND: IN THE GAME'S OPTIONS");
        add("MOVIE VOLUME", kAudioMovies, mokvol::kSteps + 1, volumeText(getValue(kAudioMovies)), "ONLY WHILE A MOVIE PLAYS,", "ON TOP OF MASTER VOLUME");
        add("IN BACKGROUND", kAudioBackground, 2, getValue(kAudioBackground) ? "PLAY ON" : "SILENT", "THE SOUND WHILE ANOTHER",
            "WINDOW IS IN FRONT");
        Row r;
        r.kind = RowKind::Action;
        r.label = "RESET TO DEFAULTS";
        r.hint0 = "PUT EVERY AUDIO SETTING";
        r.hint1 = "BACK TO ITS DEFAULT";
        rows.push_back(r);
        return rows;
    }

    std::vector<Row> buildAllRows(int page)
    {
        std::vector<Row> rows;
        if (page == kPageRoot)
        {
            Row r;
            r.kind = RowKind::Link;
            r.label = "DISPLAY";
            r.target = kPageDisplay;
            const bool wide = g_addons.on("widescreen");
            r.hint0 = wide ? "WINDOW  RESOLUTION  ASPECT" : "WINDOW  RESOLUTION";
            r.hint1 = wide ? "VSYNC  MONITOR  MOVIES" : "VSYNC  MONITOR";
            rows.push_back(r);
            Row g;
            g.kind = RowKind::Link;
            g.label = "GRAPHICS";
            g.target = kPageGraphics;
            const bool smoothing = g_addons.on("smoothing"), hdr = g_addons.on("hdr");
            g.hint0 = smoothing ? "UPSCALING  ANTI-ALIASING" : "FRAME RATE  RENDERER";
            g.hint1 = smoothing && hdr ? "SHARPENING  HDR" : smoothing ? "SHARPENING  FRAME RATE" : hdr ? "HDR" : "";
            rows.push_back(g);
            Row a;
            a.kind = RowKind::Link;
            a.label = "AUDIO";
            a.target = kPageAudio;
            a.hint0 = "MASTER VOLUME  MOVIES";
            a.hint1 = "SOUND IN THE BACKGROUND";
            rows.push_back(a);
            Row c;
            c.kind = RowKind::Link;
            c.label = "CONTROLS";
            c.target = kPageControls;
            c.hint0 = "KEYBOARD  CONTROLLER";
            c.hint1 = "STICKS  DEADZONE";
            rows.push_back(c);
            return rows;
        }

        if (page == kPageGraphics)
            return buildGraphicsRows();
        if (page == kPageAudio)
            return buildAudioRows();
        if (controlsPage(page))
            return buildControlsRows(page);

        const int mode = getValue(kWindowMode);
        {
            Row r;
            r.label = "WINDOW MODE";
            r.key = kWindowMode;
            r.choices = 3;
            r.value = windowModeText(mode);
            r.hint0 = "PLAY IN A WINDOW OR FILL";
            r.hint1 = "THE WHOLE SCREEN";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "RESOLUTION";
            r.key = kResolution;
            r.choices = kResolutionCount;
            if (mode == 1)
            {
                r.enabled = false;
                r.value = "DESKTOP";
                r.hint0 = "BORDERLESS USES THE DESKTOP";
                r.hint1 = "RESOLUTION OF THE MONITOR";
            }
            else
            {
                r.value = kResolutions[std::clamp(getValue(kResolution), 0, kResolutionCount - 1)].text;
                r.hint0 = mode == 0 ? "SIZE OF THE GAME WINDOW" : "FULL SCREEN DISPLAY MODE";
                r.hint1 = "";
            }
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "ASPECT RATIO";
            r.key = kAspect;
            r.choices = 3;
            const int a = std::clamp(getValue(kAspect), 0, 2);
            r.value = a == 0 ? "16:9 WIDESCREEN" : a == 1 ? "4:3 ORIGINAL" : "ULTRAWIDE";
            r.hint0 = a == 2 ? "EXPERIMENTAL: FILLS A 21:9 OR" : "16:9 SHOWS A WIDER VIEW";
            r.hint1 = a == 2 ? "32:9 WINDOW (UNTESTED)" : "4:3 IS THE ORIGINAL PICTURE";
            rows.push_back(r);
        }

        {
            Row r;
            r.label = "VSYNC";
            r.key = kVsync;
            r.choices = 2;
            r.value = getValue(kVsync) ? "ON" : "OFF";
            r.hint0 = "MATCH THE MONITOR REFRESH";
            r.hint1 = "TO STOP SCREEN TEARING";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "MONITOR";
            r.key = kMonitor;
            const int count = std::max(1, g_monitorCount.load());
            r.choices = count;
            r.value = std::to_string(std::clamp(getValue(kMonitor), 0, count - 1) + 1);
            r.enabled = count > 1;
            r.hint0 = count > 1 ? "CHOOSE THE SCREEN TO PLAY ON" : "ONLY ONE MONITOR IS CONNECTED";
            r.hint1 = "";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "MOVIES";
            r.key = kMovies;
            r.choices = 2;
            r.value = getValue(kMovies) == 0 ? "FULL SCREEN" : "ORIGINAL 4:3";
            r.hint0 = "FULL SCREEN FILLS THE SCREEN";
            r.hint1 = "ORIGINAL 4:3 KEEPS THEIR SHAPE";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "MENUS AND HUD";
            r.key = kHudShape;
            r.choices = 2;
            r.enabled = getValue(kAspect) != 1;
            r.value = getValue(kHudShape) == 0 ? "WIDE" : "ORIGINAL SHAPE";
            r.hint0 = r.enabled ? "WIDE STRETCHES TEXT AND ICONS" : "FOR WIDESCREEN";
            r.hint1 = r.enabled ? "ORIGINAL SHAPE DOES NOT" : "";
            rows.push_back(r);
        }
        {
            Row r;
            r.label = "FPS COUNTER";
            r.key = kFpsCounter;
            r.choices = 3;
            const int v = std::clamp(getValue(kFpsCounter), 0, 2);
            r.value = fpsCounterText(v);
            r.hint0 = v == 2 ? "ADDS FRAME TIME, VBLANKS" : "SHOWS THE GAME FRAME RATE IN";
            r.hint1 = v == 2 ? "AND THE GAME SPEED" : "THE TOP RIGHT CORNER";
            rows.push_back(r);
        }
        {
            Row r;
            r.kind = RowKind::Action;
            r.label = "RESET TO DEFAULTS";
            r.hint0 = "PUT EVERY DISPLAY SETTING";
            r.hint1 = "BACK TO ITS DEFAULT";
            rows.push_back(r);
        }
        return rows;
    }

    // Without the rows and values of add-ons that are not ticked.
    std::vector<Row> buildRows(int page)
    {
        std::vector<Row> rows = buildAllRows(page);
        const auto keyed = [](const Row &r) { return r.key >= 0 && r.key < kKeyCount; };
        rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const Row &r) { return keyed(r) && !g_addons.shows(kKeys[r.key].name); }),
                   rows.end());
        for (Row &r : rows)
            if (keyed(r))
                r.choices = g_addons.choices(kKeys[r.key].name, r.choices);
        return rows;
    }

    // Every text a page's values can show, so the columns do not move when a value changes.
    std::vector<std::string> allValueTexts(int page)
    {
        if (page == kPageRoot)
            return {"SOON"};
        if (page == kPageAudio)
            return {"PLAY ON", "SILENT", "OFF", "100"};
        if (controlsPage(page))
            return mokctl::menuValueTexts(ctlPage(page));
        if (page == kPageGraphics)
        {
            std::vector<std::string> g = {"NATIVE", "STANDARD", "ON", "UNAVAILABLE", "AUTO", "SRGB", "2.2"};
            for (int i = 0; i < mokpreset::kPresetCount; ++i)
                g.push_back(presetText(i));
            for (int i = 0; i < kFrameRateCount; ++i)
                g.push_back(frameRateText(i));
            for (int i = 0; i < kAaCount; ++i)
                g.push_back(aaText(i));
            for (int i = 0; i < kAnisoCount; ++i)
                g.push_back(anisoText(i));
            for (int i = 0; i < 4; ++i)
                g.push_back(renderResText(i));
            for (int i = 1; i < kHdrPeakCount; ++i)
                g.push_back(std::to_string(kHdrPeak[i]) + " NITS");
            for (int i = 0; i < 3; ++i)
                g.push_back(upscalingText(i));
            for (int i = 0; i < 4; ++i)
                g.push_back(sharpenText(i));
            for (const char *t : kRayTracingBlocked)
                g.push_back(t);
            g.push_back(autoResText(0)); // longer when forced
            g.push_back(rendererText(false));
            g.push_back(rendererText(true));
            g.push_back(rendererValueText()); // the longer text of a greyed row
            return g;
        }
        std::vector<std::string> v = {"DESKTOP", "16:9 WIDESCREEN", "4:3 ORIGINAL", "ON", "OFF", "8", "FULL SCREEN", "ORIGINAL 4:3", "WIDE", "ORIGINAL SHAPE"};
        for (int i = 0; i < 3; ++i)
            v.push_back(windowModeText(i));
        for (int i = 0; i < kResolutionCount; ++i)
            v.push_back(kResolutions[i].text);
        v.push_back("ULTRAWIDE");
        for (int i = 0; i < 3; ++i)
            v.push_back(fpsCounterText(i));
        return v;
    }

    const char *pageTitle(int page)
    {
        if (controlsPage(page))
            return mokctl::pageTitle(ctlPage(page));
        if (page == kPageAudio)
            return "PC SETTINGS - AUDIO";
        return page == kPageDisplay ? "PC SETTINGS - DISPLAY" : page == kPageGraphics ? "PC SETTINGS - GRAPHICS" : "PC SETTINGS";
    }

    // engSetDefaultCamera's camera +0x30/+0x34: 2040 in the game, 1528 for 16:9.
    std::atomic<uint32_t> g_defaultCamera{0};
    void applyCameraWidescreen(uint8_t *rdram, uint32_t cam, bool ws)
    {
        if (!cam || (cam & PS2_RAM_MASK) != cam)
            return;
        for (uint32_t off : {0x30u, 0x34u})
        {
            const float v = rdF(rdram, cam + off);
            if (ws && v == 2040.0f)
                wrF(rdram, cam + off, 1528.0f);
            else if (!ws && v == 1528.0f)
                wrF(rdram, cam + off, 2040.0f);
        }
    }

    // Level settings view distance: (gp-0x2f2c)->+0x88. 400 is the game's value, 300 is 16:9.
    // Also re-applies the default camera values, so a change from the menu takes effect at once.
    void applyLevelWidescreen(uint8_t *rdram, uint32_t gp, bool ws)
    {
        applyCameraWidescreen(rdram, g_defaultCamera.load(), ws);
        const uint32_t base = rd32(rdram, gp - 0x2F2Cu);
        if (!base || (base & PS2_RAM_MASK) != base)
            return;
        const float v = rdF(rdram, base + 0x88u);
        if (ws && v == 400.0f)
            wrF(rdram, base + 0x88u, 300.0f);
        else if (!ws && v == 300.0f)
            wrF(rdram, base + 0x88u, 400.0f);
    }

    void changeChoice(const Row &row, int dir, uint8_t *rdram, uint32_t gp)
    {
        if (row.ctlId >= 0 && row.kind == RowKind::Choice && controlsPage(g_menu.page))
        {
            mokctl::changeChoice(row.ctlId, dir);
            return;
        }
        if (row.key < 0 || row.choices <= 0)
            return;
        if (row.key == kRendererRow)
        {
            setRendererChoice(!g_rendererChoice.load());
            return;
        }
        const Key k = static_cast<Key>(row.key);
        const int cur = std::clamp(getValue(k), 0, row.choices - 1);
        int v = ((cur + dir) % row.choices + row.choices) % row.choices;
        if (k == kGfxAA && v == kAaUnused)
            v = dir < 0 ? 0 : kAaSmaa;
        if (k == kGfxHdr && v != cur)
            std::fprintf(stderr, "[pcsettings] HDR setting %s -> %s (PC SETTINGS menu)\n", cur ? "ON" : "OFF", v ? "ON" : "OFF");
        if (k == kGfxPreset)
        {
            setPreset(v);
            return;
        }
        setValue(k, v);
        if (k == kAspect)
            applyLevelWidescreen(rdram, gp, v != 1);
    }

    bool rowSelectable(const std::vector<Row> &rows, int i)
    {
        return i >= 0 && i < static_cast<int>(rows.size()) && rows[i].enabled;
    }

    int firstSelectable(const std::vector<Row> &rows)
    {
        for (int i = 0; i < static_cast<int>(rows.size()); ++i)
            if (rows[i].enabled)
                return i;
        return 0;
    }

    void fillVars(const Vars &vars)
    {
        const std::vector<Row> rows = buildRows(g_menu.page);
        if (!rowSelectable(rows, g_menu.sel))
            g_menu.sel = firstSelectable(rows);
        if (g_menu.sel < g_menu.top)
            g_menu.top = g_menu.sel;
        if (g_menu.sel >= g_menu.top + kRows)
            g_menu.top = g_menu.sel - kRows + 1;

        const bool pause = g_menu.context == 1;
        // Ink on the pause menu scroll, light text on the dark title screen.
        const float nR = pause ? 52.0f : 255.0f, nG = pause ? 38.0f : 255.0f, nA = pause ? 128.0f : 22.0f;
        const float sR = pause ? 150.0f : 255.0f, sG = pause ? 24.0f : 255.0f, sA = pause ? 128.0f : 64.0f;
        const float dA = pause ? 44.0f : 8.0f;

        vars.setText("pc_title", pageTitle(g_menu.page));
        vars.setNum("pc_tr", nR);
        vars.setNum("pc_tg", nG);
        vars.setNum("pc_ta", pause ? 128.0f : 48.0f);
        for (int i = 0; i < kRows; ++i)
        {
            const int idx = g_menu.top + i;
            char ln[16], lv[16], lr[16], lg[16], la[16];
            std::snprintf(ln, sizeof(ln), "pc_l%d", i);
            std::snprintf(lv, sizeof(lv), "pc_v%d", i);
            std::snprintf(lr, sizeof(lr), "pc_r%d", i);
            std::snprintf(lg, sizeof(lg), "pc_g%d", i);
            std::snprintf(la, sizeof(la), "pc_a%d", i);
            if (idx >= static_cast<int>(rows.size()))
            {
                vars.setText(ln, " ");
                vars.setText(lv, " ");
                vars.setNum(la, 0.0f);
                continue;
            }
            const Row &r = rows[idx];
            vars.setText(ln, r.label);
            vars.setText(lv, r.value.empty() ? " " : r.value);
            const bool sel = idx == g_menu.sel;
            vars.setNum(lr, sel ? sR : nR);
            vars.setNum(lg, sel ? sG : nG);
            vars.setNum(la, !r.enabled ? dA : (sel ? sA : nA));
        }
        const Row *cur = rowSelectable(rows, g_menu.sel) ? &rows[g_menu.sel] : nullptr;
        vars.setText("pc_h0", cur && !cur->hint0.empty() ? cur->hint0 : " ");
        vars.setText("pc_h1", cur && !cur->hint1.empty() ? cur->hint1 : " ");
        vars.setText("pc_pb", "BACK");
        vars.setText("pc_pc", g_menu.page != kPageRoot ? "DEFAULTS" : " ");
        vars.setText("pc_pd", g_menu.page != kPageRoot ? "~CI~" : " ");
        const char *confirmText = !cur ? "SELECT" : cur->kind == RowKind::Choice ? "CHANGE" : cur->kind == RowKind::Binding ? "SET" : "SELECT";
        vars.setText("pc_pa", confirmText);

        // Centre everything on the screen: the title, the label/value block, each hint line
        // and the row of button prompts.
        auto centred = [](const std::string &t, float scale) { return -0.5f * textWidth(t, scale); };
        float labelW = 0.0f, valueW = 0.0f;
        for (const Row &r : rows)
            labelW = std::max(labelW, textWidth(r.label, kRowScale));
        for (const std::string &t : allValueTexts(g_menu.page))
            valueW = std::max(valueW, textWidth(t, kRowScale));
        const float blockW = labelW + kColumnGap + valueW;
        g_layout.labelX = -0.5f * blockW;
        g_layout.right = g_layout.labelX + blockW;
        vars.setNum("pc_xt", centred(pageTitle(g_menu.page), 1.0f));
        vars.setNum("pc_xl", g_layout.labelX);
        vars.setNum("pc_xv", g_layout.labelX + labelW + kColumnGap);
        vars.setNum("pc_xh0", cur && !cur->hint0.empty() ? centred(cur->hint0, kHintScale) : 0.0f);
        vars.setNum("pc_xh1", cur && !cur->hint1.empty() ? centred(cur->hint1, kHintScale) : 0.0f);
        // Prompts: [icon] LABEL groups, 40 units apart, centred as one row.
        struct Prompt
        {
            const char *icon;
            std::string label;
        };
        std::vector<Prompt> prompts = {{"~TR~", "BACK"}, {"~EX~", confirmText}};
        if (g_menu.page != kPageRoot)
            prompts.push_back({"~CI~", "DEFAULTS"});
        const float iconGap = 25.0f, groupGap = 40.0f;
        float total = 0.0f;
        for (const Prompt &p : prompts)
            total += iconGap + textWidth(p.label, 1.0f);
        total += groupGap * static_cast<float>(prompts.size() - 1);
        float x = -0.5f * total;
        const char *iconVars[] = {"pc_xp0", "pc_xp2", "pc_xp4"};
        const char *labelVars[] = {"pc_xp1", "pc_xp3", "pc_xp5"};
        for (size_t i = 0; i < 3; ++i)
        {
            if (i < prompts.size())
            {
                vars.setNum(iconVars[i], x);
                vars.setNum(labelVars[i], x + iconGap);
                x += iconGap + textWidth(prompts[i].label, 1.0f) + groupGap;
            }
            else
            {
                vars.setNum(iconVars[i], 0.0f);
                vars.setNum(labelVars[i], 0.0f);
            }
        }
    }

    int rowAtMouse(float x, float y)
    {
        if (x < g_layout.labelX - 10.0f || x > g_layout.right + 10.0f)
            return -1;
        const float rel = y - (kRowY0 - 6);
        if (rel < 0)
            return -1;
        const int i = static_cast<int>(rel / kRowDY);
        return i < kRows ? i : -1;
    }

    // Button bits, set by "Print PcKey<bit>" after "GetPad pc_k,...".
    enum
    {
        kUp = 1,
        kDown = 2,
        kLeft = 4,
        kRight = 8,
        kConfirm = 16,
        kBack = 32,
        kDefaults = 64,
        kSquare = 128
    };
    // Pad buttons the script reads into pc_k, in bit order (kUp .. kSquare). Square clears a
    // binding on the CONTROLS pages.
    const char *const kPadButtons[] = {"PadLup", "PadLdown", "PadLleft", "PadLright", "PadX", "PadTriangle", "PadCircle", "PadSqr"};
    constexpr int kPadButtonCount = static_cast<int>(sizeof(kPadButtons) / sizeof(kPadButtons[0]));

    // Returns sound to play (0, 469 move, 470 select, 471 back); sets close.
    int handleInput(const Vars &vars, uint8_t *rdram, uint32_t gp, bool &close, bool &dirty)
    {
        // Gathered by the PcKey0..PcKey7 commands the script runs just before PcInput. Taken (and
        // cleared) before the capture check, so nothing pressed during a capture is left over.
        const uint32_t keys = g_menu.keyAccum;
        g_menu.keyAccum = 0;
        // CONTROLS pages: while a new key/button is being captured the pad reads as released
        // (mok_controls.cpp) and the page only waits for the capture to end.
        if (mokctl::capturing())
        {
            const mokctl::Capture c = mokctl::updateCapture();
            if (c == mokctl::Capture::Waiting)
                return 0;
            dirty = true;
            g_menu.first = true; // ignore what is still held, re-sync the mouse counters
            return c == mokctl::Capture::Bound ? 470 : 471;
        }
        using clock = std::chrono::steady_clock;
        if (debugOn() && keys != g_menu.prevKeys)
        {
            std::fprintf(stderr, "[pcsettings:dbg] keys %02x -> %02x page %d sel %d\n", g_menu.prevKeys, keys, g_menu.page,
                         g_menu.sel);
            dumpVar(vars, "pc_k");
        }

        const auto now = clock::now();
        if (g_menu.first)
        {
            // Ignore whatever is still held from the press that opened the page.
            g_menu.first = false;
            g_menu.prevKeys = keys | kConfirm;
            g_menu.mouseMoveSeen = g_mouseMoves.load();
            g_menu.clickLSeen = g_clicksL.load();
            g_menu.clickRSeen = g_clicksR.load();
            return 0;
        }
        uint32_t pressed = keys & ~g_menu.prevKeys;
        bool repeated = false;
        const uint32_t dirs = kUp | kDown | kLeft | kRight;
        if (pressed & dirs)
        {
            g_menu.holdStart = now;
            g_menu.lastRepeat = now;
        }
        else if ((keys & dirs) && (keys & dirs) == (g_menu.prevKeys & dirs))
        {
            if (now - g_menu.holdStart > std::chrono::milliseconds(380) &&
                now - g_menu.lastRepeat > std::chrono::milliseconds(110))
            {
                pressed |= keys & dirs;
                repeated = true;
                g_menu.lastRepeat = now;
            }
        }
        g_menu.prevKeys = keys;

        std::vector<Row> rows = buildRows(g_menu.page);
        if (!rowSelectable(rows, g_menu.sel))
            g_menu.sel = firstSelectable(rows);

        // Mouse: hover selects, left click confirms, right click goes back.
        const uint32_t moves = g_mouseMoves.load();
        const uint32_t clicksL = g_clicksL.load();
        const uint32_t clicksR = g_clicksR.load();
        int mouseRow = -1;
        {
            const int vis = rowAtMouse(g_mouseX.load(), g_mouseY.load());
            if (vis >= 0)
                mouseRow = g_menu.top + vis;
        }
        if (moves != g_menu.mouseMoveSeen)
        {
            g_menu.mouseMoveSeen = moves;
            if (rowSelectable(rows, mouseRow) && mouseRow != g_menu.sel)
            {
                g_menu.sel = mouseRow;
                dirty = true;
            }
        }
        if (clicksL != g_menu.clickLSeen)
        {
            g_menu.clickLSeen = clicksL;
            if (rowSelectable(rows, mouseRow))
            {
                g_menu.sel = mouseRow;
                pressed |= kConfirm;
            }
        }
        if (clicksR != g_menu.clickRSeen)
        {
            g_menu.clickRSeen = clicksR;
            pressed |= kBack;
        }

        int sound = 0;
        const int n = static_cast<int>(rows.size());
        if (pressed & (kUp | kDown))
        {
            const int step = (pressed & kUp) ? -1 : 1;
            int s = g_menu.sel;
            for (int tries = 0; tries < n; ++tries)
            {
                s = (s + step + n) % n;
                if (rows[s].enabled)
                    break;
            }
            if (s != g_menu.sel)
            {
                g_menu.sel = s;
                sound = 469;
                dirty = true;
            }
        }
        const Row *cur = rowSelectable(rows, g_menu.sel) ? &rows[g_menu.sel] : nullptr;
        // Holding left/right repeats, except on rows that switch the window or display mode, HDR, and
        // ON/OFF rows: a repeat there only flips the value back (a held RIGHT on HDR turned it on, and
        // 380 ms later off again, while the window was still leaving exclusive fullscreen).
        const bool modeRow = cur && (cur->key == kWindowMode || cur->key == kResolution || cur->key == kMonitor ||
                                     cur->key == kGfxHdr || cur->choices <= 2);
        if (cur && cur->kind == RowKind::Choice && (pressed & (kLeft | kRight)) && repeated && modeRow && debugOn())
            std::fprintf(stderr, "[pcsettings:dbg] held key does not repeat on row '%s'\n", cur->label.c_str());
        if (cur && cur->kind == RowKind::Choice && (pressed & (kLeft | kRight)) && !(repeated && modeRow))
        {
            changeChoice(*cur, (pressed & kLeft) ? -1 : 1, rdram, gp);
            sound = 469;
            dirty = true;
        }
        if (pressed & kConfirm)
        {
            if (cur && cur->kind == RowKind::Link)
            {
                g_menu.page = cur->target;
                g_menu.sel = firstSelectable(buildRows(g_menu.page));
                g_menu.top = 0;
                sound = 470;
                dirty = true;
            }
            else if (cur && cur->kind == RowKind::Choice)
            {
                changeChoice(*cur, 1, rdram, gp);
                sound = 470;
                dirty = true;
            }
            else if (cur && cur->kind == RowKind::Binding)
            {
                mokctl::beginCapture(ctlPage(g_menu.page), cur->ctlId);
                sound = 470;
                dirty = true;
            }
            else if (cur && cur->kind == RowKind::Action && controlsPage(g_menu.page))
            {
                mokctl::resetPage(ctlPage(g_menu.page));
                sound = 470;
                dirty = true;
            }
            else if (cur && cur->kind == RowKind::Action)
            {
                resetShownPage(g_menu.page);
                applyLevelWidescreen(rdram, gp, g_widescreen.load());
                sound = 470;
                dirty = true;
            }
        }
        else if (pressed & kDefaults)
        {
            if (controlsPage(g_menu.page))
            {
                mokctl::resetPage(ctlPage(g_menu.page));
                sound = 470;
                dirty = true;
            }
            else if (g_menu.page != kPageRoot)
            {
                resetShownPage(g_menu.page);
                applyLevelWidescreen(rdram, gp, g_widescreen.load());
                sound = 470;
                dirty = true;
            }
        }
        else if (pressed & kSquare)
        {
            if (cur && cur->kind == RowKind::Binding)
            {
                mokctl::clearBinding(ctlPage(g_menu.page), cur->ctlId);
                sound = 470;
                dirty = true;
            }
        }
        else if (pressed & kBack)
        {
            sound = 471;
            if (g_menu.page != kPageRoot)
            {
                // Back one page (CONTROLS sub-pages go back to CONTROLS), keeping the cursor on
                // the page just left.
                const int parent = parentPage(g_menu.page);
                const std::vector<Row> up = buildRows(parent);
                g_menu.sel = 0;
                for (int i = 0; i < static_cast<int>(up.size()); ++i)
                    if (up[i].target == g_menu.page)
                        g_menu.sel = i;
                g_menu.page = parent;
                g_menu.top = 0;
                dirty = true;
            }
            else
            {
                close = true;
            }
        }
        return sound;
    }

    // ---------------------------------------------------------------------------------------
    // Script commands ("Print Pc<Command>")
    // ---------------------------------------------------------------------------------------
    PS2Runtime::RecompiledFunction g_printOriginal = nullptr;

    void pcPrint(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const std::string line = rdStr(rdram, GPR_U32(ctx, 5), 128);
        // "Print,PcCommand" (the parser may also leave a space after the command name).
        size_t p = line.find_first_of(", \t");
        while (p != std::string::npos && p < line.size() && (line[p] == ',' || line[p] == ' ' || line[p] == '\t'))
            ++p;
        if (p == std::string::npos || line.compare(p, 2, "Pc") != 0)
        {
            g_printOriginal(rdram, ctx, runtime);
            return;
        }
        std::string cmd = line.substr(p);
        const size_t end = cmd.find_first_of(", \t\r\n");
        if (end != std::string::npos)
            cmd.resize(end);

        const Vars vars{rdram, GPR_U32(ctx, 7)};
        const uint32_t gp = GPR_U32(ctx, 28);
        if (cmd == "PcOpen")
        {
            g_menu = MenuState{};
            g_menu.open = true;
            g_menu.context = vars.num("pc_ctx") != 0.0f ? 1 : 0;
            std::fprintf(stderr, "[pcsettings] open from %s (script variables %u of %u)\n",
                         g_menu.context ? "pause menu" : "title screen", rd32(rdram, vars.hash + 4),
                         rd32(rdram, vars.hash + 8));
            if (debugOn())
            {
                std::fprintf(stderr, "[pcsettings:dbg] line '%s'\n", line.c_str());
                for (const char *nm : {"pc_ctx", "pc_k", "pc_l0", "pc_a0", "pc_title", "PadLup", "PadX"})
                    dumpVar(vars, nm);
            }
            fillVars(vars);
            if (debugOn())
                for (const char *nm : {"pc_l0", "pc_v0", "pc_a0", "pc_r0", "pc_title"})
                    dumpVar(vars, nm);
        }
        else if (cmd.size() == 6 && cmd.compare(0, 5, "PcKey") == 0 && cmd[5] >= '0' && cmd[5] < '0' + kPadButtonCount)
        {
            // "GetPad pc_k,<button>,0" then "Print PcKey<bit>".
            if (vars.num("pc_k") != 0.0f)
                g_menu.keyAccum |= 1u << (cmd[5] - '0');
        }
        else if (cmd == "PcInput")
        {
            if (!g_menu.usageReported)
            {
                // After the first draw: the page's variables and text objects all exist. The game keeps
                // them in one fixed-size table (180 entries); the pause menu leaves little room, and a
                // full table showed numbers in place of words (2026-12-21, GFX1 run).
                g_menu.usageReported = true;
                const uint32_t count = rd32(rdram, vars.hash + 4);
                const uint32_t cap = rd32(rdram, vars.hash + 8);
                std::string missing;
                for (const char *nm : {"pc_k", "pc_act", "pc_l7", "pc_v7", "pc_a7", "pc_g7", "pc_xp5", "PcSTitle", "PcSL7",
                                       "PcSV7", "PcSH1", "PcSP5"})
                    if (!vars.find(nm))
                        missing += std::string(" ") + nm;
                std::fprintf(stderr, "[pcsettings] %s page drawn: script variables %u of %u%s%s\n",
                             g_menu.context ? "pause menu" : "title screen", count, cap,
                             missing.empty() ? "" : ", not in the table:", missing.c_str());
                if (cap && count >= cap)
                    std::fprintf(stderr, "[pcsettings] WARNING: the game's script variable table is full; "
                                         "PC SETTINGS text may show wrong values\n");
            }
            bool close = false;
            bool dirty = false;
            const int sound = handleInput(vars, rdram, gp, close, dirty);
            if (debugOn() && (sound || close))
                std::fprintf(stderr, "[pcsettings:dbg] input -> sound %d close %d page %d sel %d\n", sound, close, g_menu.page,
                             g_menu.sel);
            if (dirty)
                fillVars(vars);
            vars.setNum("pc_snd", static_cast<float>(sound));
            vars.setNum("pc_dirty", dirty ? 1.0f : 0.0f);
            vars.setNum("pc_act", close ? 1.0f : 0.0f);
            if (close)
                g_menu.open = false;
        }
        else if (cmd == "PcQuitOpen")
        {
            const bool pause = vars.num("pc_ctx") != 0.0f;
            g_menu.keyAccum = 0;
            g_quitQuestion.open(pause);
            std::fprintf(stderr, "[pcsettings] QUIT TO DESKTOP? asked from the %s (script variables %u of %u)\n",
                         pause ? "pause menu" : "title screen", rd32(rdram, vars.hash + 4), rd32(rdram, vars.hash + 8));
        }
        else if (cmd == "PcQuitInput")
        {
            mokquit::Input in;
            in.keys = g_menu.keyAccum;
            g_menu.keyAccum = 0;
            in.mouseX = g_mouseX.load();
            in.mouseY = g_mouseY.load();
            in.moves = g_mouseMoves.load();
            in.clicksLeft = g_clicksL.load();
            in.clicksRight = g_clicksR.load();
            const mokquit::Result r = g_quitQuestion.step(in);
            vars.setNum("pc_sel", g_quitQuestion.yesSelected() ? 1.0f : 0.0f);
            vars.setNum("pc_snd", static_cast<float>(r.sound));
            vars.setNum("pc_dirty", r.redraw ? 1.0f : 0.0f);
            vars.setNum("pc_act", r.answer == mokquit::Answer::Yes ? 2.0f : r.answer == mokquit::Answer::No ? 1.0f : 0.0f);
            if (r.answer != mokquit::Answer::None)
                std::fprintf(stderr, "[pcsettings] QUIT TO DESKTOP: %s\n", r.answer == mokquit::Answer::Yes ? "yes" : "no");
            if (r.answer == mokquit::Answer::Yes)
                requestQuit();
        }
        else if (cmd == "PcMark")
        {
            // Test drivers wait for these (only logged with PS2X_PC_DEBUG=1).
            if (line.find("title_list") != std::string::npos)
                g_mokIntroStartedMs.store(-1);
            if (debugOn())
                std::fprintf(stderr, "[pcsettings] mark %s\n", line.substr(line.find("PcMark") + 7).c_str());
        }
        else
        {
            std::fprintf(stderr, "[pcsettings] unknown script command %s\n", cmd.c_str());
        }
        // Script commands return the thread index they were given.
        SET_GPR_U32(ctx, 2, GPR_U32(ctx, 4));
        returnTo(ctx);
    }

    // ---------------------------------------------------------------------------------------
    // Script text: PC SETTINGS entry points and pages
    // ---------------------------------------------------------------------------------------
    std::string pcPagesScript()
    {
        std::ostringstream s;
        auto L = [&](const std::string &x) { s << x << "\n"; };
        L("");
        L("////////////////////////////////////////////////////////////////////////////////");
        L("// PC SETTINGS - added while loading by the PC port (not part of the game's files)");
        L("");
        L(":PcSettingsOpen");
        L("Set pc_snd,0");
        L("Set pc_act,0");
        L("Set pc_dirty,0");
        L("Set pc_title,pc");
        L("Set pc_tr,0");
        L("Set pc_tg,0");
        L("Set pc_ta,0");
        L("Set pc_h0,pc");
        L("Set pc_h1,pc");
        L("Set pc_pa,pc");
        L("Set pc_pb,pc");
        L("Set pc_pc,pc");
        L("Set pc_pd,pc");
        for (const char *v : {"pc_xt", "pc_xl", "pc_xv", "pc_xh0", "pc_xh1", "pc_xp0", "pc_xp1", "pc_xp2", "pc_xp3", "pc_xp4", "pc_xp5"})
            L(std::string("Set ") + v + ",0");
        for (int i = 0; i < kRows; ++i)
        {
            L("Set pc_l" + std::to_string(i) + ",pc");
            L("Set pc_v" + std::to_string(i) + ",pc");
            L("Set pc_r" + std::to_string(i) + ",0");
            L("Set pc_g" + std::to_string(i) + ",0");
            L("Set pc_a" + std::to_string(i) + ",0");
        }
        L("Set pc_k,0");
        L("Print PcOpen");
        L("Gosub PcSettingsDraw");
        L(":PcSettingsLoop");
        L("Wait 0.01");
        // One variable read eight times (bit order: kUp, kDown, kLeft, kRight, kConfirm, kBack,
        // kDefaults, kSquare); each read is reported by "Print PcKey<bit>".
        for (int i = 0; i < kPadButtonCount; ++i)
        {
            L(std::string("GetPad pc_k,") + kPadButtons[i] + ",0");
            L("Print PcKey" + std::to_string(i));
        }
        L("Print PcInput");
        L("ifeq pc_snd,0,PcSettingsLoop3");
        L("ifneq pc_snd,469,PcSettingsLoop1");
        L("Sound 469");
        L(":PcSettingsLoop1");
        L("ifneq pc_snd,470,PcSettingsLoop2");
        L("Sound 470");
        L(":PcSettingsLoop2");
        L("ifneq pc_snd,471,PcSettingsLoop3");
        L("Sound 471");
        L(":PcSettingsLoop3");
        L("ifeq pc_dirty,0,PcSettingsLoop4");
        L("Gosub PcSettingsDraw");
        L(":PcSettingsLoop4");
        L("ifeq pc_act,0,PcSettingsLoop");

        // Close.
        const char *texts[] = {"PcSTitle", "PcSH0", "PcSH1", "PcSP0", "PcSP1", "PcSP2", "PcSP3", "PcSP4", "PcSP5"};
        for (const char *t : texts)
            L(std::string("TextFadeOut ") + t + ",0.2");
        for (int i = 0; i < kRows; ++i)
        {
            L("TextFadeOut PcSL" + std::to_string(i) + ",0.2");
            L("TextFadeOut PcSV" + std::to_string(i) + ",0.2");
        }
        L("Wait 0.2");
        for (const char *t : texts)
            L(std::string("Delete ") + t);
        for (int i = 0; i < kRows; ++i)
        {
            L("Delete PcSL" + std::to_string(i));
            L("Delete PcSV" + std::to_string(i));
            L("Delete pc_l" + std::to_string(i));
            L("Delete pc_v" + std::to_string(i));
            L("Delete pc_r" + std::to_string(i));
            L("Delete pc_g" + std::to_string(i));
            L("Delete pc_a" + std::to_string(i));
        }
        L("Delete pc_k");
        const char *vars[] = {"pc_snd", "pc_act", "pc_dirty", "pc_title", "pc_tr", "pc_tg", "pc_ta",
                              "pc_h0", "pc_h1", "pc_pa", "pc_pb", "pc_pc", "pc_pd", "pc_ctx",
                              "pc_xt", "pc_xl", "pc_xv", "pc_xh0", "pc_xh1", "pc_xp0", "pc_xp1",
                              "pc_xp2", "pc_xp3", "pc_xp4", "pc_xp5"};
        for (const char *v : vars)
            L(std::string("Delete ") + v);
        L("End");
        L("");

        // Draw (re-issued whenever something changes).
        L(":PcSettingsDraw");
        L("Text PcSTitle,pc_xt,-152,pc_title");
        L("TextFXRGBA PcSTitle,pc_tr,pc_tg,pc_tg,pc_ta");
        L("TextFXFadeInRGBA PcSTitle,0.01,pc_tr,pc_tg,pc_tg,pc_ta");
        for (int i = 0; i < kRows; ++i)
        {
            const std::string n = std::to_string(i);
            const std::string y = std::to_string(kRowY0 + i * kRowDY);
            for (int col = 0; col < 2; ++col)
            {
                const std::string t = (col == 0 ? "PcSL" : "PcSV") + n;
                const std::string v = (col == 0 ? "pc_l" : "pc_v") + n;
                const std::string x = col == 0 ? "pc_xl" : "pc_xv";
                L("Text " + t + "," + x + "," + y + "," + v);
                L("TextSetScale " + t + ",0.75");
                L("TextFXRGBA " + t + ",pc_r" + n + ",pc_g" + n + ",pc_g" + n + ",pc_a" + n);
                L("TextFXFadeInRGBA " + t + ",0.01,pc_r" + n + ",pc_g" + n + ",pc_g" + n + ",pc_a" + n);
            }
        }
        const int hintY = kRowY0 + kRows * kRowDY + 6;
        L("Text PcSH0,pc_xh0," + std::to_string(hintY) + ",pc_h0");
        L("TextSetScale PcSH0,0.6");
        L("TextFXRGBA PcSH0,pc_tr,pc_tg,pc_tg,pc_ta");
        L("TextFXFadeInRGBA PcSH0,0.01,pc_tr,pc_tg,pc_tg,pc_ta");
        L("Text PcSH1,pc_xh1," + std::to_string(hintY + 18) + ",pc_h1");
        L("TextSetScale PcSH1,0.6");
        L("TextFXRGBA PcSH1,pc_tr,pc_tg,pc_tg,pc_ta");
        L("TextFXFadeInRGBA PcSH1,0.01,pc_tr,pc_tg,pc_tg,pc_ta");
        L("Text PcSP0,pc_xp0,161,~TR~");
        L("Text PcSP1,pc_xp1,165,pc_pb");
        L("Text PcSP2,pc_xp2,161,~EX~");
        L("Text PcSP3,pc_xp3,165,pc_pa");
        L("Text PcSP4,pc_xp4,161,pc_pd");
        L("Text PcSP5,pc_xp5,165,pc_pc");
        L("End");
        L("");
        return s.str();
    }

    // The places to change are found by hashes of whole lines of the game's scripts, so that this file
    // holds no text of the game.
    struct Edit
    {
        uint64_t hash;   // FNV-1a (64 bit) of `lines` whole lines, each with its '\n'
        int lines;
        const char *add; // inserted after them
    };

    // Finds `count` whole lines with this hash, starting at `from`. Returns the offset just after them
    // (npos: not there). The very first line of the text is never matched.
    size_t findLines(const std::string &text, uint64_t hash, int count, size_t from = 0)
    {
        size_t start = text.find('\n', from);
        while (start != std::string::npos)
        {
            ++start;
            uint64_t h = 0xcbf29ce484222325ull;
            size_t at = start;
            int left = count;
            for (; left > 0 && at < text.size(); ++at)
            {
                h = (h ^ static_cast<unsigned char>(text[at])) * 0x100000001b3ull;
                if (text[at] == '\n')
                    --left;
            }
            if (left > 0)
                break;
            if (h == hash)
                return at;
            start = text.find('\n', start);
        }
        return std::string::npos;
    }

    // Like findLines, but npos as well when the lines occur more than once.
    size_t findLinesOnce(const std::string &text, uint64_t hash, int count)
    {
        const size_t end = findLines(text, hash, count);
        // The line break that ends the match can be the one before the next.
        if (end != std::string::npos && findLines(text, hash, count, end - 1) != std::string::npos)
            return std::string::npos;
        return end;
    }

    // Inserts each `add` after its lines (each must occur exactly once). Returns false if any
    // anchor is missing, so a different game build keeps its own menus untouched.
    bool applyEdits(std::string &text, const std::vector<Edit> &edits, const char *file)
    {
        for (const Edit &e : edits)
        {
            const size_t at = findLinesOnce(text, e.hash, e.lines);
            if (at == std::string::npos)
            {
                std::fprintf(stderr, "[pcsettings] %s: anchor %d (%016llx) not found once\n", file,
                             static_cast<int>(&e - edits.data()) + 1, static_cast<unsigned long long>(e.hash));
                return false;
            }
            text.insert(at, e.add);
        }
        return true;
    }

    // Changes one digit, `back` characters before the end of a line. False if it is not `from`.
    bool changeDigit(std::string &text, size_t lineEnd, size_t back, char from, char to)
    {
        if (lineEnd == std::string::npos || lineEnd < back || text[lineEnd - back] != from)
            return false;
        text[lineEnd - back] = to;
        return true;
    }

    // The same for a number of any length, `back` characters before the end of a line. Its length stays.
    bool changeNumber(std::string &text, uint64_t hash, size_t back, const std::string &from, const std::string &to)
    {
        const size_t end = findLinesOnce(text, hash, 1);
        if (end == std::string::npos || end < back || from.size() != to.size() || text.compare(end - back, from.size(), from) != 0)
            return false;
        text.replace(end - back, from.size(), to);
        return true;
    }

    std::string patchPauseScript(const std::string &original, bool &ok)
    {
        std::string t = original;
        const std::vector<Edit> edits = {
            // row position of the last entry
            {0xa2364288ac775e38ull, 1, "Set __line5=115\n"},
            // left/right handler of the last entry
            {0x9982516d0e6a0626ull, 1, "Set __func5L,OptionsMenuDoNothing\nSet __func5R,OptionsMenuDoNothing\n"},
            // highlight text of the last entry
            {0x4332c3be453803fdull, 1, "Set __t5,pc settings\n"},
            // x of the last entry
            {0x285eb64d8e9db027ull, 1, "Set __x5,-78\n"},
            // the last entry is drawn
            {0x07ed9295b9303ce8ull, 1, "Text TextPauseLA7,__x5,__line5,PC SETTINGS\n"},
            // the last entry fades out
            {0x6da15c5fef64db68ull, 1, "TextFadeOut TextPauseLA7,0.2\n"},
            // the last entry is deleted
            {0x4667b2bf0d1aa7c6ull, 1, "Delete TextPauseLA7\n"},
            // variables are deleted
            {0xca6e5a9e1d7fa91eull, 1, "Delete __x5\nDelete __t5\nDelete __line5\nDelete __func5L\nDelete __func5R\n"},
            // Cross on the last entry
            {0x4670de6be82c9542ull, 1, "ifeq __index,5,PcFromPause\n"},
            // highlight, first copy (2 lines)
            {0x8fc1d3c0a84ec3bbull, 2,
             "ifneq __index,5,PauseDisplayIconPc0\nText PauseSel0,__x5,__line5,__t5\n:PauseDisplayIconPc0\n"},
            // highlight, second copy (2 lines)
            {0xbc3b8fa8d99e695dull, 2,
             "ifneq __index,5,PauseDisplayIconPc1\nText PauseSel1,__x5,__line5,__t5\n:PauseDisplayIconPc1\n"},
            // left on the last entry
            {0x1736b971ec84f1bdull, 1, "ifeq __index,5,__func5La\n"},
            // right on the last entry
            {0xf793a3726b5be2dfull, 1, "ifeq __index,5,__func5Ra\n"},
            // left handler (3 lines)
            {0x60a08892d93bcb69ull, 3, ":__func5La\nGosub __func5L\nEnd\n"},
            // right handler (3 lines)
            {0xa979c38d30496c39ull, 3, ":__func5Ra\nGosub __func5R\nEnd\n"},

            // QUIT TO DESKTOP, the last entry of the pause menu itself: number 9, because the game keeps 8 for an
            // entry that is only there some of the time. Up and down step over 8 while it is not there.
            {0x6c8f703c7c9d75e2ull, 1,
             "ifneq PauseIconIndex,8,PcQuitNav1\nifeq PauseEnableExtraReturnToInn,0,PcQuitNav0\nGoto PcQuitNav1\n"
             ":PcQuitNav0\nSet PauseIconIndex,7\nifeq __PauseKey0,0,PcQuitNav1\nSet PauseIconIndex,9\n"
             ":PcQuitNav1\nifgt PauseIconIndex,-1,PcQuitNav2\nSet PauseIconIndex,9\n"
             ":PcQuitNav2\nifeq PauseIconIndex,9,__pausemm3\n"},
            // Cross on it
            {0xfc54441399209497ull, 1, "ifeq PauseIconIndex,9,PcQuitFromPause\n"},
            // it is drawn: in the free last row, or below the extra entry when that is there
            {0x53ac8789ec2773a7ull, 1,
             "ifeq PauseEnableExtraReturnToInn,0,PcQuitDraw0\nText TextPausePcQ,-103,142,QUIT TO DESKTOP\nGoto PcQuitDraw1\n"
             ":PcQuitDraw0\nText TextPausePcQ,-103,130,QUIT TO DESKTOP\n:PcQuitDraw1\n"},
            // it fades out with the others
            {0x30ba00a1ffc80aeeull, 1, "TextFadeOut TextPausePcQ,0.2\n"},
            // highlight, first and second copy
            {0x6528793d6aa8fcbeull, 1,
             "ifneq __iconpos,9,PcQuitIconY1\nifeq PauseEnableExtraReturnToInn,0,PcQuitIconY0\n"
             "Text TextPauseIconY,-103,142,quit to desktop\nGoto PcQuitIconY1\n"
             ":PcQuitIconY0\nText TextPauseIconY,-103,130,quit to desktop\n:PcQuitIconY1\n"},
            {0xb01b39515b3cbf56ull, 1,
             "ifneq __iconpos,9,PcQuitIconX1\nifeq PauseEnableExtraReturnToInn,0,PcQuitIconX0\n"
             "Text TextPauseIconX,-103,142,quit to desktop\nGoto PcQuitIconX1\n"
             ":PcQuitIconX0\nText TextPauseIconX,-103,130,quit to desktop\n:PcQuitIconX1\n"},
        };
        ok = applyEdits(t, edits, "m_Pause.txt");
        if (!ok)
            return original;
        // One more entry in the list: the number that ends this line.
        if (!changeDigit(t, findLinesOnce(t, 0x1f0bacd4d442027dull, 1), 2, '5', '6'))
        {
            ok = false;
            return original;
        }
        // The game's extra last entry, its text and both highlights, moves up a little to make room for ours.
        if (!changeNumber(t, 0x5fbc93275bb30bfeull, 18, "130", "121") || !changeNumber(t, 0xc782eb3cba2686f9ull, 18, "130", "121") ||
            !changeNumber(t, 0x0e92a02981baa41cull, 18, "130", "121"))
        {
            ok = false;
            return original;
        }

        std::string add;
        add += "\n:PcQuitFromPause\nSound 470\nGosub PauseFadeMainMenu\nTextSetFont 0\nSet pc_ctx,1\nGosub PcQuitAsk\n";
        add += "Gosub PauseDisplayMainMenu\nGoto PauseMainLoop\n";
        add += mokquit::script(true);
        add += "\n:PcFromPause\n";
        add += "Set pc_ctx,1\n";
        add += "Gosub ZoomInToScroll\n";
        // The options list (already faded out) and its variables stay allocated while a sub-page is
        // open, and the game keeps texts and variables in one 180-entry table: with them the PC
        // SETTINGS page filled it and drew numbers in place of its words. OptionsMenuInterjection,
        // where this returns, creates all of them again, so they are freed here as its Triangle
        // path does.
        for (const char *d : {"TextPauseLCB", "TextPauseLA1", "TextPauseLA2", "TextPauseLA4", "TextPauseLA5",
                              "TextPauseLA6", "TextPauseLA7", "TextPauseLAJ", "TextPauseLAK", "TextPauseLAL",
                              "TextPauseLAM", "__line0", "__line1", "__line2", "__line3", "__line4", "__line5",
                              "__func0L", "__func1L", "__func2L", "__func3L", "__func4L", "__func5L", "__func0R",
                              "__func1R", "__func2R", "__func3R", "__func4R", "__func5R", "__maxlines", "__allowX",
                              "__allowX2", "__allowTri", "__t0", "__t1", "__t2", "__t3", "__t4", "__t5", "__xa",
                              "__x0", "__x1", "__x2", "__x3", "__x4", "__x5"})
            add += std::string("Delete ") + d + "\n";
        add += "TextSetFont 0\n";
        add += "Gosub PcSettingsOpen\n";
        add += "Gosub ZoomOutOfScroll\n";
        add += "Set __index=5\n";
        add += "Goto OptionsMenuInterjection\n";
        add += pcPagesScript();
        t += add;
        return t;
    }

    std::string patchShellScript(const std::string &original, bool &ok)
    {
        std::string t = original;
        const auto colour = [](const std::string &entry, const char *alpha) {
            const std::string rgba = std::string("hnldC,hnldC,hnldC,") + alpha + "\n";
            return "TextFXRGBA          TEXT_" + entry + "," + rgba + "TextFXFadeInRGBA    TEXT_" + entry + ",0.01," + rgba;
        };
        const std::string gameDim = colour("NEW", "hnldDimA") + colour("LOAD", "hnldDimA") + colour("DELETE", "hnldDimA");
        const std::string highlight = "ifeq                FrontEndSel,3,hnldPcBright\n"
                                      "ifeq                FrontEndSel,4,hnldPcQuitBright\n" +
                                      colour("PCSET", "hnldDimA") + colour("PCQUIT", "hnldDimA") +
                                      "Goto                hnldPcDone\n:hnldPcBright\n" + gameDim +
                                      colour("PCSET", "hnldBrightA") + colour("PCQUIT", "hnldDimA") +
                                      "Goto                hnldPcDone\n:hnldPcQuitBright\n" + gameDim +
                                      colour("PCSET", "hnldDimA") + colour("PCQUIT", "hnldBrightA") + ":hnldPcDone\n";
        const std::vector<Edit> edits = {
            // the last entry is scaled
            {0xc9b9bf1241a34b4full, 1,
             "Text            TEXT_PCSET,-98,152,PC SETTINGS\nTextSetScale    TEXT_PCSET,1.25\n"
             "Text            TEXT_PCQUIT,-131,186,QUIT TO DESKTOP\nTextSetScale    TEXT_PCQUIT,1.25\n"},
            // Cross on the last entry
            {0xd1a009dca99efd5aull, 1, "ifeq            FrontEndSel,3,PcFromTitle\nifeq            FrontEndSel,4,PcQuitFromTitle\n"},
            // start of the list
            {0xe19db16488431505ull, 1, "Print           PcMark,title_list\n"},
            // highlight colours
            {0xdef5cda3dbf68d09ull, 1,
             highlight.c_str()},
        };
        ok = applyEdits(t, edits, "shell.txt");
        if (!ok)
            return original;
        // Down stops at the fifth entry instead of the third, and five rows go where the game has three and room for
        // a fourth: 34 apart instead of 40.
        if (!changeDigit(t, findLinesOnce(t, 0x203212350e41bb52ull, 1), 8, '2', '4') ||
            !changeDigit(t, findLinesOnce(t, 0xe9d751d848323800ull, 2), 2, '2', '4') ||
            !changeNumber(t, 0x5dc5860de37428f3ull, 7, "64", "50") || !changeNumber(t, 0x4ee106578852843aull, 9, "104", " 84") ||
            !changeNumber(t, 0xfdae3cca85ba4e4aull, 11, "144", "118"))
        {
            ok = false;
            return original;
        }
        // The idle time-out and the other screens fade NEW/LOAD/DELETE; fade ours with them.
        const Edit fades[] = {
            {0xa25265b855ab6cbcull, 1, "TextFadeOut     TEXT_PCSET,0.5\nTextFadeOut     TEXT_PCQUIT,0.5\n"},
            {0xa25ffdb855b6f960ull, 1, "TextFadeOut     TEXT_PCSET,0.1\nTextFadeOut     TEXT_PCQUIT,0.1\n"},
        };
        for (const Edit &f : fades)
        {
            size_t at = 0;
            while ((at = findLines(t, f.hash, f.lines, at)) != std::string::npos)
            {
                t.insert(at, f.add);
                at += std::strlen(f.add) - 1; // the inserted line's own line break
            }
        }

        std::string fade;
        for (const char *entry : {"NEW", "LOAD", "DELETE", "PCSET", "PCQUIT"})
            fade += std::string("TextFadeOut     TEXT_") + entry + ",0.2\n";
        fade += "Wait            0.2\n";
        std::string add;
        add += "\n:PcQuitFromTitle\n" + fade;
        add += "Set             pc_ctx,0\n";
        add += "Gosub           PcQuitAsk\n";
        add += "Set             FrontEndSel,4\n";
        add += "Goto            feNewLoadDelete\n";
        add += mokquit::script(false);
        add += "\n:PcFromTitle\n" + fade;
        add += "Set             pc_ctx,0\n";
        add += "Gosub           PcSettingsOpen\n";
        add += "Set             FrontEndSel,3\n";
        add += "Goto            feNewLoadDelete\n";
        add += pcPagesScript();
        t += add;
        return t;
    }

    // ---------------------------------------------------------------------------------------
    // Script loading hooks
    // ---------------------------------------------------------------------------------------
    PS2Runtime::RecompiledFunction g_openOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_readOriginal = nullptr;
    std::mutex g_scriptMutex;
    std::unordered_map<uint32_t, std::string> g_patchedByLbn; // disc LBN -> served text

    bool readDisc(uint32_t lbn, uint32_t size, std::string &out)
    {
        const std::filesystem::path iso = PS2Runtime::getIoPaths().cdImage;
        if (iso.empty())
            return false;
        std::ifstream in(iso, std::ios::binary);
        if (!in)
            return false;
        in.seekg(static_cast<std::streamoff>(lbn) * 2048, std::ios::beg);
        out.resize(size);
        in.read(out.data(), size);
        return in.gcount() == static_cast<std::streamsize>(size);
    }

    std::string normalizeName(std::string n)
    {
        for (char &c : n)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (c == '/')
                c = '\\';
        }
        while (!n.empty() && (n[0] == '\\' || n[0] == '.'))
            n.erase(0, 1);
        return n;
    }

    // sysFILE of a finished Open of a patched script, with the patched size, by script name.
    std::unordered_map<std::string, std::array<uint8_t, 0x28>> g_openCache;

    void patchOpenedScript(uint8_t *rdram, uint32_t ret, const std::string &name, bool pause);

    void pcOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ret = GPR_U32(ctx, 4);
        const uint32_t self = GPR_U32(ctx, 5);
        const std::string name = normalizeName(rdStr(rdram, GPR_U32(ctx, 6), 260));
        const bool pause = name == "SCRIPTS\\M_PAUSE.TXT";
        const bool shell = name == "SCRIPTS\\SHELL.TXT";
        if (!pause && !shell)
        {
            g_openOriginal(rdram, ctx, runtime);
            return;
        }
        {
            // Opened before: give back the same sysFILE (patched size) without running Open again.
            std::lock_guard<std::mutex> lock(g_scriptMutex);
            auto c = g_openCache.find(name);
            if (c != g_openCache.end())
            {
                for (uint32_t i = 0; i < 0x28u; ++i)
                    rdram[(ret + i) & PS2_RAM_MASK] = c->second[i];
                rdram[(self + 0x284u) & PS2_RAM_MASK] = 0;
                rdram[(self + 0x285u) & PS2_RAM_MASK] = 1;
                rdram[(self + 0x286u) & PS2_RAM_MASK] = 0;
                SET_GPR_U32(ctx, 2, ret);
                returnTo(ctx);
                return;
            }
        }
        callThen(rdram, ctx, runtime, g_openOriginal, [=]() { patchOpenedScript(rdram, ret, name, pause); });
    }

    // Open has filled in the sysFILE at ret: give it the size of the patched script.
    void patchOpenedScript(uint8_t *rdram, uint32_t ret, const std::string &name, bool pause)
    {
        int64_t size;
        std::memcpy(&size, rdram + ((ret + 8) & PS2_RAM_MASK), 8);
        const uint32_t lbn = rd32(rdram, ret + 0x20);
        if (size <= 0 || size > (8 << 20))
            return;

        std::lock_guard<std::mutex> lock(g_scriptMutex);
        auto it = g_patchedByLbn.find(lbn);
        if (it == g_patchedByLbn.end())
        {
            std::string original;
            if (!readDisc(lbn, static_cast<uint32_t>(size), original))
            {
                std::fprintf(stderr, "[pcsettings] cannot read %s from the disc image\n", name.c_str());
                return;
            }
            // Work with LF line ends, then give the text back the file's own line ends.
            const bool crlf = original.find("\r\n") != std::string::npos;
            std::string lf;
            lf.reserve(original.size());
            for (char c : original)
                if (c != '\r')
                    lf.push_back(c);
            bool ok = false;
            std::string patched = pause ? patchPauseScript(lf, ok) : patchShellScript(lf, ok);
            if (!ok)
            {
                std::fprintf(stderr, "[pcsettings] %s left as it is (unexpected contents)\n", name.c_str());
                return;
            }
            if (crlf)
            {
                std::string back;
                back.reserve(patched.size() + patched.size() / 20);
                for (char c : patched)
                {
                    if (c == '\n')
                        back.push_back('\r');
                    back.push_back(c);
                }
                patched.swap(back);
            }
            std::fprintf(stderr, "[pcsettings] added PC SETTINGS to %s (%lld -> %zu bytes)\n", name.c_str(),
                         static_cast<long long>(size), patched.size());
            it = g_patchedByLbn.emplace(lbn, std::move(patched)).first;
        }
        const int64_t newSize = static_cast<int64_t>(it->second.size());
        std::memcpy(rdram + ((ret + 8) & PS2_RAM_MASK), &newSize, 8);
        std::array<uint8_t, 0x28> file{};
        for (uint32_t i = 0; i < 0x28u; ++i)
            file[i] = rdram[(ret + i) & PS2_RAM_MASK];
        g_openCache[name] = file;
    }

    void pcRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t buffer = GPR_U32(ctx, 5);
        const int32_t size = GPR_S32(ctx, 6);
        const uint32_t file = GPR_U32(ctx, 7);
        const uint32_t lbn = rd32(rdram, file + 0x20);
        {
            std::lock_guard<std::mutex> lock(g_scriptMutex);
            auto it = g_patchedByLbn.find(lbn);
            if (it != g_patchedByLbn.end() && size == static_cast<int32_t>(it->second.size()))
            {
                for (int32_t i = 0; i < size; ++i)
                    rdram[(buffer + i) & PS2_RAM_MASK] = static_cast<uint8_t>(it->second[i]);
                SET_GPR_U32(ctx, 2, static_cast<uint32_t>(size));
                returnTo(ctx);
                return;
            }
        }
        g_readOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------
    // Widescreen and movie hooks
    // ---------------------------------------------------------------------------------------
    PS2Runtime::RecompiledFunction g_buildCallOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_defaultCameraOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_levelStartOriginal = nullptr;
    std::atomic<uint32_t> g_buildHits{0};

    // Test aid: when <PS2X_SHOT_FILE>.ram.req exists, the 32 MB EE RAM is written to
    // <PS2X_SHOT_FILE>.ram.bin (for comparing values with a PCSX2 RAM dump taken over PINE).
    void maybeDumpRam(const uint8_t *rdram)
    {
        static const char *shot = std::getenv("PS2X_SHOT_FILE");
        if (!shot)
            return;
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::milliseconds(500))
            return;
        last = now;
        const std::string req = std::string(shot) + ".ram.req";
        std::error_code ec;
        if (!std::filesystem::exists(req, ec))
            return;
        if (FILE *f = std::fopen((std::string(shot) + ".ram.bin").c_str(), "wb"))
        {
            std::fwrite(rdram, 1, 32u * 1024u * 1024u, f);
            std::fclose(f);
        }
        std::filesystem::remove(req, ec);
        std::fprintf(stderr, "[pcsettings] RAM dumped\n");
    }

    void pcBuildCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        maybeDumpRam(rdram);
        if (GPR_U32(ctx, 31) == 0x350d78u && g_widescreen.load())
        {
            const uint32_t cam = GPR_U32(ctx, 16);
            const float v = rdF(rdram, cam + 0x2Cu);
            // Menu and hint scrolls (Icon::draw, 0x169F70, builds its own camera; Build keeps its return
            // address at sp+0xE0): leave them at the game's own height, as PCSX2 shows them WITHOUT its
            // 16:9 patch. The patch makes them 1.328 times taller, so the pause scroll runs off the screen.
            if (rd32(rdram, GPR_U32(ctx, 29) + 0xE0u) == 0x16A218u)
            {
                g_buildCallOriginal(rdram, ctx, runtime);
                return;
            }
            // Only the 1.0 value: the PCSX2 patch replaces that constant and leaves the 0.5
            // (half-height) path alone.
            if (v == 1.0f)
            {
                // On a 16:9 screen use the PCSX2 widescreen patch's own value (1.328125) so the
                // view is 1:1 with the emulator; other screen shapes get their exact ratio.
                const float f = cameraAspectFactor();
                wrF(rdram, cam + 0x2Cu, v * f);
            }
            const uint32_t hits = g_buildHits.fetch_add(1);
            if (hits == 0 || (debugOn() && hits % 600 == 0))
                std::fprintf(stderr, "[widescreen] camera 0x%x aspect %.3f -> %.6f (call %u)\n", cam, v,
                             rdF(rdram, cam + 0x2Cu), hits);
        }
        g_buildCallOriginal(rdram, ctx, runtime);
    }

    // tCamera::Build stores the aspect at +0x2C on every path; the PCSX2 patch changes that stored
    // constant, so after Build returns the camera holds 1.328125 even on paths that never reach
    // the call hooked above. Matching it keeps the camera memory 1:1 with the emulator.
    PS2Runtime::RecompiledFunction g_buildOriginal = nullptr;
    void pcBuild(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cam = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        // Ultrawide: Build turns +0x28 (horizontal scale) into the projection matrix; it is scaled
        // only while Build runs, so the camera keeps the game's own value.
        const bool camOk = cam && (cam & PS2_RAM_MASK) == cam;
        const float xs = cameraXScale();
        const float x0 = camOk ? rdF(rdram, cam + 0x28u) : 0.0f;
        const bool scaleX = camOk && xs != 1.0f && std::isfinite(x0) && x0 != 0.0f;
        if (scaleX)
            wrF(rdram, cam + 0x28u, x0 * xs);
        callThen(rdram, ctx, runtime, g_buildOriginal, [=]() {
            if (scaleX && rdF(rdram, cam + 0x28u) == x0 * xs)
                wrF(rdram, cam + 0x28u, x0);
            if (!g_widescreen.load() || !camOk || ra == 0x16A218u)
                return;
            if (rdF(rdram, cam + 0x2Cu) == 1.0f)
                wrF(rdram, cam + 0x2Cu, cameraAspectFactor());
        });
    }

    // tRenderEnv::SetCamera(env, camera) loads the camera a frame is drawn with. Its opening is not fixed: the level's zones
    // (envYEnvironment::UpdateFocalLength) and scenes change the focal length at +0 (400, or 300 in 16:9), so ray tracing gets it from here.
    PS2Runtime::RecompiledFunction g_setCameraOriginal = nullptr;
    void pcSetCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cam = GPR_U32(ctx, 5);
        if (gsrt::prepare() && cam && (cam & PS2_RAM_MASK) == cam)
        {
            const float focal = rdF(rdram, cam), across = rdF(rdram, cam + 0x28u) * cameraXScale(), up = rdF(rdram, cam + 0x2Cu);
            if (focal > 20.0f && focal < 8000.0f && across > 0.1f && across < 4.0f && up > 0.1f && up < 4.0f)
            {
                const float x = focal / 400.0f * across / 0.8f, y = focal / 400.0f * (up < 0.75f ? up * 2.0f : up); // 0.5: half the lines
                static float shown = 0.0f; // the game's thread only
                if (debugOn() && std::fabs(y - shown) > 0.02f)
                {
                    std::fprintf(stderr, "[gs:rt] camera focal %.1f, across %.3f, up %.3f: view %.3f x %.3f\n", focal, across, up, x, y);
                    shown = y;
                }
                gsrt::setView(x, y);
            }
        }
        g_setCameraOriginal(rdram, ctx, runtime);
    }

    void pcDefaultCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cam = GPR_U32(ctx, 4);
        callThen(rdram, ctx, runtime, g_defaultCameraOriginal, [=]() {
            if (!cam)
                return;
            g_defaultCamera.store(cam);
            applyCameraWidescreen(rdram, cam, g_widescreen.load());
        });
    }

    PS2Runtime::RecompiledFunction g_openingPictureOriginal = nullptr;
    void pcOpeningPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static mokload::RunFirst s_wait;
        if (!mokload::openingPictureMayLoad(s_wait, rdram, ctx, runtime))
            return;
        ctx->pc = mokload::kOpeningPicture;
        g_openingPictureOriginal(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_firstScreenOriginal = nullptr;
    void pcFirstScreen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static mokload::RunFirst s_video;
        if (!mokstudio::pictureMayShow(s_video, rdram, ctx, runtime))
            return;
        std::fprintf(stderr, "[movie] the 989 Studios video is over\n");
        ctx->pc = mokstudio::kFirstScreen;
        g_firstScreenOriginal(rdram, ctx, runtime);
    }

    // Tests only, MOK_START_LEVEL=<n>[,<n>...]: a new game begins in that level instead of the inn (7 to 11), and leaving it goes to
    // the next one named. 13 is the first real one. The game's main loop hands doLevel the level and the one before it.
    PS2Runtime::RecompiledFunction g_doLevelOriginal = nullptr;
    void testDoLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const char *s_want = std::getenv("MOK_START_LEVEL");
        const int level = s_want && GPR_U32(ctx, 4) >= 7u && GPR_U32(ctx, 4) <= 11u ? std::atoi(s_want) : 0;
        if (level >= 8 && level < 40)
        {
            s_want = std::strchr(s_want, ',');
            s_want = s_want ? s_want + 1 : nullptr;
            std::fprintf(stderr, "[startlevel] %d instead of the inn\n", level);
            SET_GPR_S32(ctx, 4, level);
        }
        g_doLevelOriginal(rdram, ctx, runtime);
    }

    // Tests only, MOK_EXIT_LEVEL_FILE=<path>: when the file appears, the level is left as from the game's own debug menu
    // (menu_exitLevel), in place of the check for Rau's death that runs once a frame.
    PS2Runtime::RecompiledFunction g_deathSequenceOriginal = nullptr;
    void testExitLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static mokload::RunFirst s_exit;
        static const char *s_file = std::getenv("MOK_EXIT_LEVEL_FILE");
        if (!s_exit.resumed(ctx) && std::remove(s_file) == 0)
        {
            std::fprintf(stderr, "[startlevel] leaving the level\n");
            if (!s_exit.start(rdram, ctx, runtime, 0x2B0CA8u, 0x1640D8u, 0u))
                return;
        }
        ctx->pc = 0x2B0CA8u;
        g_deathSequenceOriginal(rdram, ctx, runtime);
    }

    void pcLevelStart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t gp = GPR_U32(ctx, 28);
        const uint32_t base = rd32(rdram, gp - 0x2F2Cu);
        if (base)
        {
            g_mokLevelStarts.fetch_add(1u);
            std::fprintf(stderr, "[widescreen] level start: view distance %.1f%s\n", rdF(rdram, base + 0x88u),
                         g_widescreen.load() ? " (16:9)" : "");
        }
        applyLevelWidescreen(rdram, gp, g_widescreen.load());
        if (base)
            std::fprintf(stderr, "[widescreen] level start: view distance now %.1f\n", rdF(rdram, base + 0x88u));
        g_levelStartOriginal(rdram, ctx, runtime);
    }

    // sysDisplayEnv::EndFrame / EndFrame2 (0x356760 / 0x356668) store the vblanks this frame took at
    // env+0x5A8; the game's frame step is that count times a seconds-per-vblank constant
    // (gp-0x7FF0, capped at gp-0x7FEC; EndFrame 0x101cd8). PS2X_PC_DEBUG logs the counts
    // (1 = 60 fps, 2 = 30 fps).
    PS2Runtime::RecompiledFunction g_envEndFrameOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_envEndFrame2Original = nullptr;
    void noteFrameVblanks(const uint8_t *rdram, uint32_t env, uint32_t gp)
    {
        static uint32_t hist[4] = {};
        static auto last = std::chrono::steady_clock::now();
        // Frames the player sees as a freeze or a hitch, one line each.
        {
            static const auto start = std::chrono::steady_clock::now();
            static auto previous = start;
            const auto t = std::chrono::steady_clock::now();
            const double gap = std::chrono::duration<double, std::milli>(t - previous).count();
            previous = t;
            if (gap > 100.0)
                std::fprintf(stderr, "[hitch] %.0f ms without a new game frame, at %.1f s\n", gap, std::chrono::duration<double>(t - start).count());
        }
        if (env && (env & PS2_RAM_MASK) == env)
            ++hist[std::min<uint32_t>(rd32(rdram, env + 0x5A8u), 3u)];
        // The game's own time scale (game+0x17864): certain combos slow time on purpose
        // (Player::updateComboSfx). Logged so that isn't mistaken for the port running slowly.
        {
            static float scale = 1.0f;
            static uint32_t frames = 0u;
            static auto since = std::chrono::steady_clock::now();
            const float v = rdF(rdram, 0x3DBDF4u);
            ++frames;
            if (v != scale)
            {
                const auto t = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[timescale] %.3f -> %.3f (the old value lasted %.2f s, %u frames)\n", scale, v,
                             std::chrono::duration<double>(t - since).count(), frames);
                scale = v;
                since = t;
                frames = 0u;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= std::chrono::seconds(5))
        {
            last = now;
            std::fprintf(stderr, "[framerate] vblanks per frame 0:%u 1:%u 2:%u 3+:%u (step %.6f s/vblank, cap %.4f s)\n",
                         hist[0], hist[1], hist[2], hist[3], rdF(rdram, gp - 0x7FF0u), rdF(rdram, gp - 0x7FECu));
            hist[0] = hist[1] = hist[2] = hist[3] = 0;
        }
    }
    void pcEnvEndFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t env = GPR_U32(ctx, 4), gp = GPR_U32(ctx, 28);
        g_envEndFrameOriginal(rdram, ctx, runtime);
        mokglyph::endFrame(rdram, g_menu.open);
        if (debugOn())
            noteFrameVblanks(rdram, env, gp);
    }
    void pcEnvEndFrame2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t env = GPR_U32(ctx, 4), gp = GPR_U32(ctx, 28);
        g_envEndFrame2Original(rdram, ctx, runtime);
        mokglyph::endFrame(rdram, g_menu.open);
        if (debugOn())
            noteFrameVblanks(rdram, env, gp);
    }

    // FPS counter: the two places where the game changes the displayed frame buffer. sceGsSwapDBuffDc (0x367368)
    // serves the main loop (sysDisplayEnv::BeginFrame) and the movie player's vblank handler; the loading screens
    // write the registers themselves (engLoadIndicator::SwapBuffers, 0x2E3540). A call that shows the same buffer
    // again is not a new picture.
    PS2Runtime::RecompiledFunction g_swapOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_loadSwapOriginal = nullptr;
    void noteDisplayedBuffer(PS2Runtime *runtime)
    {
        static uint32_t s_last = 0xFFFFFFFFu; // the game's thread only
        const auto &gs = runtime->memory().gs();
        const uint32_t fbp = static_cast<uint32_t>(((gs.pmode & 1u) ? gs.dispfb1 : gs.dispfb2) & 0x1FFu);
        if (fbp == s_last)
            return;
        s_last = fbp;
        fpsNoteFlip(runtime->eeScheduler().currentVSyncTick());
    }
    void pcSwap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_swapOriginal(rdram, ctx, runtime);
        noteDisplayedBuffer(runtime);
    }
    void pcLoadSwap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_loadSwapOriginal(rdram, ctx, runtime);
        noteDisplayedBuffer(runtime);
    }

    // Black bars that stop one column short. The game draws them as quads from x = 0 to x = 639 of a
    // 640-wide screen, i.e. to 511.1875 of 512 pixels. The GS samples a pixel at its integer corner, so
    // column 511 is covered; the port's triangles sample at the centre (511.5), so column 511 kept the
    // picture behind. Both hooks end the quads at 640, the real screen edge.
    // PS2X_LOADING_BARS_FIX=0 leaves the quads as the game sends them.
    //
    // Loading pictures: engLoadIndicator::DrawScreenBorder (0x2E5778) hides the top and bottom of a
    // full-height picture. Hooked at DrawQuad2d (a1 = four {x, y, z, w} vertices): the coordinate
    // conversion below it is called directly by the generated code and never looks at the hook table.
    PS2Runtime::RecompiledFunction g_loadQuadOriginal = nullptr;
    void pcLoadQuad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t verts = GPR_U32(ctx, 5);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (ra == 0x2E5888u || ra == 0x2E589Cu) // DrawScreenBorder's two calls only
        {
            for (uint32_t i = 0; i < 4u; ++i)
                if (rd32(rdram, verts + i * 16u) == 639u)
                    wr32(rdram, verts + i * 16u, 640u);
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true))
                std::fprintf(stderr, "[loading] black bars widened to the screen edge\n");
        }
        g_loadQuadOriginal(rdram, ctx, runtime);
    }

    // Cutscene letterbox: ScreenBorder::Draw (0x1196D0) sends its two bars to primDrawQuad2D (0x343868)
    // already converted to 12.4 fixed point (as floats): a0/a3 are the left corners, a1/a2 the right
    // ones, 639 * 8192 / 640 = 8179 further on. Only that exact width is changed, to 8192.
    PS2Runtime::RecompiledFunction g_borderQuadOriginal = nullptr;
    void pcBorderQuad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        if (ra == 0x119A6Cu || ra == 0x119B04u) // ScreenBorder::Draw's two calls only
        {
            const float left = rdF(rdram, GPR_U32(ctx, 4));
            for (const uint32_t corner : {GPR_U32(ctx, 5), GPR_U32(ctx, 6)})
                if (rdF(rdram, corner) - left == 8179.0f)
                    wrF(rdram, corner, left + 8192.0f);
        }
        g_borderQuadOriginal(rdram, ctx, runtime);
    }

    bool hook(PS2Runtime *rt, uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &original)
    {
        if (!rt->hasFunction(address))
            return false;
        const PS2Runtime::RecompiledFunction current = rt->lookupFunction(address);
        if (current == fn)
            return original != nullptr; // already installed (the port restarted the game)
        original = current;
        return original && rt->registerFunction(address, fn);
    }
} // namespace

void loadSettings()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_addons = mokaddon::State();
        for (int i = 0; i < kKeyCount; ++i)
            g_values[i] = kKeys[i].def;
        g_rendererVulkan.store(kDefaultVulkan);
        g_rendererChoice.store(kDefaultVulkan);
        std::ifstream in(settingsPath());
        std::string line;
        int oldRayTracing = 0;
        bool newRayTracing = false, hasPreset = false;
        while (std::getline(in, line))
        {
            const size_t eq = line.find('=');
            if (line.empty() || line[0] == '#' || eq == std::string::npos)
                continue;
            const std::string k = line.substr(0, eq);
            g_addons.readLine(k, line.substr(eq + 1));
            if (k == "renderer") // opengl or vulkan; saveLocked keeps the line unless the menu changes it
            {
                g_rendererVulkan.store(usesVulkan(line.c_str() + eq + 1, "pc_settings.ini"));
                g_rendererChoice.store(g_rendererVulkan.load());
            }
            const int v = std::atoi(line.c_str() + eq + 1);
            if (k == mokaddon::kOldRayTracing)
                oldRayTracing = v;
            for (int i = 0; i < kKeyCount; ++i)
                if (k == kKeys[i].name)
                {
                    g_values[i] = v;
                    hasPreset = hasPreset || i == kGfxPreset;
                    newRayTracing = newRayTracing || (i >= kGfxRtOcclusion && i <= kGfxRtReflections);
                }
        }
        for (int i = 0; i < 3 && !newRayTracing; ++i)
            g_values[kGfxRtOcclusion + i] = mokaddon::fromOldRayTracing(oldRayTracing, i);
        g_values[kWindowMode] = std::clamp(g_values[kWindowMode], 0, 2);
        g_values[kResolution] = std::clamp(g_values[kResolution], 0, kResolutionCount - 1);
        g_values[kAspect] = std::clamp(g_values[kAspect], 0, 2);
        g_values[kVsync] = std::clamp(g_values[kVsync], 0, 1);
        g_values[kFilter] = std::clamp(g_values[kFilter], 0, 2);
        g_values[kGfxAA] = std::clamp(g_values[kGfxAA], 0, kAaCount - 1);
        if (g_values[kGfxAA] == kAaUnused)
            g_values[kGfxAA] = kAaSmaa;
        g_values[kGfxRenderRes] = std::clamp(g_values[kGfxRenderRes], 0, kRenderResCount - 1);
        g_values[kGfxAniso] = std::clamp(g_values[kGfxAniso], 0, kAnisoCount - 1);
        g_values[kGfxFrameRate] = std::clamp(g_values[kGfxFrameRate], 0, kFrameRateCount - 1);
        g_values[kGfxFrameGen] = std::clamp(g_values[kGfxFrameGen], 0, 1);
        g_values[kGfxSharpen] = std::clamp(g_values[kGfxSharpen], 0, 3);
        g_values[kGfxHdr] = std::clamp(g_values[kGfxHdr], 0, 1);
        g_values[kGfxHdrPeak] = std::clamp(g_values[kGfxHdrPeak], 0, kHdrPeakCount - 1);
        g_values[kGfxHdrPaper] = std::clamp(g_values[kGfxHdrPaper], 0, kHdrPaperCount - 1);
        g_values[kGfxHdrGamma] = std::clamp(g_values[kGfxHdrGamma], 0, 1);
        g_values[kGfxAutoRes] = std::clamp(g_values[kGfxAutoRes], 0, 1);
        for (int i = kGfxRtOcclusion; i <= kGfxRtReflections; ++i)
            g_values[i] = std::clamp(g_values[i], 0, 1);
        g_values[kFpsCounter] = std::clamp(g_values[kFpsCounter], 0, 2);
        g_values[kAudioMaster] = std::clamp(g_values[kAudioMaster], 0, mokvol::kSteps);
        g_values[kAudioMovies] = std::clamp(g_values[kAudioMovies], 0, mokvol::kSteps);
        g_values[kHudShape] = std::clamp(g_values[kHudShape], 0, 1);
        g_values[kAudioBackground] = std::clamp(g_values[kAudioBackground], 0, 1);
        std::copy(std::begin(g_values), std::end(g_values), std::begin(g_stored));
        applyAddonsLocked();
        g_presetMemory = mokpreset::Memory();
        g_values[kGfxPreset] = g_stored[kGfxPreset] = mokpreset::ofFile(hasPreset, g_values[kGfxPreset], presetSettingsLocked(), g_addons);
        g_fpsMode.store(g_values[kFpsCounter]);
        for (int i = 0; i < mokaddon::kCount; ++i)
            if (!g_addons.on(mokaddon::kAddons[i].id))
                std::fprintf(stderr, "[pcsettings] add-on not installed: %s\n", mokaddon::kAddons[i].id);
    }
    if (const char *r = std::getenv("PS2X_RENDERER"); r && r[0])
        g_rendererVulkan.store(usesVulkan(r, "PS2X_RENDERER"));
    applyAspectFlags(getValue(kAspect));
    const char *ws = std::getenv("PS2X_WIDESCREEN");
    if (ws && ws[0])
        g_widescreen.store(ws[0] != '0');
    if (getValue(kGfxPreset) == mokpreset::kAutomatic) // once the renderer is known. The file has it at the next change
    {
        const mokpreset::Pc pc = presetPc();
        std::lock_guard<std::mutex> lock(g_mutex);
        choosePresetLocked(mokpreset::kAutomatic, pc);
    }
    pushGsGraphics();
    g_loaded.store(true);
    g_generation.fetch_add(1);
}

bool resetSettings(std::string &message)
{
    const std::filesystem::path path = settingsPath();
    std::filesystem::path backup = path;
    backup += ".bak";
    std::error_code ec;
    const bool existed = std::filesystem::exists(path, ec);
    if (existed && (!std::filesystem::copy_file(path, backup, std::filesystem::copy_options::overwrite_existing, ec) || ec))
    {
        message = "Settings were not reset: could not back up " + path.string();
        return false;
    }
    bool written;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < kKeyCount; ++i)
            g_values[i] = g_stored[i] = kKeys[i].def; // loadSettings, which comes next, applies the add-ons
        g_values[kGfxPreset] = g_stored[kGfxPreset] = mokpreset::find(presetSettingsLocked(), mokaddon::State());
        g_rendererChoice.store(kDefaultVulkan);
        written = saveLocked(mokrenderer::wordOf(mokrenderer::defaultOf(kBuilt)));
    }
    if (!written || !mokctl::resetAll())
    {
        message = "Settings were not reset: could not write " + path.string();
        return false;
    }
    message = existed ? "All settings are back to their defaults. The old file is " + backup.string()
                      : "Wrote the default settings to " + path.string();
    return true;
}

void initialWindowSize(int &width, int &height, bool &vsync)
{
    if (!g_loaded.load())
        loadSettings();
    const Resolution &r = kResolutions[std::clamp(getValue(kResolution), 0, kResolutionCount - 1)];
    width = r.w;
    height = r.h;
    vsync = getValue(kVsync) != 0;
    if (getValue(kWindowMode) != 0)
    {
        width = 1280;
        height = 720;
    }
}

void noteMovieFrame()
{
    g_lastMovieFrameMs.store(nowMs());
}

bool widescreen()
{
    return g_widescreen.load();
}

void install(PS2Runtime *runtime)
{
    if (!g_loaded.load())
        loadSettings();
    const char *off = std::getenv("PS2X_PC_SETTINGS");
    const bool menus = !(off && off[0] == '0');
    if (menus)
    {
        const bool open = hook(runtime, 0x358200u, &pcOpen, g_openOriginal);
        const bool read = hook(runtime, 0x3583f8u, &pcRead, g_readOriginal);
        const bool print = hook(runtime, 0x2a75e8u, &pcPrint, g_printOriginal);
        std::fprintf(stderr, "[pcsettings] menu hooks: open=%d read=%d commands=%d (settings: %s)\n", open, read,
                     print, settingsPath().string().c_str());
    }
    const bool a = hook(runtime, 0x3623c0u, &pcBuildCall, g_buildCallOriginal);
    const bool b = hook(runtime, 0x2e0888u, &pcDefaultCamera, g_defaultCameraOriginal);
    const bool c = hook(runtime, 0x100230u, &pcLevelStart, g_levelStartOriginal);
    if (std::getenv("MOK_START_LEVEL"))
        hook(runtime, 0x1008D8u, &testDoLevel, g_doLevelOriginal);
    if (std::getenv("MOK_EXIT_LEVEL_FILE"))
        hook(runtime, 0x2B0CA8u, &testExitLevel, g_deathSequenceOriginal);
    if (!hook(runtime, mokload::kOpeningPicture, &pcOpeningPicture, g_openingPictureOriginal))
        std::fprintf(stderr, "[loading] the wait for the slide show is not in place\n");
    if (!hook(runtime, mokstudio::kFirstScreen, &pcFirstScreen, g_firstScreenOriginal))
        std::fprintf(stderr, "[movie] the 989 Studios video is not in place\n");
    const bool d = hook(runtime, 0x3506e0u, &pcBuild, g_buildOriginal);
    hook(runtime, 0x34fb80u, &pcSetCamera, g_setCameraOriginal);
    hook(runtime, 0x356760u, &pcEnvEndFrame, g_envEndFrameOriginal);
    hook(runtime, 0x356668u, &pcEnvEndFrame2, g_envEndFrame2Original);
    const bool swap = hook(runtime, 0x367368u, &pcSwap, g_swapOriginal);
    const bool loadSwap = hook(runtime, 0x2E3540u, &pcLoadSwap, g_loadSwapOriginal);
    std::fprintf(stderr, "[fps] counter hooks: swap=%d loading=%d (fps_counter=%d)\n", swap, loadSwap, g_fpsMode.load());
    if (const char *bars = std::getenv("PS2X_LOADING_BARS_FIX"); !(bars && bars[0] == '0'))
    {
        hook(runtime, 0x2E28A0u, &pcLoadQuad, g_loadQuadOriginal);
        hook(runtime, 0x343868u, &pcBorderQuad, g_borderQuadOriginal);
    }
    mokglyph::install(runtime);
    mokcam::install(runtime);
    std::fprintf(stderr, "[widescreen] hooks camera=%d/%d default=%d level=%d, %s\n", a, d, b, c,
                 g_widescreen.load() ? "16:9" : "4:3");
}

// ---------------------------------------------------------------------------------------------
// Graphics page: picture passes on the finished PS2 frame (window thread).
//   source resolution:  [SMAA] -> [contrast-adaptive sharpening]
//   to the window:      smooth (bilinear) | sharp pixels (nearest) | high quality (Catmull-Rom bicubic)
// With everything at its default (smooth, AA off, sharpening off) the frame is drawn exactly as
// before, like PCSX2's default output.
// ---------------------------------------------------------------------------------------------
namespace
{
    // AMD FidelityFX CAS (contrast-adaptive sharpening), same-size form.
    // Two changes to the original: one strength for all three colours (separate ones left red and green dots along
    // edges), and the result stays within 3 steps of what the pixel and its neighbours show, so that an edge gets steeper but
    // never a bright or dark line along it (the borders of the ground tiles stood out as squares).
    const char *kCasFs = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 texel;
uniform vec4 uvClamp;
uniform float sharpness;
out vec4 finalColor;
vec3 S(vec2 o) { return texture(texture0, clamp(fragTexCoord + o * texel, uvClamp.xy, uvClamp.zw)).rgb; }
void main()
{
    vec3 a = S(vec2(-1.0, -1.0)), b = S(vec2(0.0, -1.0)), c = S(vec2(1.0, -1.0));
    vec3 d = S(vec2(-1.0, 0.0)), e = S(vec2(0.0, 0.0)), f = S(vec2(1.0, 0.0));
    vec3 g = S(vec2(-1.0, 1.0)), h = S(vec2(0.0, 1.0)), i = S(vec2(1.0, 1.0));
    vec3 mn = min(min(min(d, e), min(f, b)), h);
    vec3 mn2 = min(mn, min(min(a, c), min(g, i)));
    mn += mn2;
    vec3 mx = max(max(max(d, e), max(f, b)), h);
    vec3 mx2 = max(mx, max(max(a, c), max(g, i)));
    mx += mx2;
    vec3 lo = min(min(min(d, e), min(f, b)), h), hi = max(max(max(d, e), max(f, b)), h);
    vec3 amp = clamp(min(mn, 2.0 - mx) / max(mx, vec3(1e-5)), 0.0, 1.0);
    float w = sqrt(dot(amp, vec3(0.299, 0.587, 0.114))) * (-1.0 / mix(8.0, 5.0, sharpness));
    vec3 outc = (b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w);
    finalColor = vec4(clamp(outc, lo - 0.012, hi + 0.012), 1.0);
}
)";

    // Catmull-Rom bicubic (16 taps at texel centres).
    const char *kBicubicFs = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 texSize;
uniform vec4 uvClamp;
out vec4 finalColor;
vec3 T(vec2 p) { return texture(texture0, clamp((p + 0.5) / texSize, uvClamp.xy, uvClamp.zw)).rgb; }
void main()
{
    vec2 p = fragTexCoord * texSize - 0.5;
    vec2 i = floor(p);
    vec2 f = p - i;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 wx[4] = vec2[4](w0, w1, w2, w3);
    vec3 sum = vec3(0.0);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            sum += T(i + vec2(float(x - 1), float(y - 1))) * (wx[x].x * wx[y].y);
    finalColor = vec4(clamp(sum, 0.0, 1.0), 1.0);
}
)";

    // Supersampling: averages the footprint of each window pixel (bilinear taps on a k x k grid), so a
    // picture drawn at 2x-4x the window's need comes out smooth instead of aliased.
    const char *kDownFs = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 texel;
uniform vec4 uvClamp;
uniform vec2 ratio;
out vec4 finalColor;
void main()
{
    int kx = int(clamp(ceil(ratio.x), 1.0, 8.0));
    int ky = int(clamp(ceil(ratio.y), 1.0, 8.0));
    vec3 sum = vec3(0.0);
    for (int j = 0; j < ky; ++j)
        for (int i = 0; i < kx; ++i)
        {
            vec2 o = (vec2((float(i) + 0.5) / float(kx), (float(j) + 0.5) / float(ky)) - 0.5) * ratio;
            sum += texture(texture0, clamp(fragTexCoord + o * texel, uvClamp.xy, uvClamp.zw)).rgb;
        }
    finalColor = vec4(sum / float(kx * ky), 1.0);
}
)";

    struct PicturePass
    {
        Shader shader{};
        bool ok = false;
        int texel = -1, uvClamp = -1, sharpness = -1, texSize = -1, ratio = -1;
    };
    PicturePass g_casPass, g_bicubicPass, g_downPass;
    bool g_passesTried = false;
    RenderTexture2D g_passTarget[2]{};
    int g_passW = 0, g_passH = 0;

    // HDR: the frame is first drawn into this SDR composite, then mapped to HDR (hdrFrameEnd).
    RenderTexture2D g_hdrComposite{};
    bool g_hdrCompositeBound = false;
    // After a pass ends its texture mode, drawing goes back to the composite when HDR is on.
    void rebindFrameTarget()
    {
        if (g_hdrCompositeBound)
            BeginTextureMode(g_hdrComposite);
    }

    void loadPass(PicturePass &p, const char *fs, const char *name)
    {
        p.shader = LoadShaderFromMemory(nullptr, fs);
        p.ok = IsShaderValid(p.shader) && p.shader.id != rlGetShaderIdDefault();
        if (p.ok)
        {
            p.texel = GetShaderLocation(p.shader, "texel");
            p.uvClamp = GetShaderLocation(p.shader, "uvClamp");
            p.sharpness = GetShaderLocation(p.shader, "sharpness");
            p.texSize = GetShaderLocation(p.shader, "texSize");
            p.ratio = GetShaderLocation(p.shader, "ratio");
        }
        std::fprintf(stderr, "[graphics] %s shader %s\n", name, p.ok ? "ready" : "FAILED (pass skipped)");
    }

    // Uniforms for sampling the w x h picture in the top-left of a texW x texH texture.
    void setPassUniforms(const PicturePass &p, int texW, int texH, int w, int h, float sharp)
    {
        const float texel[2] = {1.0f / static_cast<float>(texW), 1.0f / static_cast<float>(texH)};
        const float clampv[4] = {0.5f / texW, 0.5f / texH, (w - 0.5f) / texW, (h - 0.5f) / texH};
        const float size[2] = {static_cast<float>(texW), static_cast<float>(texH)};
        if (p.texel >= 0)
            SetShaderValue(p.shader, p.texel, texel, SHADER_UNIFORM_VEC2);
        if (p.uvClamp >= 0)
            SetShaderValue(p.shader, p.uvClamp, clampv, SHADER_UNIFORM_VEC4);
        if (p.texSize >= 0)
            SetShaderValue(p.shader, p.texSize, size, SHADER_UNIFORM_VEC2);
        if (p.sharpness >= 0)
            SetShaderValue(p.shader, p.sharpness, &sharp, SHADER_UNIFORM_FLOAT);
    }

    void ensurePassTargets(int w, int h)
    {
        if (g_passW == w && g_passH == h && IsRenderTextureValid(g_passTarget[0]))
            return;
        for (RenderTexture2D &t : g_passTarget)
        {
            if (IsRenderTextureValid(t))
                UnloadRenderTexture(t);
            t = LoadRenderTexture(w, h);
            SetTextureFilter(t.texture, TEXTURE_FILTER_BILINEAR);
            SetTextureWrap(t.texture, TEXTURE_WRAP_CLAMP);
        }
        g_passW = w;
        g_passH = h;
    }
}

namespace
{
#include "../../third_party/smaa/smaa_glsl.inc"
#include "../../third_party/smaa/AreaTex.h"
#include "../../third_party/smaa/SearchTex.h"

    // SMAA 1x (Jimenez et al.), ULTRA preset, at the PS2 picture's resolution: luma edges ->
    // blending weights (area and search lookup tables) -> neighbourhood blending. Every pass
    // derives its texture coordinate from the quad's position, so coordinates are the targets'
    // own rows and all passes agree; the result lands in g_passTarget[1] (rows bottom-up),
    // read from g_passTarget[0] which holds a copy of the picture.
    struct SmaaState
    {
        bool ok = false;
        Shader edge{}, weight{}, blend{};
        int edgeMetrics = -1, weightMetrics = -1, blendMetrics = -1;
        int weightArea = -1, weightSearch = -1, blendWeights = -1;
        Texture2D area{}, search{};
        RenderTexture2D edges{}, weights{};
        int w = 0, h = 0;
    } g_smaa;
    bool g_smaaTried = false;

    std::string smaaShader(bool vertex, const char *body)
    {
        std::string s = "#version 330\n#define SMAA_GLSL_3\n#define SMAA_PRESET_ULTRA\n"
                        "uniform vec4 smaaMetrics;\n#define SMAA_RT_METRICS smaaMetrics\n";
        s += vertex ? "#define SMAA_INCLUDE_PS 0\n" : "#define SMAA_INCLUDE_VS 0\n";
        s += kSmaaSource;
        s += body;
        return s;
    }

    void loadSmaa()
    {
        g_smaaTried = true;
        const char *vsHead = "\nin vec3 vertexPosition;\nuniform mat4 mvp;\nout vec2 vTex;\n";
        const std::string edgeVs = smaaShader(true, (std::string(vsHead) + R"(out vec4 vOff[3];
void main() { gl_Position = mvp * vec4(vertexPosition, 1.0); vTex = gl_Position.xy * 0.5 + 0.5; SMAAEdgeDetectionVS(vTex, vOff); }
)").c_str());
        const std::string edgeFs = smaaShader(false, R"(
in vec2 vTex; in vec4 vOff[3]; uniform sampler2D texture0; out vec4 finalColor;
void main() { finalColor = vec4(SMAALumaEdgeDetectionPS(vTex, vOff, texture0), 0.0, 0.0); }
)");
        const std::string weightVs = smaaShader(true, (std::string(vsHead) + R"(out vec2 vPix; out vec4 vOff[3];
void main() { gl_Position = mvp * vec4(vertexPosition, 1.0); vTex = gl_Position.xy * 0.5 + 0.5; SMAABlendingWeightCalculationVS(vTex, vPix, vOff); }
)").c_str());
        const std::string weightFs = smaaShader(false, R"(
in vec2 vTex; in vec2 vPix; in vec4 vOff[3]; uniform sampler2D texture0; uniform sampler2D areaTex; uniform sampler2D searchTex;
out vec4 finalColor;
void main() { finalColor = SMAABlendingWeightCalculationPS(vTex, vPix, vOff, texture0, areaTex, searchTex, vec4(0.0)); }
)");
        const std::string blendVs = smaaShader(true, (std::string(vsHead) + R"(out vec4 vOff;
void main() { gl_Position = mvp * vec4(vertexPosition, 1.0); vTex = gl_Position.xy * 0.5 + 0.5; SMAANeighborhoodBlendingVS(vTex, vOff); }
)").c_str());
        const std::string blendFs = smaaShader(false, R"(
in vec2 vTex; in vec4 vOff; uniform sampler2D texture0; uniform sampler2D blendTex; out vec4 finalColor;
void main() { finalColor = vec4(SMAANeighborhoodBlendingPS(vTex, vOff, texture0, blendTex).rgb, 1.0); }
)");
        SmaaState &s = g_smaa;
        s.edge = LoadShaderFromMemory(edgeVs.c_str(), edgeFs.c_str());
        s.weight = LoadShaderFromMemory(weightVs.c_str(), weightFs.c_str());
        s.blend = LoadShaderFromMemory(blendVs.c_str(), blendFs.c_str());
        const unsigned def = rlGetShaderIdDefault();
        s.ok = IsShaderValid(s.edge) && IsShaderValid(s.weight) && IsShaderValid(s.blend) && s.edge.id != def &&
               s.weight.id != def && s.blend.id != def;
        if (s.ok)
        {
            s.edgeMetrics = GetShaderLocation(s.edge, "smaaMetrics");
            s.weightMetrics = GetShaderLocation(s.weight, "smaaMetrics");
            s.blendMetrics = GetShaderLocation(s.blend, "smaaMetrics");
            s.weightArea = GetShaderLocation(s.weight, "areaTex");
            s.weightSearch = GetShaderLocation(s.weight, "searchTex");
            s.blendWeights = GetShaderLocation(s.blend, "blendTex");
            // Lookup tables as RGBA8 (raylib's 1- and 2-channel formats swizzle the channels).
            std::vector<uint8_t> rgba(static_cast<size_t>(AREATEX_WIDTH) * AREATEX_HEIGHT * 4u);
            for (size_t i = 0; i < static_cast<size_t>(AREATEX_WIDTH) * AREATEX_HEIGHT; ++i)
            {
                rgba[i * 4 + 0] = areaTexBytes[i * 2 + 0];
                rgba[i * 4 + 1] = areaTexBytes[i * 2 + 1];
                rgba[i * 4 + 2] = 0;
                rgba[i * 4 + 3] = 255;
            }
            Image img{rgba.data(), AREATEX_WIDTH, AREATEX_HEIGHT, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            s.area = LoadTextureFromImage(img);
            rgba.assign(static_cast<size_t>(SEARCHTEX_WIDTH) * SEARCHTEX_HEIGHT * 4u, 255);
            for (size_t i = 0; i < static_cast<size_t>(SEARCHTEX_WIDTH) * SEARCHTEX_HEIGHT; ++i)
                rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = searchTexBytes[i];
            img = Image{rgba.data(), SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            s.search = LoadTextureFromImage(img);
            SetTextureFilter(s.area, TEXTURE_FILTER_BILINEAR);
            SetTextureFilter(s.search, TEXTURE_FILTER_BILINEAR);
            SetTextureWrap(s.area, TEXTURE_WRAP_CLAMP);
            SetTextureWrap(s.search, TEXTURE_WRAP_CLAMP);
            s.ok = s.area.id != 0 && s.search.id != 0;
        }
        std::fprintf(stderr, "[graphics] SMAA shaders %s\n", s.ok ? "ready" : "FAILED (anti-aliasing off)");
    }

    void runSmaa(const Texture &pic, const Rectangle &picSrc, int w, int h)
    {
        SmaaState &s = g_smaa;
        if (s.w != w || s.h != h || !IsRenderTextureValid(s.edges))
        {
            if (IsRenderTextureValid(s.edges))
                UnloadRenderTexture(s.edges);
            if (IsRenderTextureValid(s.weights))
                UnloadRenderTexture(s.weights);
            s.edges = LoadRenderTexture(w, h);
            s.weights = LoadRenderTexture(w, h);
            SetTextureFilter(s.edges.texture, TEXTURE_FILTER_BILINEAR);
            SetTextureFilter(s.weights.texture, TEXTURE_FILTER_BILINEAR);
            SetTextureWrap(s.edges.texture, TEXTURE_WRAP_CLAMP);
            SetTextureWrap(s.weights.texture, TEXTURE_WRAP_CLAMP);
            s.w = w;
            s.h = h;
        }
        const Rectangle full{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
        const float metrics[4] = {1.0f / w, 1.0f / h, static_cast<float>(w), static_cast<float>(h)};
        // 0: the picture at its own size (rows bottom-up, as every target below).
        BeginTextureMode(g_passTarget[0]);
        DrawTexturePro(pic, picSrc, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndTextureMode();
        SetTextureWrap(g_passTarget[0].texture, TEXTURE_WRAP_CLAMP);
        // Edges and weights are data, not colours: raylib's alpha blending multiplied them by their alpha (0 for the
        // edges), which left nothing to blend and made SMAA a plain copy.
        rlDisableColorBlend();
        // 1: edges.
        BeginTextureMode(s.edges);
        ClearBackground(BLANK);
        BeginShaderMode(s.edge);
        SetShaderValue(s.edge, s.edgeMetrics, metrics, SHADER_UNIFORM_VEC4);
        DrawTexturePro(g_passTarget[0].texture, full, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
        EndTextureMode();
        // 2: blending weights.
        BeginTextureMode(s.weights);
        ClearBackground(BLANK);
        BeginShaderMode(s.weight);
        SetShaderValue(s.weight, s.weightMetrics, metrics, SHADER_UNIFORM_VEC4);
        SetShaderValueTexture(s.weight, s.weightArea, s.area);
        SetShaderValueTexture(s.weight, s.weightSearch, s.search);
        DrawTexturePro(s.edges.texture, full, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
        EndTextureMode();
        // 3: neighbourhood blending into g_passTarget[1].
        BeginTextureMode(g_passTarget[1]);
        BeginShaderMode(s.blend);
        SetShaderValue(s.blend, s.blendMetrics, metrics, SHADER_UNIFORM_VEC4);
        SetShaderValueTexture(s.blend, s.blendWeights, s.weights.texture);
        DrawTexturePro(g_passTarget[0].texture, full, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
        EndTextureMode();
        rlEnableColorBlend();
        rebindFrameTarget();
    }
}

void presentFrame(Texture &frameTexture, const Rectangle &src, const Rectangle &dst)
{
    int upscale, aa, sharpenLevel;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        upscale = std::clamp(g_values[kFilter], 0, 2);
        aa = g_values[kGfxAA];
        sharpenLevel = std::clamp(g_values[kGfxSharpen], 0, 3);
    }
    const bool minify = src.width > dst.width * 1.05f || src.height > dst.height * 1.05f;
    if ((aa || sharpenLevel || upscale == 2 || minify) && !g_passesTried)
    {
        g_passesTried = true;
        loadPass(g_casPass, kCasFs, "sharpening");
        loadPass(g_bicubicPass, kBicubicFs, "bicubic upscaling");
        loadPass(g_downPass, kDownFs, "supersampling downsample");
    }
    if (aa == kAaSmaa && !g_smaaTried)
        loadSmaa();
    const bool doSmaa = aa == kAaSmaa && g_smaa.ok;
    const bool doSharpen = sharpenLevel && g_casPass.ok;
    const bool doBicubic = upscale == 2 && g_bicubicPass.ok;
    const int w = std::max(1, static_cast<int>(src.width));
    const int h = std::max(1, static_cast<int>(src.height));

    // The picture to enlarge: the frame itself, or the last source-resolution pass.
    const Texture *pic = &frameTexture;
    Rectangle picSrc = src;
    int picTexW = frameTexture.width, picTexH = frameTexture.height;
    if (doSmaa || doSharpen)
    {
        ensurePassTargets(w, h);
        SetTextureFilter(frameTexture, TEXTURE_FILTER_BILINEAR);
        int target = 0;
        const Rectangle full{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
        if (doSmaa)
        {
            runSmaa(*pic, picSrc, w, h);
            pic = &g_passTarget[1].texture;
            picSrc = Rectangle{0.0f, 0.0f, static_cast<float>(w), -static_cast<float>(h)};
            picTexW = w;
            picTexH = h;
            target = 0;
        }
        if (doSharpen)
        {
            static const float kStrength[4] = {0.0f, 0.3f, 0.6f, 1.0f};
            BeginTextureMode(g_passTarget[target]);
            BeginShaderMode(g_casPass.shader);
            setPassUniforms(g_casPass, picTexW, picTexH, w, h, kStrength[sharpenLevel]);
            DrawTexturePro(*pic, picSrc, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            EndShaderMode();
            EndTextureMode();
            rebindFrameTarget();
            pic = &g_passTarget[target].texture;
            picSrc = Rectangle{0.0f, 0.0f, static_cast<float>(w), -static_cast<float>(h)};
            picTexW = w;
            picTexH = h;
        }
    }

    Texture picTex = *pic;
    if (minify && g_downPass.ok)
    {
        // Larger than the window (higher internal resolution / supersampling): average down.
        SetTextureFilter(picTex, TEXTURE_FILTER_BILINEAR);
        BeginShaderMode(g_downPass.shader);
        setPassUniforms(g_downPass, picTexW, picTexH, w, h, 0.0f);
        const float ratio[2] = {std::fabs(picSrc.width) / std::max(1.0f, dst.width), std::fabs(picSrc.height) / std::max(1.0f, dst.height)};
        if (g_downPass.ratio >= 0)
            SetShaderValue(g_downPass.shader, g_downPass.ratio, ratio, SHADER_UNIFORM_VEC2);
        DrawTexturePro(picTex, picSrc, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
    }
    else if (doBicubic)
    {
        SetTextureFilter(picTex, TEXTURE_FILTER_POINT);
        BeginShaderMode(g_bicubicPass.shader);
        setPassUniforms(g_bicubicPass, picTexW, picTexH, w, h, 0.0f);
        DrawTexturePro(picTex, picSrc, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
    }
    else
    {
        SetTextureFilter(picTex, upscale == 1 ? TEXTURE_FILTER_POINT : TEXTURE_FILTER_BILINEAR);
        DrawTexturePro(picTex, picSrc, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    }
    // The pass targets keep bilinear filtering for the next frame's passes.
    if (pic != &frameTexture)
        SetTextureFilter(g_passTarget[0].texture, TEXTURE_FILTER_BILINEAR), SetTextureFilter(g_passTarget[1].texture, TEXTURE_FILTER_BILINEAR);
}

// ---------------------------------------------------------------------------------------------
// HDR (graphics.hdr): SDR composite -> inverse tone mapping -> scRGB swap chain (mok_hdr.cpp).
// ---------------------------------------------------------------------------------------------
namespace
{
    // PS2 picture as shown on an SDR screen (gamma 2.2) to scRGB. Everything below the knee stays at
    // paper white; brighter parts are lifted smoothly towards the peak, keeping their hue.
    const char *kHdrFs = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform float paperScale;
uniform float peakRatio;
uniform float knee;
uniform float srgb;
out vec4 finalColor;
float bayer(vec2 p)
{
    ivec2 i = ivec2(mod(p, 4.0));
    int m[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    return (float(m[i.y * 4 + i.x]) + 0.5) / 16.0;
}
void main()
{
    vec3 c = texture(texture0, fragTexCoord).rgb;
    c = clamp(c + (bayer(gl_FragCoord.xy) - 0.5) / 255.0, 0.0, 1.0);
    vec3 lin = srgb > 0.5 ? mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)) : pow(c, vec3(2.2));
    float y = dot(lin, vec3(0.2126, 0.7152, 0.0722));
    float t = clamp((y - knee) / (1.0 - knee), 0.0, 1.0);
    vec3 o = lin * (1.0 + (peakRatio - 1.0) * t * t);
    o *= min(1.0, peakRatio / max(max(o.r, o.g), max(o.b, 1e-6)));
    finalColor = vec4(o * paperScale, 1.0);
}
)";

    Shader g_hdrShader{};
    bool g_hdrShaderTried = false;
    bool g_hdrShaderOk = false;
    int g_hdrLocPaper = -1, g_hdrLocPeak = -1, g_hdrLocKnee = -1, g_hdrLocSrgb = -1;
    unsigned g_hdrFbo = 0;
    unsigned g_hdrFboTex = 0;
    uint32_t g_hdrFboGen = 0;
    int64_t g_hdrRetryAfterMs = 0;
    bool g_hdrWasActive = false;
    // An HDR start (or its presentation) failed: presenterApply stops making the HDR window, so FULLSCREEN
    // goes back to exclusive fullscreen instead of flipping between window modes every retry. Cleared when
    // HDR starts, or when the player switches the HDR setting off.
    bool g_hdrStartFailed = false;
    float g_hdrMenuFade = 1.0f; // 1 = full highlight range, 0 = everything at paper white (PC menu open)

    int hdrSetting()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_values[kGfxHdr];
    }

    // The window presenterApply must make: the HDR one (borderless or windowed, never exclusive
    // fullscreen) while HDR runs or is about to start. hdrFrameBegin starts HDR only once the window is
    // out of exclusive fullscreen, and stops it before presenterApply goes back (one frame later).
    // The Vulkan renderer also draws in a child window, so it needs the same window, HDR or not.
    bool hdrWindowWanted()
    {
        if (mokvkgame::requested())
            return true;
        if (mokhdr::active())
            return true;
        return hdrSetting() != 0 && g_hdrReason.load() == mokhdr::kReasonOk && !g_hdrStartFailed;
    }

    void hdrDetectNow()
    {
        const mokhdr::Detect d = mokhdr::detect(GetWindowHandle());
        // Monitors often report an optimistic peak; AUTO stays at 1000 nits or below.
        float peak = d.monitorPeak > 0.0f ? std::clamp(d.monitorPeak, 400.0f, 1000.0f) : 1000.0f;
        float paper = d.monitorPaper > 0.0f ? d.monitorPaper : 200.0f;
        g_hdrAutoPeak.store(peak);
        g_hdrAutoPaper.store(paper);
        int reason = d.reason;
        // A failure to start stays reported until the next retry.
        if (reason == mokhdr::kReasonOk && mokhdr::lastReason() != mokhdr::kReasonOk && !mokhdr::active() &&
            nowMs() < g_hdrRetryAfterMs)
            reason = mokhdr::lastReason();
        g_hdrReason.store(reason);
    }

    // Paper white (nits), peak / paper and the transfer curve (1 sRGB, 0 gamma 2.2) for this frame.
    void hdrLevels(float &paper, float &peakRatio, float &srgb)
    {
        int peakIdx, paperIdx;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            peakIdx = std::clamp(g_values[kGfxHdrPeak], 0, kHdrPeakCount - 1);
            paperIdx = std::clamp(g_values[kGfxHdrPaper], 0, kHdrPaperCount - 1);
            srgb = g_values[kGfxHdrGamma] == 0 ? 1.0f : 0.0f;
        }
        const float peak = kHdrPeak[peakIdx] ? static_cast<float>(kHdrPeak[peakIdx]) : g_hdrAutoPeak.load();
        paper = kHdrPaper[paperIdx] ? static_cast<float>(kHdrPaper[paperIdx]) : g_hdrAutoPaper.load();
        // While PC SETTINGS is open its page sits at paper white (fades over about 250 ms).
        const float fadeTarget = g_menu.open ? 0.0f : 1.0f;
        g_hdrMenuFade += std::clamp(fadeTarget - g_hdrMenuFade, -0.07f, 0.07f);
        peakRatio = 1.0f + (std::max(1.0f, peak / paper) - 1.0f) * g_hdrMenuFade;
    }
}

// Vulkan renderer (vk/mok_vk_game.cpp): the same settings presentFrame and hdrFrameEnd use.
bool rendererVulkan() { return g_rendererVulkan.load(); }

PresenterSettings presenterSettings()
{
    static int frame = 0;
    if ((frame++ % 60) == 0)
    {
        hdrDetectNow();
        g_windowRuns.store(true);
        pushRayTracing(); // frame generation may have become possible or impossible: another monitor
    }
    static const float kStrength[4] = {0.0f, 0.3f, 0.6f, 1.0f};
    PresenterSettings s;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        s.upscale = std::clamp(g_values[kFilter], 0, 2);
        s.aa = g_values[kGfxAA];
        s.sharpen = kStrength[std::clamp(g_values[kGfxSharpen], 0, 3)];
        s.vsync = g_values[kVsync] != 0;
        s.hdr = g_values[kGfxHdr] != 0;
    }
    s.hdr = s.hdr && g_hdrReason.load() == mokhdr::kReasonOk;
    float srgb = 1.0f;
    hdrLevels(s.paperNits, s.peakRatio, srgb);
    s.srgbCurve = srgb > 0.5f;
    return s;
}

void hdrFrameBegin()
{
    static int frame = 0;
    if ((frame++ % 60) == 0)
        hdrDetectNow();
    const int want = hdrSetting();
    if (!want && g_hdrStartFailed)
    {
        g_hdrStartFailed = false;
        std::fprintf(stderr, "[hdr] setting OFF: the next time HDR is switched on it is tried again\n");
    }
    if (g_hdrWasActive && !mokhdr::active())
    {
        // Stopped since the last frame without being asked to (hdrFrameEnd could not lock the shared
        // texture, or the swap chain / device failed in mok_hdr.cpp).
        g_hdrWasActive = false;
        g_hdrStartFailed = true;
        g_hdrRetryAfterMs = nowMs() + 2000;
        const int lost = mokhdr::lastReason() != mokhdr::kReasonOk ? mokhdr::lastReason() : static_cast<int>(mokhdr::kReasonPresentFailed);
        g_hdrReason.store(lost);
        std::fprintf(stderr, "[hdr] stopped by a failure (reason %d): SDR picture; retried in 2 s while the window is not "
                             "exclusive fullscreen (FULLSCREEN stays exclusive until HDR is switched off and on)\n",
                     lost);
        g_generation.fetch_add(1); // presenterApply: GL vsync and window mode follow HDR
    }
    const bool canHdr = want && g_hdrReason.load() == mokhdr::kReasonOk;
    const int w = std::max(1, GetRenderWidth()), h = std::max(1, GetRenderHeight());
    if (canHdr && !mokhdr::active() && nowMs() >= g_hdrRetryAfterMs)
    {
        if (IsWindowFullscreen())
        {
            // The HDR child swap chain is never made under an exclusive OpenGL fullscreen window:
            // presenterApply switches to the HDR window first (this frame or the next), then HDR starts.
            static int64_t s_waitLogMs = -100000;
            if (!g_hdrStartFailed && nowMs() - s_waitLogMs > 5000)
            {
                s_waitLogMs = nowMs();
                std::fprintf(stderr, "[hdr] waiting for the window to leave exclusive fullscreen before starting\n");
            }
        }
        else
        {
            std::fprintf(stderr, "[hdr] starting on a %dx%d window (%s)\n", w, h,
                         IsWindowState(FLAG_WINDOW_UNDECORATED) ? "borderless" : "windowed");
            if (!mokhdr::activate(GetWindowHandle(), w, h))
            {
                g_hdrRetryAfterMs = nowMs() + 2000;
                g_hdrReason.store(mokhdr::lastReason());
                g_hdrStartFailed = true;
                std::fprintf(stderr, "[hdr] start failed (reason %d): SDR picture; retried in 2 s while the window is not "
                                     "exclusive fullscreen\n",
                             mokhdr::lastReason());
            }
            else
                g_hdrStartFailed = false;
        }
    }
    else if (!canHdr && mokhdr::active())
    {
        if (!want)
            std::fprintf(stderr, "[hdr] switching off: the HDR setting is OFF\n");
        else
            std::fprintf(stderr, "[hdr] switching off: HDR is not available on this monitor now (reason %d)\n",
                         g_hdrReason.load());
        mokhdr::deactivate();
    }
    if (mokhdr::active() && (mokhdr::width() != w || mokhdr::height() != h))
        mokhdr::resize(w, h);
    if (mokhdr::active() != g_hdrWasActive)
    {
        g_hdrWasActive = mokhdr::active();
        g_generation.fetch_add(1); // presenterApply: GL vsync and window mode follow HDR
    }
    if (!mokhdr::active())
        return;

    if (!IsRenderTextureValid(g_hdrComposite) || g_hdrComposite.texture.width != w || g_hdrComposite.texture.height != h)
    {
        if (IsRenderTextureValid(g_hdrComposite))
            UnloadRenderTexture(g_hdrComposite);
        g_hdrComposite = LoadRenderTexture(w, h);
        SetTextureFilter(g_hdrComposite.texture, TEXTURE_FILTER_POINT);
    }
    if (!g_hdrShaderTried)
    {
        g_hdrShaderTried = true;
        g_hdrShader = LoadShaderFromMemory(nullptr, kHdrFs);
        g_hdrShaderOk = IsShaderValid(g_hdrShader) && g_hdrShader.id != rlGetShaderIdDefault();
        g_hdrLocPaper = GetShaderLocation(g_hdrShader, "paperScale");
        g_hdrLocPeak = GetShaderLocation(g_hdrShader, "peakRatio");
        g_hdrLocKnee = GetShaderLocation(g_hdrShader, "knee");
        g_hdrLocSrgb = GetShaderLocation(g_hdrShader, "srgb");
        std::fprintf(stderr, "[hdr] mapping shader %s\n", g_hdrShaderOk ? "ready" : "FAILED");
    }
    BeginTextureMode(g_hdrComposite);
    g_hdrCompositeBound = true;
}

void hdrFrameEnd(bool vsync)
{
    if (!g_hdrCompositeBound)
        return;
    g_hdrCompositeBound = false;
    EndTextureMode();
    const int w = g_hdrComposite.texture.width, h = g_hdrComposite.texture.height;
    const unsigned tex = mokhdr::lockTarget();
    if (tex == 0 || !g_hdrShaderOk)
    {
        // HDR cannot present: turn it off (retried in 2 s) and show the SDR composite on the GL window.
        mokhdr::deactivate();
        g_hdrRetryAfterMs = nowMs() + 2000;
        g_hdrReason.store(mokhdr::kReasonPresentFailed);
        DrawTexturePro(g_hdrComposite.texture, Rectangle{0, 0, static_cast<float>(w), -static_cast<float>(h)},
                       Rectangle{0, 0, static_cast<float>(w), static_cast<float>(h)}, Vector2{0, 0}, 0.0f, WHITE);
        return;
    }
    if (g_hdrFbo == 0 || g_hdrFboTex != tex || g_hdrFboGen != mokhdr::targetGeneration())
    {
        g_hdrFboGen = mokhdr::targetGeneration();
        if (g_hdrFbo)
            rlUnloadFramebuffer(g_hdrFbo);
        g_hdrFbo = rlLoadFramebuffer();
        rlFramebufferAttach(g_hdrFbo, tex, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
        if (!rlFramebufferComplete(g_hdrFbo))
            std::fprintf(stderr, "[hdr] the shared texture cannot be drawn into from OpenGL\n");
        g_hdrFboTex = tex;
    }
    RenderTexture2D target{};
    target.id = g_hdrFbo;
    target.texture.id = tex;
    target.texture.width = w;
    target.texture.height = h;
    target.texture.mipmaps = 1;
    target.texture.format = PIXELFORMAT_UNCOMPRESSED_R16G16B16A16;

    float paper, peakRatio, srgb;
    hdrLevels(paper, peakRatio, srgb);
    const float paperScale = paper / 80.0f;
    const float knee = 0.55f;

    BeginTextureMode(target);
    BeginShaderMode(g_hdrShader);
    SetShaderValue(g_hdrShader, g_hdrLocPaper, &paperScale, SHADER_UNIFORM_FLOAT);
    SetShaderValue(g_hdrShader, g_hdrLocPeak, &peakRatio, SHADER_UNIFORM_FLOAT);
    SetShaderValue(g_hdrShader, g_hdrLocKnee, &knee, SHADER_UNIFORM_FLOAT);
    SetShaderValue(g_hdrShader, g_hdrLocSrgb, &srgb, SHADER_UNIFORM_FLOAT);
    // Positive source height: the image top lands in row 0 of the Direct3D texture.
    DrawTexturePro(g_hdrComposite.texture, Rectangle{0, 0, static_cast<float>(w), static_cast<float>(h)},
                   Rectangle{0, 0, static_cast<float>(w), static_cast<float>(h)}, Vector2{0, 0}, 0.0f, WHITE);
    EndShaderMode();
    EndTextureMode();
    // The SDR picture on the OpenGL window too, under the HDR child window: if the driver ever shows the
    // OpenGL surface instead of the composed HDR window, the player sees a picture, not black.
    DrawTexturePro(g_hdrComposite.texture, Rectangle{0, 0, static_cast<float>(w), -static_cast<float>(h)},
                   Rectangle{0, 0, static_cast<float>(w), static_cast<float>(h)}, Vector2{0, 0}, 0.0f, WHITE);

    static const char *s_shot = std::getenv("PS2X_SHOT_FILE");
    std::string dump;
    if (s_shot)
    {
        static uint32_t poll = 0;
        if ((++poll % 15u) == 0u)
        {
            std::error_code ec;
            const std::string req = std::string(s_shot) + ".hdr.req";
            if (std::filesystem::exists(req, ec))
            {
                dump = std::string(s_shot) + ".hdr";
                std::filesystem::remove(req, ec);
            }
        }
    }
    mokhdr::unlockAndPresent(vsync, dump.empty() ? nullptr : dump.c_str());
}

bool hdrActive() { return mokhdr::active(); }

// ---------------------------------------------------------------------------------------------
// FPS counter (fps_counter; numbers: mok_fps_counter.h). The text is drawn into a small picture
// only when it changes; each renderer keeps it as a texture and draws one rectangle per frame.
// ---------------------------------------------------------------------------------------------
namespace
{
    mokfps::FlipRing g_flips;
}
uint64_t mokpc::fpsFlipCount() { return g_flips.count(); }
namespace
{
    int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // The panel in raylib's own 10 pixel font, scaled by whole pixels.
    void renderFpsPanel(const std::string *lines, int count, int mode, int scale, uint8_t level, std::vector<uint8_t> &rgba, int &width,
                        int &height)
    {
        constexpr int kFont = 10, kPad = 4, kLineGap = 2;
        // As wide as the widest numbers, so the panel keeps its size.
        static const char *kWidest[mokfps::kMaxLines] = {"888 FPS", "888.8 MS", "888 VBLANK/S", "SPEED 888%"};
        int textW = 0;
        for (int i = 0; i < (mode == 1 ? 1 : mokfps::kMaxLines); ++i)
            textW = std::max(textW, MeasureText(kWidest[i], kFont));
        const int w = textW + 2 * kPad, h = count * kFont + (count - 1) * kLineGap + 2 * kPad;
        Image img = GenImageColor(w, h, Color{12, 12, 12, 255});
        for (int i = 0; i < count; ++i)
            ImageDrawText(&img, lines[i].c_str(), w - kPad - MeasureText(lines[i].c_str(), kFont), kPad + i * (kFont + kLineGap), kFont,
                          Color{level, level, level, 255});
        width = w * scale;
        height = h * scale;
        rgba.resize(static_cast<size_t>(width) * height * 4u);
        const uint8_t *src = static_cast<const uint8_t *>(img.data);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                std::memcpy(&rgba[(static_cast<size_t>(y) * width + x) * 4u], src + (static_cast<size_t>(y / scale) * w + x / scale) * 4u, 4u);
        UnloadImage(img);
    }
}

void fpsNoteFlip(uint64_t tick) { g_flips.push(steadyNs(), tick); }

bool fpsInShots()
{
    static const bool on = [] { const char *e = std::getenv("PS2X_FPS_IN_SHOTS"); return e && e[0] == '1'; }();
    return on;
}

bool fpsPanel(const Rectangle &pic, float screenWidth, float screenHeight, uint64_t tick, bool hdr, FpsPanel &out)
{
    static mokfps::FpsMeter s_meter;
    static std::vector<uint8_t> s_rgba;
    static std::string s_lines[mokfps::kMaxLines];
    static int s_mode = 0, s_scale = 0, s_width = 0, s_height = 0;
    static bool s_hdr = false;
    static uint32_t s_version = 0;

    const int mode = g_fpsMode.load(std::memory_order_relaxed);
    // The visible part of the picture: widescreen may enlarge it a little past the window.
    const float left = std::max(0.0f, pic.x), top = std::max(0.0f, pic.y);
    const float right = std::min(screenWidth, pic.x + pic.width), bottom = std::min(screenHeight, pic.y + pic.height);
    if (mode == 0 || right <= left || bottom <= top)
    {
        s_mode = 0;
        return false;
    }
    if (s_mode == 0)
        s_meter.reset();
    const int scale = mokfps::textScale(bottom - top);
    const bool newLook = mode != s_mode || scale != s_scale || hdr != s_hdr;
    if (s_meter.update(g_flips, steadyNs(), tick) || newLook)
    {
        std::string lines[mokfps::kMaxLines];
        mokfps::Reading reading = s_meter.reading();
        if (const double shown = mokhfps::shownPerSecond(); shown > reading.fps + 1.0 && mokhfps::generating())
            reading.shown = shown; // real and generated pictures apart
        else if (shown > reading.fps + 1.0) // with the pictures in between
        {
            reading.fps = shown;
            reading.frameMs = 1000.0 / shown;
        }
        const int count = mokfps::formatLines(reading, mode, lines);
        if (newLook || !std::equal(lines, lines + count, s_lines))
        {
            std::copy(lines, lines + mokfps::kMaxLines, s_lines);
            s_mode = mode;
            s_scale = scale;
            s_hdr = hdr;
            // HDR lifts everything brighter than the knee (0.55 linear) towards the monitor's peak. Level 188 is
            // 0.5 linear with either curve, so the text stays at half of paper white.
            renderFpsPanel(lines, count, mode, scale, hdr ? 188 : 235, s_rgba, s_width, s_height);
            ++s_version;
        }
    }
    const int margin = 6 * scale;
    out.rgba = s_rgba.data();
    out.width = s_width;
    out.height = s_height;
    out.x = std::max(static_cast<int>(left), static_cast<int>(right) - margin - s_width);
    out.y = static_cast<int>(top) + margin;
    out.version = s_version;
    return true;
}

void fpsDrawGl(const Rectangle &pic, float screenWidth, float screenHeight, uint64_t tick)
{
    static Texture2D s_tex{};
    static uint32_t s_version = 0;
    FpsPanel p;
    if (!fpsPanel(pic, screenWidth, screenHeight, tick, g_hdrCompositeBound, p))
        return;
    if (s_tex.id == 0 || s_tex.width != p.width || s_tex.height != p.height)
    {
        if (s_tex.id != 0)
            UnloadTexture(s_tex);
        Image img{const_cast<uint8_t *>(p.rgba), p.width, p.height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        s_tex = LoadTextureFromImage(img);
        SetTextureFilter(s_tex, TEXTURE_FILTER_POINT);
    }
    else if (s_version != p.version)
        UpdateTexture(s_tex, p.rgba);
    s_version = p.version;
    DrawTexture(s_tex, p.x, p.y, WHITE);
}

bool shaderSelfCheck()
{
    const char *v = std::getenv("PS2X_GFX_SELFCHECK");
    if (!v || v[0] != '1')
        return false;
    loadPass(g_casPass, kCasFs, "sharpening");
    loadPass(g_bicubicPass, kBicubicFs, "bicubic upscaling");
    loadPass(g_downPass, kDownFs, "supersampling downsample");
    loadSmaa();
    Shader hdr = LoadShaderFromMemory(nullptr, kHdrFs);
    const bool hdrOk = IsShaderValid(hdr) && hdr.id != rlGetShaderIdDefault();
    std::fprintf(stderr, "[graphics] HDR mapping shader %s\n", hdrOk ? "ready" : "FAILED");
    const bool all = g_casPass.ok && g_bicubicPass.ok && g_downPass.ok && g_smaa.ok && hdrOk;
    std::fprintf(stderr, "[graphics] self-check: %s\n", all ? "all shaders compiled" : "SOME SHADERS FAILED");
    std::fflush(stderr);
    return true;
}
bool vsyncSetting() { return getValue(kVsync) != 0; }

void presenterApply(Texture &frameTexture)
{
    static uint32_t applied = 0;
    static int curMode = -1, curRes = -1, curMon = -1, curVsync = -1, curFilter = -1;
    g_monitorCount.store(std::max(1, GetMonitorCount()));
    {
        const bool active = mokpad::gameInFront();
        std::lock_guard<std::mutex> lock(g_mutex);
        mokvol::g_wanted.store(mokvol::target(g_values[kAudioMaster], g_values[kAudioMovies], moviePlaying(), !g_values[kAudioBackground], active));
    }
    {
        // Checked every frame, not only when a setting changes: HDR can come on after the settings were
        // applied, and then OpenGL must stop waiting for vblank too (the HDR swap chain already does),
        // otherwise every frame waits twice and the picture runs at half the refresh rate.
        int vsync;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            vsync = g_values[kVsync];
        }
        if (mokhdr::active())
            vsync = 0;
        if (vsync != curVsync)
        {
            if (vsync)
                SetWindowState(FLAG_VSYNC_HINT);
            else
                ClearWindowState(FLAG_VSYNC_HINT);
            curVsync = vsync;
        }
    }
    // Borderless with HDR is a different window (see below): redo the mode when the HDR window is wanted
    // or no longer wanted. Checked every frame: Windows HDR can come on, or a start can fail, without any
    // setting changing.
    static bool s_hdrWindow = false;
    static bool s_hdrDetected = false;
    if (!s_hdrDetected)
    {
        // Know about Windows HDR before the first window mode is made: a game started with HDR on and
        // FULLSCREEN then opens straight in the HDR window instead of flipping out of exclusive mode.
        s_hdrDetected = true;
        hdrDetectNow();
    }
    const bool hdrWindow = hdrWindowWanted();
    bool hdrWindowChanged = false;
    if (hdrWindow != s_hdrWindow)
    {
        s_hdrWindow = hdrWindow;
        hdrWindowChanged = true;
        curMode = -1;
        std::fprintf(stderr, "[pcsettings] display: HDR window %s (vulkan %d, hdr setting %d, hdr running %d, reason %d, start failed %d)\n",
                     hdrWindow ? "wanted" : "not wanted", mokvkgame::requested() ? 1 : 0, hdrSetting(), mokhdr::active() ? 1 : 0, g_hdrReason.load(),
                     g_hdrStartFailed ? 1 : 0);
    }
    const uint32_t gen = g_generation.load();
    if (gen == applied && !hdrWindowChanged)
        return;
    applied = gen;

    int mode, res, mon, vsync, filter;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        mode = g_values[kWindowMode];
        res = g_values[kResolution];
        mon = g_values[kMonitor];
        vsync = g_values[kVsync];
        filter = g_values[kFilter];
    }
    mon = std::clamp(mon, 0, g_monitorCount.load() - 1);

    (void)frameTexture; // its filter is set per frame by presentFrame
    curFilter = filter;
    // With HDR on (or about to start), the DXGI swap chain does the vsync and FULLSCREEN becomes the
    // borderless HDR window: the HDR child swap chain is only shown in a window Windows composes, and an
    // exclusive GL mode change under it is not supported. The saved setting stays FULLSCREEN.
    const int configuredMode = mode;
    if (hdrWindow && mode == 2)
        mode = 1;
    (void)vsync; // applied above, every frame
    if (mode == curMode && res == curRes && mon == curMon)
        return;

    if (IsWindowFullscreen())
        ToggleFullscreen();
    if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
        ToggleBorderlessWindowed();
    if (IsWindowState(FLAG_WINDOW_UNDECORATED))
        ClearWindowState(FLAG_WINDOW_UNDECORATED);

    const Vector2 mp = GetMonitorPosition(mon);
    const int mw = GetMonitorWidth(mon);
    const int mh = GetMonitorHeight(mon);
    int w = kResolutions[std::clamp(res, 0, kResolutionCount - 1)].w;
    int h = kResolutions[std::clamp(res, 0, kResolutionCount - 1)].h;
    if (mode == 2 && mw > 0 && mh > 0 && (w > mw || h > mh))
    {
        w = mw;
        h = mh;
    }
    if (mode == 0 && mw > 0 && mh > 0)
    {
        // A window never larger than the monitor's usable area.
        const float fit = std::min({1.0f, (mw * 0.95f) / w, (mh * 0.9f) / h});
        w = static_cast<int>(w * fit);
        h = static_cast<int>(h * fit);
    }
    SetWindowSize(w, h);
    SetWindowPosition(static_cast<int>(mp.x) + (mw - w) / 2, static_cast<int>(mp.y) + std::max(0, (mh - h) / 2));
    if (mode == 1 && hdrWindow)
    {
        // HDR: a borderless window that is not topmost and one pixel taller than the monitor. A topmost
        // window exactly covering the monitor is shown by the driver straight from the OpenGL surface
        // (bypassing Windows' composition), which hides the HDR picture in its child window: black screen.
        SetWindowState(FLAG_WINDOW_UNDECORATED);
        static const bool s_exact = std::getenv("PS2X_WINDOW_EXACT") != nullptr; // tests: may Windows show it without composing?
        SetWindowSize(mw, s_exact ? mh : mh + 1);
        SetWindowPosition(static_cast<int>(mp.x), static_cast<int>(mp.y));
    }
    else if (mode == 1)
        ToggleBorderlessWindowed();
    else if (mode == 2)
        ToggleFullscreen();
    std::fprintf(stderr, "[pcsettings] display: %s %dx%d monitor %d vsync %s filter %s%s\n",
                 windowModeText(mode).c_str(), mode == 1 ? mw : w, mode == 1 ? (hdrWindow ? mh + 1 : mh) : h, mon + 1,
                 vsync ? "on" : "off", filter == 0 ? "smooth" : "sharp",
                 !hdrWindow                  ? ""
                 : configuredMode == 2       ? " (HDR window: FULLSCREEN setting shown borderless, not topmost, 1 px taller)"
                 : mode == 1                 ? " (HDR window: not topmost, 1 px taller)"
                                             : " (HDR window)");
    curMode = mode;
    curRes = res;
    curMon = mon;
}

// How much narrower the 2D overlay is drawn than the picture: 1 fills its width.
static float overlaySqueeze()
{
    return (getValue(kHudShape) ? 4.0f / 3.0f : 16.0f / 9.0f) / ultraAspect();
}

Rectangle presentRect(float screenWidth, float screenHeight)
{
    if (screenWidth > 0.0f && screenHeight > 0.0f)
        g_screenAspect.store(screenWidth / screenHeight);
    const bool movie = moviePlaying();
    // Widescreen shows a 16:9 picture fitted to the window, as PCSX2 does with AspectRatio=16:9: a
    // 16:9 screen or fullscreen is filled completely; nearly-16:9 windows are filled too (see below),
    // never by stretching (the camera always uses the 16:9 value, see cameraAspectFactor).
    const bool wide = g_widescreen.load() && (!movie || getValue(kMovies) == 0);
    // Ultrawide (experimental): the picture takes the window's shape and the 2D overlay is kept at
    // its 16:9 proportions in the middle, or 4:3 with display.hud=1.
    const float aspect = wide ? ultraAspect() : 4.0f / 3.0f;
    mokhud::setSqueeze(wide ? overlaySqueeze() : 1.0f);
    float w = screenWidth;
    float h = w / aspect;
    if (h > screenHeight)
    {
        h = screenHeight;
        w = h * aspect;
    }
    // No bars in widescreen: a window that is nearly 16:9 (a maximised window loses its title bar
    // and the taskbar: 2560x1369, 1920x1009, 3840x2066) is filled by enlarging the 16:9 picture
    // until it covers the window and trimming the small overflow, instead of fitting it with black
    // side bars. Nothing is stretched and the camera keeps the PCSX2 16:9 value; at most
    // kMaxFillTrim of the picture (top and bottom, or both sides) is cut: 2560x1369 loses about 11 of
    // the 448 lines at each of top and bottom. Very different shapes keep the fitted picture (ULTRAWIDE fills
    // wide windows; 4:3 mode keeps its bars). PS2X_PRESENT_FIT=1 restores the fitted picture.
    static const bool fitOnly = [] { const char *e = std::getenv("PS2X_PRESENT_FIT"); return e && e[0] == '1'; }();
    constexpr float kMaxFillTrim = 0.08f;
    if (wide && !fitOnly && screenWidth > 0.0f && screenHeight > 0.0f && w > 0.0f && h > 0.0f)
    {
        const float cover = std::max(screenWidth / w, screenHeight / h); // >= 1
        if (cover > 1.0f && 1.0f - 1.0f / cover <= kMaxFillTrim)
        {
            w *= cover;
            h *= cover;
        }
    }
    return Rectangle{(screenWidth - w) * 0.5f, (screenHeight - h) * 0.5f, w, h};
}

void presenterInput(const Rectangle &pic)
{
    static Vector2 last{0.0f, 0.0f};
    static bool haveLast = false;
    mokctl::windowFrame();
    if (pic.width <= 0 || pic.height <= 0)
        return;
    const Vector2 m = GetMousePosition();
    const Vector2 wp = GetWindowPosition();
    const Vector2 onScreen{m.x + wp.x, m.y + wp.y};
    // The game's text coordinates: 640 x 448 with the origin in the middle of the picture.
    const float squeeze = g_widescreen.load() ? overlaySqueeze() : 1.0f;
    const float tx = ((m.x - pic.x) / pic.width * 640.0f - 320.0f) / squeeze;
    const float ty = (m.y - pic.y) / pic.height * 448.0f - 224.0f;
    g_mouseX.store(tx);
    g_mouseY.store(ty);
    const float travel = std::fabs(onScreen.x - last.x) + std::fabs(onScreen.y - last.y);
    if (haveLast)
        mokctl::noteMouse(travel, IsMouseButtonPressed(MOUSE_BUTTON_LEFT) || IsMouseButtonPressed(MOUSE_BUTTON_RIGHT));
    if (travel > 0.5f)
    {
        last = onScreen;
        if (haveLast)
            g_mouseMoves.fetch_add(1);
        haveLast = true;
    }
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
        g_clicksL.fetch_add(1);
    if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT))
        g_clicksR.fetch_add(1);
}

void requestQuit()
{
    if (g_quitRequest.ask())
        std::fprintf(stderr, "[pcsettings] closing the game\n");
}

bool quitNow()
{
    if (!g_quitRequest.asked())
        return false;
    const bool busy = ps2_stubs::memoryCardWriteBusy();
    static bool said = false; // window thread only
    if (busy && !said)
        std::fprintf(stderr, "[pcsettings] a memory card write is running, closing after it\n");
    said = busy;
    return g_quitRequest.closeNow(busy);
}

// For crash reports (ps2_runtime.cpp): plain reads, no lock, no memory taken.
void crashSettings(char *out, size_t size)
{
    static const char *const kModes[] = {"window", "borderless fullscreen", "fullscreen"};
    const int *v = g_values;
    std::snprintf(out, size, "On screen: %s%s\nPicture: %s, %s, rendering %s, %s, anti-aliasing %s, automatic resolution %s, vsync %s, HDR %s\n",
                  moviePlaying() ? "a movie" : "the game", !g_menu.open ? "" : g_menu.context ? ", PC settings open in the pause menu" : ", PC settings open on the title screen",
                  kModes[std::clamp(v[kWindowMode], 0, 2)], kResolutions[std::clamp(v[kResolution], 0, kResolutionCount - 1)].text,
                  renderResText(v[kGfxRenderRes]), frameRateText(v[kGfxFrameRate]), aaText(v[kGfxAA]), v[kGfxAutoRes] ? "on" : "off",
                  v[kVsync] ? "on" : "off", v[kGfxHdr] ? "on" : "off");
}
} // namespace mokpc
