#pragma once
// Some levels (village2, village3, island2, the exams) load behind a slide show. The game reads the picture that opens the
// level into its one temporary buffer and only then waits for the slide show, whose next slide goes through the same buffer.
// From a DVD the slides were over long before that; from a PC's disc they are not, the opening picture is overwritten and the
// game stops with an error about the picture's format. So the game's own wait is done first; the one it does afterwards returns at once.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include <cstdint>
#include <cstring>
#include <vector>

namespace mokload
{
    constexpr uint32_t kOpeningPicture = 0x2B2AF8u; // LevelManager::initInitialImage
    constexpr uint32_t kWaitUntilFinished = 0x2E6080u; // engLoadIndicator::WaitUntilFinished

    inline bool slideShowRunning(const uint8_t *rdram, uint32_t gp)
    {
        const auto word = [rdram](uint32_t a) {
            uint32_t v;
            std::memcpy(&v, rdram + (a & 0x1FFFFFCu), 4);
            return v;
        };
        const uint32_t indicator = word(gp - 0x28A4u);
        return indicator && word(indicator + 0x10u) && (word(indicator + 0x20u) & 0xFFu) == 2u; // on, and of the slide show kind
    }

    // For the hook of the guest function at `self`: runs the guest function `first` with one argument, then lets `self` go on with
    // its own registers. `first` returns to `self`, so the scheduler may switch threads inside it as in any other call.
    class RunFirst
    {
    public:
        // The hook asks this on every entry. True: `first` is over and this entry is the call that was held back.
        bool resumed(R5900Context *ctx)
        {
            for (size_t i = m_held.size(); i-- > 0u;)
                if (m_held[i].sp == GPR_U32(ctx, 29) && GPR_U32(ctx, 31) == m_held[i].self)
                {
                    ctx->r[4] = m_held[i].a0;
                    ctx->r[31] = m_held[i].ra;
                    m_held.erase(m_held.begin() + static_cast<std::ptrdiff_t>(i));
                    return true;
                }
            return false;
        }

        // True: `first` has already returned, go on with the original. False: leave the hook, the guest comes back to `self`.
        bool start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t self, uint32_t first, uint32_t argument)
        {
            if (!runtime->hasFunction(first) || !runtime->hasFunction(self))
                return true;
            const uint32_t sp = GPR_U32(ctx, 29);
            for (size_t i = m_held.size(); i-- > 0u;) // a call that never came back (its thread was ended)
                if (m_held[i].sp == sp)
                    m_held.erase(m_held.begin() + static_cast<std::ptrdiff_t>(i));
            m_held.push_back({ctx->r[4], ctx->r[31], sp, self});
            SET_GPR_U32(ctx, 4, argument);
            SET_GPR_U32(ctx, 31, self);
            ctx->pc = first;
            runtime->lookupFunction(first)(rdram, ctx, runtime);
            return ctx->pc == self && resumed(ctx);
        }

    private:
        struct Held
        {
            __m128i a0, ra;
            uint32_t sp, self;
        };
        std::vector<Held> m_held; // only the thread that runs game code uses this
    };

    inline uint32_t indicatorOf(const uint8_t *rdram, uint32_t gp)
    {
        uint32_t v;
        std::memcpy(&v, rdram + ((gp - 0x28A4u) & 0x1FFFFFCu), 4);
        return v;
    }

    // The hook of initInitialImage, without the original's call: true when that may run now.
    inline bool openingPictureMayLoad(RunFirst &wait, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (wait.resumed(ctx))
            return true;
        const uint32_t gp = GPR_U32(ctx, 28);
        if (!slideShowRunning(rdram, gp))
            return true;
        return wait.start(rdram, ctx, runtime, kOpeningPicture, kWaitUntilFinished, indicatorOf(rdram, gp));
    }
}
