#pragma once
// Ray tracing (experimental): soft shading where things meet (graphics.rt_occlusion), shadows (graphics.rt_shadows) and
// reflections in water (graphics.rt_reflections), each on or off by itself, ray traced against the solid triangles of the
// picture. Drawn by the Vulkan renderer only (src/lib/gs/gs_vk_rt.inl), into the higher-resolution picture only.

#include <atomic>
#include <cstdlib>

namespace gsrt
{
    enum Feature { kOcclusion = 1, kShadows = 2, kReflections = 4 }; // bits of the mode
    inline std::atomic<int> g_mode{0};
    inline std::atomic<float> g_viewX{1.0f}, g_viewY{1.0f};

    // What the Vulkan device said when it was made: kReady: ray queries are switched on; kNextStart: it can, but the option was
    // off then, so they come with the next start.
    enum Support { kUnknown = 0, kNone, kNextStart, kReady };
    inline std::atomic<int> g_support{kUnknown};

    // Any thread; mode: Feature bits (PS2X_RT=<bits> goes before it). Must be on before the renderer is made (it asks the device for ray queries then); off works at any time.
    inline void setMode(int mode) { g_mode.store(mode); }
    inline int mode()
    {
        static const int s_env = [] { const char *e = std::getenv("PS2X_RT"); return e && e[0] ? std::atoi(e) : -1; }();
        return s_env >= 0 ? s_env : g_mode.load(std::memory_order_relaxed);
    }
    inline bool enabled() { return mode() > 0; }
    // Whether the renderer gets ready for it at the start. PS2X_RT_PREPARE=1 (tests): also when the option is off then.
    inline bool prepare()
    {
        static const bool s_env = std::getenv("PS2X_RT_PREPARE") != nullptr;
        return s_env || enabled();
    }
    inline bool occlusion() { return (mode() & kOcclusion) != 0; }
    inline bool shadows() { return (mode() & kShadows) != 0; }
    inline bool reflections() { return (mode() & kReflections) != 0; }
    // The lens of the camera the game draws with: its focal lengths sideways and upwards, 1 = the PS2's usual 4:3 view (320 and 400 pixels).
    inline void setView(float x, float y)
    {
        g_viewX.store(x, std::memory_order_relaxed);
        g_viewY.store(y, std::memory_order_relaxed);
    }
}
