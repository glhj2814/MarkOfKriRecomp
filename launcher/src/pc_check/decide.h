#pragma once
// Which renderer suits this PC. A pure function: no Windows, no graphics calls (tests: launcher/tests/pc_check_decide.cpp).
//
// The requirements repeat what the game itself asks for. Where they come from (ps2xRuntime/src/lib):
//   Vulkan       vk/vk_shared_device.cpp  lacks(), build()
//   Direct3D 11  gs/gs_gpu_raster.cpp     GSGpuRaster::Create()
// Change both sides together.
#include "pc_facts.h"

namespace mokpc_check
{
    constexpr uint32_t kWindowsBuild = 18362; // installer/MarkOfKri.nsi

    struct Renderer
    {
        const char *id;    // stored in files and used as the build option. Never change one
        const char *label;
        bool inThisVersion = true;
        bool alwaysBuilt = false; // the fallback in every build; not a choice of its own
        bool usable = false;
        std::string reason;       // why it cannot run, or what it runs on
        std::string gpu;
        bool lowEnd = false;      // the game hides its heaviest settings
    };

    struct Decision
    {
        std::vector<Renderer> renderers; // vulkan, d3d11, d3d12, cpu
        std::string recommended;         // an id
        std::string reason;
        std::vector<std::string> notes;
        bool frameGeneration = false, rayTracing = false, above60 = false; // possible with the recommended one
        const Renderer *find(const std::string &id) const;
    };

    // The GPU each renderer would take; -1 = none.
    int vulkanChoice(const Facts &f, std::string &why);
    int d3d11Choice(const Facts &f);

    Decision decide(const Facts &f);
}
