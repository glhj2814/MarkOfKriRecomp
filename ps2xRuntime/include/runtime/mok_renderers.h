#pragma once

// The renderers a build can have, and which one is used when the wanted one is not in it. The only list of them:
//   CMakeLists.txt  MOK_RENDERERS names them by id (the processor renderer is in every build)
//   the game        mok_pc_settings.cpp, gs/gs_vk_raster.cpp
//   the launcher    includes this file; the installer asks it ("MarkOfKriLauncher.exe --list-renderers <file>")
//
// pc_settings.ini has renderer=<word>. A word that is not in the build stays in the file and counts again when that renderer
// is added. ps2EntryRunner.renderers beside the exe says what is in it: ids with commas, or "cpu". Without it: Vulkan and
// Direct3D 11, as in every build from before the choice.
// Standard library only: the launcher is a program of its own.

#include <cctype>
#include <cstring>
#include <string>

namespace mokrenderer
{
    struct Info
    {
        const char *id;    // build option, installer, ps2EntryRunner.renderers. Never change one
        const char *word;  // in pc_settings.ini
        const char *label;
        bool here;         // false: named in the setup as not available in this version
    };
    enum Id : int
    {
        kProcessor = -1, // PS2 resolution; what is left when no other renderer is there or starts
        kVulkan,
        kD3D11, // draws with Direct3D 11, shows with OpenGL; hence its word
        kD3D12,
        kCount
    };
    inline constexpr Info kRenderers[kCount] = {
        {"vulkan", "vulkan", "Vulkan", true},
        {"d3d11", "opengl", "Direct3D 11", true},
        {"d3d12", "d3d12", "DirectX 12", false},
    };
    constexpr unsigned bit(int id) { return id < 0 ? 0u : 1u << id; }
    inline constexpr unsigned kBoth = bit(kVulkan) | bit(kD3D11); // builds from before the choice

    // An id or a word of the ini file, in any case and with blanks around it; kProcessor when it is neither.
    inline int find(const std::string &text)
    {
        std::string t;
        for (const char c : text)
            if (!std::isspace(static_cast<unsigned char>(c)))
                t.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        for (int i = 0; i < kCount; ++i)
            if (t == kRenderers[i].id || t == kRenderers[i].word)
                return i;
        return kProcessor;
    }

    // Used where the file names none: Direct3D 11 where it is built, as always.
    constexpr int defaultOf(unsigned built)
    {
        if (built & bit(kD3D11))
            return kD3D11;
        for (int i = 0; i < kCount; ++i)
            if (built & bit(i))
                return i;
        return kProcessor;
    }
    // The renderer to use. wanted: from find().
    constexpr int effective(int wanted, unsigned built) { return (built & bit(wanted)) ? wanted : defaultOf(built); }

    inline const char *wordOf(int id) { return id < 0 ? kRenderers[kD3D11].word : kRenderers[id].word; }
    inline const char *labelOf(int id) { return id < 0 ? "Processor only" : kRenderers[id].label; }

    // "vulkan,d3d11", or "cpu" for none
    inline std::string listOf(unsigned built)
    {
        std::string s;
        for (int i = 0; i < kCount; ++i)
            if (built & bit(i))
                s += (s.empty() ? "" : ",") + std::string(kRenderers[i].id);
        return s.empty() ? "cpu" : s;
    }
    // The other way; names it does not know are left out.
    inline unsigned setOf(const std::string &list)
    {
        unsigned set = 0u;
        for (size_t at = 0; at < list.size();)
        {
            const size_t comma = list.find(',', at), end = comma == std::string::npos ? list.size() : comma;
            set |= bit(find(list.substr(at, end - at)));
            at = end + 1;
        }
        return set;
    }
}

// What this build has. CMakeLists.txt sets the two definitions for the few files that ask, and MOK_RENDERER_D3D11 only
// (as 0) when Direct3D 11 is left out, so that other builds of these files stay as they are.
#if defined(MOK_ENABLE_VULKAN) && MOK_ENABLE_VULKAN
#define MOK_BUILT_VULKAN mokrenderer::bit(mokrenderer::kVulkan)
#else
#define MOK_BUILT_VULKAN 0u
#endif
#if !defined(_WIN32) || (defined(MOK_RENDERER_D3D11) && !MOK_RENDERER_D3D11)
#define MOK_BUILT_D3D11 0u
#else
#define MOK_BUILT_D3D11 mokrenderer::bit(mokrenderer::kD3D11)
#endif
#define MOK_BUILT_RENDERERS (MOK_BUILT_VULKAN | MOK_BUILT_D3D11)
