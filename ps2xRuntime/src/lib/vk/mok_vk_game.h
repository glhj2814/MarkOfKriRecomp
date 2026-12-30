#pragma once
// The game's side of the Vulkan presenter: picks it (renderer=vulkan), starts it, feeds it one frame per pass of the
// window loop and falls back to OpenGL when anything fails. Window thread only. No Vulkan or Windows headers here.
//
// Life cycle: requested() is true from start-up while Vulkan is chosen and has not failed. The presenter itself starts
// once the GS renderer exists (its GPU must match); until then OpenGL shows the PS2-resolution picture. While
// requested() is true mok_hires_present.cpp must not take slots from the shared ring: only one presenter may.
#include <cstdint>

namespace mokvkgame
{
#if defined(MOK_ENABLE_VULKAN)
    bool requested(); // Vulkan owns (or is about to own) the window and the shared picture ring
    bool active();    // Vulkan draws the window

    // Starts the presenter when it is due. Returns active().
    bool update();

    // One frame: the picture, the screenshot request, pacing and input polling (replaces BeginDrawing..EndDrawing).
    // native: RGBA8 pixels of texWidth x texHeight with the PS2 picture in the top-left width x height.
    // nativeOnly: the latched frame is blank, do not look for a high-resolution picture.
    // tick: vblanks so far (FPS counter).
    // Returns false when Vulkan failed and has been shut down: draw with OpenGL from now on.
    bool frame(const uint8_t *native, uint32_t texWidth, uint32_t texHeight, uint32_t width, uint32_t height, bool nativeOnly, uint64_t tick);

    // Saves the pipeline cache and hands every shared slot back. Safe to call when not running.
    void shutdown();
#else
    inline bool requested() { return false; }
    inline bool active() { return false; }
    inline bool update() { return false; }
    inline bool frame(const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, bool, uint64_t) { return false; }
    inline void shutdown() {}
#endif
}
