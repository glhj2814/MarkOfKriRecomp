#pragma once
#include <algorithm>
#include <cstdint>

// When the automatic resolution may go a step up again. Every change is seen for a moment, so a step that did not hold
// is tried later each time, and never before what it will cost has been reckoned.
namespace mokauto
{
    // GPU ms per vblank of the extra pictures (mok_high_fps.h) at another resolution. In levels the cost grows about in
    // line with the scale, not with its square: much of it is per triangle.
    inline float costAt(float ms, uint32_t at, uint32_t to)
    {
        return at == 0u ? 0.0f : ms * static_cast<float>(to) / static_cast<float>(at);
    }

    struct StepUp
    {
        // Seconds with room, in a row, before a step up. With extra pictures the picture stays calm for longer.
        static constexpr double kNeed = 10.0, kNeedShared = 30.0, kMostNeed = 300.0;
        static constexpr double kHeld = 60.0; // a step up that lasted this long was right
        double need = 0.0, room = 0.0, sinceUp = 1.0e6;

        void wentDown()
        {
            if (sinceUp < kHeld)
                need = std::min(std::max(need, kNeed) * 2.0, kMostNeed);
            else
                need = 0.0; // only this place was too much
            room = 0.0;
        }
        // Once per measurement, `seconds` after the one before. True: go up now.
        bool update(double seconds, bool hasRoom, bool shared)
        {
            sinceUp += seconds;
            room = hasRoom ? room + seconds : 0.0;
            need = std::max(need, shared ? kNeedShared : kNeed);
            if (room < need)
                return false;
            room = sinceUp = 0.0;
            return true;
        }
    };
}
