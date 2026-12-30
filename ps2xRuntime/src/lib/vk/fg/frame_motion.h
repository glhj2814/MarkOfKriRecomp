#pragma once
// What frame generation knows about the way from one game picture to the next. No Vulkan types: made by the worker of
// mok_high_fps.cpp (mok_frame_gen.h), used by the presenter.
#include <cstdint>
#include <vector>

namespace mokvk
{
    struct MotionVertex
    {
        float x, y, w, depth; // now: picture pixels, distance, and place in the depth order (0 farthest, 1 nearest)
        float bx, by, bw;     // the same corner one picture before
    };
    struct HudVertex
    {
        float x, y;
        float always; // 1: always the newest real picture; 0: only where the two real pictures agree
    };
    struct FrameMotion
    {
        bool usable = false; // false: a cut, a menu, a film: nothing may be generated
        float width = 512.0f, height = 448.0f; // of the picture in its own pixels
        std::vector<MotionVertex> world; // triangles
        std::vector<HudVertex> hud;      // triangles
    };
}
