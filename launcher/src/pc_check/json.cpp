#include "json.h"

#include <cstdio>
#include <set>

namespace mokpc_check
{
    namespace
    {
        std::string text(const std::string &s)
        {
            std::string out = "\"";
            for (const char c : s)
                if (c == '"' || c == '\\')
                    out += '\\', out += c;
                else
                    out += c >= 0x20 && c < 0x7F ? c : '?';
            return out + "\"";
        }
        const char *yes(bool b) { return b ? "true" : "false"; }
        std::string hex(uint32_t v)
        {
            char b[16];
            std::snprintf(b, sizeof(b), "\"%04x\"", v);
            return b;
        }
        std::string level(uint32_t v) { return v ? "\"" + std::to_string(v >> 12) + "_" + std::to_string((v >> 8) & 15u) + "\"" : "null"; }
        std::string model(uint32_t v) { return v ? "\"" + std::to_string(v >> 4) + "." + std::to_string(v & 15u) + "\"" : "null"; }
        std::string version(uint32_t v) { return v ? "\"" + std::to_string((v >> 22) & 127u) + "." + std::to_string((v >> 12) & 1023u) + "." + std::to_string(v & 4095u) + "\"" : "null"; }
        std::string mb(uint64_t v) { return std::to_string(v >> 20); }
        const char *probe(Probe p)
        {
            constexpr const char *names[] = {"\"not run\"", "\"ok\"", "\"missing\"", "\"failed\"", "\"crashed\"", "\"timed out\""};
            return names[static_cast<int>(p)];
        }
        const char *type(uint32_t t)
        {
            constexpr const char *names[] = {"\"other\"", "\"integrated\"", "\"discrete\"", "\"virtual\"", "\"software\""};
            return names[t < 5u ? t : 0u];
        }
    }

