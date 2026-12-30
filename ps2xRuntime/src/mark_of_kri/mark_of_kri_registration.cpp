// Start-up check for the Mark of Kri game code made by tools/byog/byog.py.
//
// The generated function table (register_functions_full.cpp) registers every game function and
// resume point by itself, so nothing is registered here.

#include "ps2_runtime.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace
{
    constexpr uint32_t kElfEntry = 0x00100008u;

    // Env-gated diagnostics: skip a drawing function to measure what it costs per frame.
    // Off unless the variable is set. A skipped function returns without touching registers.
    //   PS2X_NOOP_FOG=1        skip the fog texture update
    //   PS2X_NOOP_FOG=first    run it once, then skip it (keeps a real texture)
    //   PS2X_NOOP_FOGDRAW=1    skip drawing the fog
    //   PS2X_NOOP_STATUS=1     skip the status display and its developer console
    //   PS2X_NOOP_DEVCONS=1    skip the developer console only
    //   PS2X_NOOP_MENUDRAW=1   skip the menu
    struct Noop
    {
        uint32_t address;
        const char *env;
    };

    constexpr uint32_t kFogTexture = 0x0024BC50u;

    constexpr Noop kNoops[] = {
        {kFogTexture, "PS2X_NOOP_FOG"},
        {0x0024BE20u, "PS2X_NOOP_FOGDRAW"},
        {0x00352708u, "PS2X_NOOP_STATUS"},
        {0x00368680u, "PS2X_NOOP_DEVCONS"},
        {0x00162660u, "PS2X_NOOP_MENUDRAW"},
    };

    PS2Runtime::RecompiledFunction g_fogTexture = nullptr;

    void fogTextureOnce(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool done = false;
        if (!done)
        {
            done = true;
            g_fogTexture(rdram, ctx, runtime);
        }
    }

    void skipFunction(uint8_t *, R5900Context *, PS2Runtime *) {}

    void applyNoops(PS2Runtime &runtime)
    {
        for (const Noop &noop : kNoops)
        {
            const char *value = std::getenv(noop.env);
            if (value == nullptr || value[0] == '\0' || value[0] == '0')
                continue;

            if (noop.address == kFogTexture && std::strcmp(value, "first") == 0)
            {
                g_fogTexture = runtime.lookupFunction(kFogTexture);
                runtime.replaceFunction(kFogTexture, &fogTextureOnce);
            }
            else
            {
                runtime.replaceFunction(noop.address, &skipFunction);
            }
            std::cerr << "[mok-noop] " << noop.env << '=' << value << std::endl;
        }
    }
}

bool RegisterMarkOfKriFunctions(PS2Runtime &runtime)
{
    if (!runtime.hasFunction(kElfEntry))
    {
        std::cerr << "This ps2EntryRunner was built without the game code. "
                     "Run tools/byog/byog.py with your disc image and build again (see BUILDING.md)."
                  << std::endl;
        return false;
    }

    applyNoops(runtime);
    return true;
}
