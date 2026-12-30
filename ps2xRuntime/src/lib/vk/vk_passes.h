#pragma once
// The presenter's picture passes, ported from the OpenGL chain in mok_pc_settings.cpp (presentFrame, runSmaa,
// hdrFrameEnd): blit, SMAA (edge / weight / blend), CAS sharpening, Catmull-Rom bicubic, supersampling
// downsample and the scRGB HDR mapping. Shaders: ps2xRuntime/shaders/present/*.hlsl compiled to SPIR-V by
// MokShaders.cmake (mok_present_spirv.h); push block and bindings: present_push.h.
//
// Pipelines are made per (pass, colour format) on first use through the persistent pipeline cache. Offscreen
// targets are shared by the frames in flight: every write is preceded by a barrier that waits for earlier
// fragment reads, so a later frame never overwrites a target an earlier frame is still sampling.
#include "vk_context.h"

#include "present_push.h"

#include <vector>

namespace mokvk
{
    enum class PassId : int
    {
        Blit = 0,
        Cas,
        Bicubic,
        Down,
        Hdr,
        SmaaEdge,
        SmaaWeight,
        SmaaBlend,
        Count
    };

    // RGBA8 colour target that is drawn into and then sampled.
    struct Target
    {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0;

        bool ensure(Context &ctx, uint32_t width, uint32_t height); // (re)creates on a size change
        void destroy(Context &ctx);
    };

    struct Passes
    {
        static constexpr VkFormat kTargetFormat = VK_FORMAT_R8G8B8A8_UNORM;

        VkSampler linear = VK_NULL_HANDLE, point = VK_NULL_HANDLE;
        VkDescriptorSetLayout genericSet = VK_NULL_HANDLE, smaaSet = VK_NULL_HANDLE;
        VkPipelineLayout genericLayout = VK_NULL_HANDLE, smaaLayout = VK_NULL_HANDLE;
        VkShaderModule fullscreenVs = VK_NULL_HANDLE;
        VkShaderModule ps[static_cast<int>(PassId::Count)] = {};
        VkShaderModule smaaVs[3] = {};
        // SMAA lookup tables (AreaTex.h R8G8 160x560, SearchTex.h R8 64x16).
        VkImage areaImage = VK_NULL_HANDLE, searchImage = VK_NULL_HANDLE;
        VmaAllocation areaAlloc = VK_NULL_HANDLE, searchAlloc = VK_NULL_HANDLE;
        VkImageView areaView = VK_NULL_HANDLE, searchView = VK_NULL_HANDLE;
        bool smaaTablesReady = false;

        struct Entry
        {
            PassId id;
            VkFormat format;
            VkPipeline pipeline;
        };
        std::vector<Entry> pipelines;

        bool create(Context &ctx);
        // Uploads the SMAA tables (one-time submit + queue wait); false = SMAA unavailable.
        bool ensureSmaaTables(Context &ctx);
        VkPipeline pipelineFor(Context &ctx, VkPipelineCache cache, PassId id, VkFormat format);
        void destroy(Context &ctx);
        static uint64_t shaderHash();

        // Records one fullscreen-triangle pass into an already begun dynamic rendering scope.
        // srcs: generic passes use srcs[0] with `sampler`; SMAA passes use up to 3 images (bindings 2..4).
        bool draw(Context &ctx, VkPipelineCache cache, VkCommandBuffer cmd, VkDescriptorPool pool, PassId id, VkFormat format,
                  const VkImageView *srcs, uint32_t srcCount, VkSampler sampler, const MokPresentPush &push, const VkViewport &viewport,
                  const VkRect2D &scissor);
    };

    // Layout helpers (synchronization2).
    void passBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                     VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess,
                     uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED);
    // Target about to be drawn into (contents discarded): waits for earlier reads and writes of it.
    void beginTargetWrite(VkCommandBuffer cmd, const Target &t);
    // Target drawn: make it readable by the next fragment shader.
    void endTargetWrite(VkCommandBuffer cmd, const Target &t);
    // vkCmdBeginRendering on one colour view; clear = load op CLEAR with the colour, else DONT_CARE.
    void beginRender(VkCommandBuffer cmd, VkImageView view, uint32_t w, uint32_t h, bool clear, float r = 0.0f, float g = 0.0f,
                     float b = 0.0f, float a = 1.0f);
}