    std::string json(const Facts &f, const Decision &d)
    {
        std::string s = "{\n  \"format\": 1,\n  \"recommended\": " + (d.recommended.empty() ? "null" : text(d.recommended)) + ",\n  \"reason\": " + text(d.reason) + ",\n  \"notes\": [";
        for (size_t i = 0; i < d.notes.size(); ++i)
            s += (i ? ", " : "") + text(d.notes[i]);
        s += std::string("],\n  \"possible\": {\"above_60\": ") + yes(d.above60) + ", \"frame_generation\": " + yes(d.frameGeneration) + ", \"ray_tracing\": " + yes(d.rayTracing) + "},\n  \"renderers\": [";
        for (size_t i = 0; i < d.renderers.size(); ++i)
        {
            const Renderer &r = d.renderers[i];
            s += std::string(i ? "," : "") + "\n    {\"id\": " + text(r.id) + ", \"label\": " + text(r.label) + ", \"in_this_version\": " + yes(r.inThisVersion) + ", \"always_built\": " + yes(r.alwaysBuilt) +
                 ", \"usable\": " + yes(r.usable) + ", \"low_end\": " + yes(r.lowEnd) + ", \"reason\": " + text(r.reason) + "}";
        }
        s += "\n  ],\n  \"windows\": {\"version\": \"" + std::to_string(f.winMajor) + "." + std::to_string(f.winMinor) + "." + std::to_string(f.winBuild) + "\", \"arm64\": " + yes(f.arm64) +
             ", \"remote_session\": " + yes(f.remoteSession) + ", \"virtual_machine\": " + yes(f.hypervisorGuest) + "},\n  \"processors\": " + std::to_string(f.processors) +
             ",\n  \"memory_mb\": " + mb(f.memoryBytes) + ",\n  \"checks\": {\"dxgi\": " + probe(f.dxgi) + ", \"d3d11\": " + probe(f.d3d11) + ", \"d3d12\": " + probe(f.d3d12) + ", \"vulkan\": " + probe(f.vulkan) +
             "},\n  \"not_checked\": [\"OpenGL 3.3, which the game's window needs with every renderer\"],\n  \"adapters\": [";
        for (size_t i = 0; i < f.adapters.size(); ++i)
        {
            const Adapter &a = f.adapters[i];
            s += std::string(i ? "," : "") + "\n    {\"name\": " + text(a.name) + ", \"vendor\": " + hex(a.vendor) + ", \"device\": " + hex(a.device) + ", \"software\": " + yes(a.software) + ", \"dedicated_mb\": " +
                 mb(a.dedicatedBytes) + ", \"shared_mb\": " + mb(a.sharedBytes) + ", \"driver\": " + text(a.driver) + ",\n     \"d3d11\": {\"checked\": " + yes(a.d3d11Tried) + ", \"level\": " + level(a.d3d11Level) +
                 ", \"doubles\": " + yes(a.doubles) + ", \"double_division\": " + yes(a.extendedDoubles) + "},\n     \"d3d12\": {\"checked\": " + yes(a.d3d12Tried) + ", \"level\": " + level(a.d3d12Level) +
                 ", \"shader_model\": " + model(a.shaderModel) + ", \"doubles\": " + yes(a.d3d12Doubles) + ", \"int64\": " + yes(a.d3d12Int64) + "}}";
        }
        s += "\n  ],\n  \"vulkan\": {\"loader\": " + version(f.vulkanLoader) + ", \"instance\": " + yes(f.vulkanInstance) + ", \"surface\": " + yes(f.vulkanSurface) + ", \"gpus\": [";
        for (size_t i = 0; i < f.gpus.size(); ++i)
        {
            const VulkanGpu &g = f.gpus[i];
            s += std::string(i ? "," : "") + "\n    {\"name\": " + text(g.name) + ", \"type\": " + type(g.type) + ", \"vendor\": " + hex(g.vendor) + ", \"device\": " + hex(g.device) + ", \"api\": " + version(g.api) +
                 ", \"local_mb\": " + mb(g.localBytes) + ",\n     \"float64\": " + yes(g.float64) + ", \"int64\": " + yes(g.int64) + ", \"synchronization2\": " + yes(g.sync2) + ", \"dynamic_rendering\": " +
                 yes(g.dynamicRendering) + ", \"timeline_semaphore\": " + yes(g.timeline) + ", \"push_descriptor\": " + yes(g.pushDescriptor) + ", \"swapchain\": " + yes(g.swapchain) + ", \"presents\": " +
                 yes(g.presents) + ",\n     \"graphics_queues\": " + std::to_string(g.graphicsQueues) + ", \"compute_queues\": " + std::to_string(g.computeQueues) + ", \"frame_generation\": " + yes(g.frameGeneration) +
                 ", \"ray_query\": " + yes(g.rayExtensions && g.rayFeatures) + ", \"device_made\": " + (g.deviceTried ? yes(g.deviceMade) : "null") + "}";
        }
        return s + "\n  ]}\n}\n";
    }

    std::string ini(const Facts &f, const Decision &d)
    {
        const auto line = [](const char *key, const std::string &value) {
            const std::string t = text(value); // no control characters
            return std::string(key) + "=" + t.substr(1, t.size() - 2) + "\r\n";
        };
        // Sorted, so that only another card changes it, not the order Windows lists them in.
        std::set<std::string> cards;
        for (const Adapter &a : f.adapters)
            if (!a.software)
                cards.insert(hex(a.vendor).substr(1, 4) + ":" + hex(a.device).substr(1, 4));
        std::string list, notes;
        for (const std::string &c : cards)
            list += (list.empty() ? "" : " ") + c;
        for (const std::string &n : d.notes)
            notes += (notes.empty() ? "" : " ") + n;
        std::string s = "[pc]\r\n" + line("recommended", d.recommended) + line("reason", d.reason) + line("notes", notes) + line("cards", list) +
                        line("ray_tracing", d.rayTracing ? "1" : "0") + line("frame_generation", d.frameGeneration ? "1" : "0");
        for (const Renderer &r : d.renderers)
            s += "[" + std::string(r.id) + "]\r\n" + line("label", r.label) + line("usable", r.usable ? "1" : "0") + line("offered", r.inThisVersion ? "1" : "0") + line("reason", r.reason) +
                 line("gpu", r.gpu);
        return s;
    }
}
