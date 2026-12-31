#pragma once
// The port's own volume, at the very end of the sound path: everything the game plays, movies too, comes out of the emulated SPU2
// as one stereo stream. The game's own music and sound volumes (its Options menu) work before that and stay as they are.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace mokvol
{
    constexpr int kSteps = 10; // the settings go from 0 (off) to 10 (as loud as the original)

    // Squared, so that the middle of the slider sounds like about half as loud.
    inline float gainOf(int step)
    {
        const float v = static_cast<float>(std::clamp(step, 0, kSteps)) / kSteps;
        return v * v;
    }

    inline float target(int master, int movies, bool moviePlaying, bool muteInBackground, bool windowActive)
    {
        if (muteInBackground && !windowActive)
            return 0.0f;
        return gainOf(master) * (moviePlaying ? gainOf(movies) : 1.0f);
    }

    // Moves to a new volume over about 20 ms at 48 kHz: no clicks.
    class Fader
    {
    public:
        void apply(int16_t *stereo, size_t frames, float wanted)
        {
            if (m_gain == 1.0f && wanted == 1.0f) // the original's loudness: not a bit of it changes
                return;
            constexpr float kStep = 1.0f / 960.0f;
            for (size_t i = 0; i < frames; ++i)
            {
                m_gain = wanted > m_gain ? std::min(wanted, m_gain + kStep) : std::max(wanted, m_gain - kStep);
                for (size_t c = 0; c < 2; ++c)
                    stereo[i * 2 + c] = static_cast<int16_t>(std::lround(stereo[i * 2 + c] * m_gain));
            }
        }

    private:
        float m_gain = 1.0f;
    };

    inline std::atomic<float> g_wanted{1.0f}; // set by the window's thread, read by the sound's
}
