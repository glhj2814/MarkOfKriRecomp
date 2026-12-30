#include "decide.h"

namespace mokpc_check
{
    namespace
    {
        constexpr uint32_t kVulkan13 = (1u << 22) | (3u << 12);
        constexpr uint32_t kIntel = 0x8086u;
        constexpr uint64_t kLowEndBytes = 3ull << 30; // the game's own limit for "low end"

        std::string version(uint32_t v) { return std::to_string((v >> 22) & 0x7Fu) + "." + std::to_string((v >> 12) & 0x3FFu); }

        // As lacks() in vk_shared_device.cpp, in the same order.
        std::string lacks(const VulkanGpu &g)
        {
            if (g.api < kVulkan13)
                return "supports only Vulkan " + version(g.api) + "; 1.3 is needed. A newer graphics driver may bring it.";
            if (g.type == 4u)
                return "is a software driver, not a graphics card.";
            if (!g.float64 || !g.int64)
                return "has no 64-bit numbers in its shaders, which the exact PS2 drawing needs.";
            if (!g.sync2 || !g.dynamicRendering || !g.timeline)
                return "lacks Vulkan features the game needs. A newer graphics driver may bring them.";
            if (g.invocations < 256u || g.groupX < 16u || g.groupY < 16u || g.sharedMemory < 10240u || g.storageRange < (64u << 20))
                return "allows only compute shaders or buffers that are too small.";
            if (!g.pushDescriptor)
                return "lacks a Vulkan extension (push descriptors). A newer graphics driver may bring it.";
            return {};
        }

        void checkVulkan(const Facts &f, Renderer &r, const VulkanGpu *&gpu)
        {
            switch (f.vulkan)
            {
            case Probe::Missing: r.reason = "No Vulkan driver is installed. A newer graphics driver may bring it."; return;
            case Probe::Crashed: r.reason = "The Vulkan driver crashed while it was checked. Update the graphics driver."; return;
            case Probe::TimedOut: r.reason = "The Vulkan driver did not answer in time. Update the graphics driver."; return;
            case Probe::NotRun: r.reason = "Vulkan was not checked."; return;
            default: break;
            }
            if (f.vulkanLoader < kVulkan13)
            {
                r.reason = f.vulkanLoader ? "The installed Vulkan is version " + version(f.vulkanLoader) + "; 1.3 is needed. Update the graphics driver."
                                          : "Vulkan is installed but does not start. Update the graphics driver.";
                return;
            }
            if (!f.vulkanInstance || f.vulkan != Probe::Ok)
            {
                r.reason = "Vulkan is installed but does not start. Update the graphics driver.";
                return;
            }
            std::string why;
            const int i = vulkanChoice(f, why);
            if (i < 0)
            {
                r.reason = why.empty() ? "No graphics card with Vulkan was found." : why;
                return;
            }
            const VulkanGpu &g = f.gpus[static_cast<size_t>(i)];
            r.gpu = g.name;
            // One graphics queue is the window's. The two passes of the drawing need one each: another graphics queue or a
            // compute-only one, so a card with one graphics queue needs two compute-only ones.
            if (g.graphicsQueues == 0u)
                r.reason = g.name + " has no queue for both graphics and compute work.";
            else if (g.graphicsQueues + g.computeQueues < 3u)
                r.reason = g.name + " has too few queues for the game's drawing (" + std::to_string(g.graphicsQueues) + " graphics, " +
                           std::to_string(g.computeQueues) + " compute; 3 are needed).";
            else if (!f.vulkanSurface || !g.swapchain || !g.presents)
                r.reason = g.name + " cannot show pictures in a window with Vulkan.";
            else if (g.deviceTried && !g.deviceMade)
                r.reason = "The Vulkan driver of " + g.name + " refused to start with what the game needs. Update the graphics driver.";
            else
            {
                r.usable = true;
                r.reason = "Runs on " + g.name + ".";
                r.lowEnd = g.vendor == kIntel || g.type != 2u || g.localBytes < kLowEndBytes;
                gpu = &g;
            }
        }

        void checkD3d11(const Facts &f, Renderer &r)
        {
            if (f.d3d11 == Probe::Missing || f.dxgi == Probe::Missing)
            {
                r.reason = "Direct3D 11 is missing from this Windows.";
                return;
            }
            const int i = d3d11Choice(f);
            if (i < 0)
            {
                r.reason = f.dxgi == Probe::Ok ? "No graphics card was found, only Windows' software drawing." : "The graphics cards could not be listed.";
                return;
            }
            const Adapter &a = f.adapters[static_cast<size_t>(i)];
            r.gpu = a.name;
            if (!a.d3d11Tried) // the check ended before it came to this card
                r.reason = f.d3d11 == Probe::TimedOut  ? "The Direct3D driver did not answer in time. Update the graphics driver."
                           : f.d3d11 == Probe::Crashed ? "The Direct3D driver crashed while it was checked. Update the graphics driver."
                                                       : "Direct3D 11 could not be checked.";
            else if (!a.d3d11Device || a.d3d11Level < 0xb000u)
                r.reason = a.name + " or its driver has no Direct3D 11 (feature level 11_0).";
            else if (!a.doubles || !a.extendedDoubles)
                r.reason = a.name + " has no 64-bit division in its shaders, which the exact PS2 drawing needs.";
            else
            {
                r.usable = true;
                r.reason = "Runs on " + a.name + ".";
                r.lowEnd = a.vendor == kIntel || a.dedicatedBytes < kLowEndBytes;
            }
        }
    }

