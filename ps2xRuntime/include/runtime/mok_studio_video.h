#pragma once
// The disc holds a short 989 Studios video (MOVIES\STUDIO.PSS) that the game never plays: at the start it shows still pictures and
// then the opening movie (GameShell::Run), and its own movie list names the file without its ending. This port plays it first, so
// that it does not cut into the music of the still pictures. The game's ShowIntroMovie does the work: it plays list entry 0x19, whose file name is exactly as long,
// so for that one call the name is changed in memory and put back afterwards. Start skips it like the opening movie, and without
// the file the game goes on at once.
#include "runtime/mok_loading.h"

namespace mokstudio
{
    constexpr uint32_t kFirstScreen = 0x2D8730u;    // GameShell::ShowSCEAScreen
    constexpr uint32_t kShowIntroMovie = 0x2DCAE0u; // GameShell::ShowIntroMovie
    constexpr uint32_t kIntroName = 0x41EAB8u;
    constexpr char kIntro[] = "MOVIES2\\INTRO.PSS", kStudio[] = "MOVIES\\STUDIO.PSS";
    static_assert(sizeof kIntro == sizeof kStudio);

    inline bool rename(uint8_t *rdram, const char *from, const char *to)
    {
        if (std::memcmp(rdram + kIntroName, from, sizeof kIntro) != 0)
            return false;
        std::memcpy(rdram + kIntroName, to, sizeof kIntro);
        return true;
    }

    // The hook of ShowSCEAScreen, without the original's call: true when the first still picture may be shown now.
    inline bool pictureMayShow(mokload::RunFirst &video, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!video.resumed(ctx))
        {
            if (!rename(rdram, kIntro, kStudio)) // another version of the game
                return true;
            if (!video.start(rdram, ctx, runtime, kFirstScreen, kShowIntroMovie, GPR_U32(ctx, 4)))
                return false;
        }
        rename(rdram, kStudio, kIntro);
        return true;
    }
}
