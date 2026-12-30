#pragma once
// The presenter's blit pipeline: fullscreen triangle, viewport = destination rectangle, SDR copy or scRGB HDR
// mapping (port of kHdrFs). Pipelines are made per swapchain format through the persistent pipeline cache.
#include "vk_context.h"

namespace mokvk
{
    struct BlitPush // matches the push block of shaders/blit.hlsl and gen_blit_spirv.py (48 bytes)
    {
        float uvScale[2], uvOffset[2], uvClamp[2];
        float mode, srgb, paperScale, peakRatio, knee, linearFilter;
    };
    static_assert(sizeof(BlitPush) == 48, "push block layout");

    struct Blit
    {
        VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;
        struct Entry
        {
            VkFormat format;
            VkPipeline pipeline;
        } pipelines[4] = {};
        uint32_t pipelineCount = 0;
        double lastPipelineMs = 0.0;

        bool create(Context &ctx);
        VkPipeline pipelineFor(Context &ctx, VkPipelineCache cache, VkFormat format); // created on first use
        void destroy(Context &ctx);
        static uint64_t shaderHash();
    };
}