    const Renderer *Decision::find(const std::string &id) const
    {
        for (const Renderer &r : renderers)
            if (id == r.id)
                return &r;
        return nullptr;
    }

    // Discrete before others, then the most memory of its own; only cards that pass lacks().
    int vulkanChoice(const Facts &f, std::string &why)
    {
        int best = -1;
        for (size_t i = 0; i < f.gpus.size(); ++i)
        {
            const VulkanGpu &g = f.gpus[i];
            if (const std::string what = lacks(g); !what.empty())
            {
                if (why.empty() || g.type == 2u) // the reason of the better card
                    why = g.name + " " + what;
                continue;
            }
            if (best >= 0)
            {
                const VulkanGpu &b = f.gpus[static_cast<size_t>(best)];
                const bool gd = g.type == 2u, bd = b.type == 2u;
                if (bd > gd || (bd == gd && g.localBytes <= b.localBytes))
                    continue;
            }
            best = static_cast<int>(i);
        }
        return best;
    }

    // The most dedicated memory, software drawing left out; without any, the first real one (Windows' default).
    int d3d11Choice(const Facts &f)
    {
        int best = -1, first = -1;
        uint64_t bytes = 0;
        for (size_t i = 0; i < f.adapters.size(); ++i)
        {
            if (f.adapters[i].software)
                continue;
            if (first < 0)
                first = static_cast<int>(i);
            if (f.adapters[i].dedicatedBytes > bytes)
            {
                bytes = f.adapters[i].dedicatedBytes;
                best = static_cast<int>(i);
            }
        }
        return best >= 0 ? best : first;
    }

    Decision decide(const Facts &f)
    {
        Decision d;
        Renderer vulkan{"vulkan", "Vulkan"}, d3d11{"d3d11", "Direct3D 11"}, d3d12{"d3d12", "DirectX 12"}, cpu{"cpu", "Processor only"};
        const VulkanGpu *gpu = nullptr;
        checkVulkan(f, vulkan, gpu);
        checkD3d11(f, d3d11);
        d3d12.inThisVersion = false;
        d3d12.reason = "Not available in this version.";
        cpu.alwaysBuilt = true;
        cpu.usable = true;
        cpu.lowEnd = true;
        cpu.reason = "Runs on every PC, at the PS2's own resolution.";
        if (f.winMajor < 10u || (f.winMajor == 10u && f.winBuild < kWindowsBuild))
            for (Renderer *r : {&vulkan, &d3d11, &cpu})
            {
                r->usable = false;
                r->reason = "The game needs 64-bit Windows 10 version 1903 or later.";
            }

        if (vulkan.usable)
        {
            d.recommended = vulkan.id;
            d.reason = vulkan.gpu + " has everything it needs. Only Vulkan offers more than 60 pictures a second, frame generation and ray tracing.";
            d.above60 = true;
            d.frameGeneration = gpu->frameGeneration;
            d.rayTracing = gpu->rayExtensions && gpu->rayFeatures;
        }
        else if (d3d11.usable)
        {
            d.recommended = d3d11.id;
            d.reason = "Vulkan cannot be used: " + vulkan.reason + " Direct3D 11 draws the same picture, up to 60 a second.";
        }
        else if (cpu.usable)
        {
            d.recommended = cpu.id;
            d.reason = "No graphics card here can run the game's drawing, so the processor does it, at the PS2's own resolution.";
        }
        else
            d.reason = cpu.reason;

        const Renderer *r = d.recommended.empty() ? nullptr : &(d.recommended == "vulkan" ? vulkan : d.recommended == "d3d11" ? d3d11 : cpu);
        if (r && !r->alwaysBuilt)
            d.notes.push_back("So far it was tested on one graphics card only, an NVIDIA GeForce RTX 3080.");
        if (r && !r->alwaysBuilt && r->lowEnd)
            d.notes.push_back("The heaviest settings are hidden on this card.");
        if (vulkan.usable && d3d11.usable && vulkan.gpu != d3d11.gpu)
            d.notes.push_back("This PC has several graphics cards: Vulkan would use " + vulkan.gpu + ", Direct3D 11 would use " + d3d11.gpu + ".");
        if (f.arm64)
            d.notes.push_back("This is an ARM PC, where the game was never tested.");
        if (f.remoteSession)
            d.notes.push_back("Checked over a remote connection; the result can differ at the PC itself.");
        d.renderers = {vulkan, d3d11, d3d12, cpu};
        return d;
    }
}
