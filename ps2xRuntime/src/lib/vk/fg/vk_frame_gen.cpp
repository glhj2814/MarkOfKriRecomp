// See vk_frame_gen.h.
#include "vk_frame_gen.h"

#include "../vk_shared_device.h"
#include "mok_fg_spirv.h"

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace mokvk
{
    namespace
    {
        constexpr VkFormat kMotionFormat = VK_FORMAT_R16G16_SFLOAT, kDepthFormat = VK_FORMAT_R32_SFLOAT, kZFormat = VK_FORMAT_D32_SFLOAT;
        constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;

        struct Image
        {
            VkImage image = VK_NULL_HANDLE;
            VmaAllocation alloc = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
        };
        bool makeImage(Context &ctx, Image &i, uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect)
        {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = format;
            ici.extent = {w, h, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.usage = usage;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            MOKVK_CHECK(vmaCreateImage(ctx.allocator, &ici, &aci, &i.image, &i.alloc, nullptr));
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = i.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = format;
            vci.subresourceRange = {aspect, 0, 1, 0, 1};
            MOKVK_CHECK(vkCreateImageView(ctx.device, &vci, nullptr, &i.view));
            return true;
        }
        void dropImage(Context &ctx, Image &i)
        {
            if (i.view)
                vkDestroyImageView(ctx.device, i.view, nullptr);
            if (i.image)
                vmaDestroyImage(ctx.allocator, i.image, i.alloc);
            i = Image{};
        }
        void barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                     VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
        {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = srcStage;
            b.srcAccessMask = srcAccess;
            b.dstStageMask = dstStage;
            b.dstAccessMask = dstAccess;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {aspect, 0, 1, 0, 1};
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &di);
        }
        FfxResource resource(VkImage image, FfxSurfaceFormat format, uint32_t w, uint32_t h, FfxResourceUsage usage, FfxResourceStates state, const wchar_t *name)
        {
            FfxResourceDescription d{};
            d.type = FFX_RESOURCE_TYPE_TEXTURE2D;
            d.format = format;
            d.width = w;
            d.height = h;
            d.depth = d.mipCount = 1;
            d.flags = FFX_RESOURCE_FLAGS_NONE;
            d.usage = usage;
            return ffxGetResourceVK(reinterpret_cast<void *>(image), d, name, state);
        }
        // The SDK takes every extension the graphics card knows for switched on. This device asks for few and uses what became part
        // of Vulkan itself, where the same function has no KHR at its end.
        VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceFunction(VkDevice device, const char *name)
        {
            PFN_vkVoidFunction f = vkGetDeviceProcAddr(device, name);
            const size_t n = std::strlen(name);
            if (!f && n > 3u && !std::strcmp(name + n - 3u, "KHR"))
                f = vkGetDeviceProcAddr(device, std::string(name, n - 3u).c_str());
            return f;
        }
        struct Push
        {
            float picture[2], target[2];
        };
    }

    struct FrameGen::Impl
    {
        uint32_t w = 0, h = 0;
        Image motion, depth, z;
        Target output;
        VkShaderModule modules[4] = {};
        VkDescriptorSetLayout hudSet = VK_NULL_HANDLE;
        VkPipelineLayout motionLayout = VK_NULL_HANDLE, hudLayout = VK_NULL_HANDLE;
        VkPipeline motionPipe = VK_NULL_HANDLE, hudPipe = VK_NULL_HANDLE;
        struct Frame
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VmaAllocation alloc = VK_NULL_HANDLE;
            uint8_t *data = nullptr;
            VkDeviceSize size = 0;
            VkQueryPool queries = VK_NULL_HANDLE;
            bool timed = false;
        } frames[kFrames];

        std::vector<uint64_t> scratch; // the SDK keeps its state in it
        VkDeviceContext device{};
        FfxInterface ffx{};
        FfxOpticalflowContext flow{};
        FfxFrameInterpolationContext interpolation{};
        bool flowMade = false, interpolationMade = false;
        // Handed from one SDK pass to the next, and made here as the SDK describes them.
        FfxResourceInternal shared[5]{};
        uint32_t sharedMade = 0;
        FfxResource sharedRes[5]{};
        uint64_t frameId = 0;

        static void message(FfxMsgType type, const wchar_t *text) { logf("FSR %s: %ls", type == FFX_MESSAGE_TYPE_ERROR ? "error" : "warning", text); }
        static bool ok(FfxErrorCode e, const char *what)
        {
            if (e != FFX_OK)
                logf("FSR frame generation: %s failed (0x%08x)", what, static_cast<unsigned>(e));
            return e == FFX_OK;
        }

        bool makeFfx(Context &ctx)
        {
            device = {ctx.device, ctx.physical, deviceFunction};
            const size_t bytes = ffxGetScratchMemorySizeVK(ctx.physical, 2);
            scratch.assign(bytes / 8u + 1u, 0u);
            if (!ok(ffxGetInterfaceVK(&ffx, ffxGetDeviceVK(&device), scratch.data(), bytes, 2), "the Vulkan backend"))
                return false;
            FfxOpticalflowContextDescription od{};
            od.backendInterface = ffx;
            od.resolution = {w, h};
            if (!ok(ffxOpticalflowContextCreate(&flow, &od), "optical flow"))
                return false;
            flowMade = true;
            FfxFrameInterpolationContextDescription id{};
            id.flags = FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INFINITE;
            id.maxRenderSize = {kMotionW, kMotionH};
            id.displaySize = {w, h};
            id.backBufferFormat = id.previousInterpolationSourceFormat = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
            id.backendInterface = ffx;
            if (!ok(ffxFrameInterpolationContextCreate(&interpolation, &id), "frame interpolation"))
                return false;
            interpolationMade = true;
            FfxOpticalflowSharedResourceDescriptions os{};
            FfxFrameInterpolationSharedResourceDescriptions is{};
            if (!ok(ffxOpticalflowGetSharedResourceDescriptions(&flow, &os), "optical flow resources") ||
                !ok(ffxFrameInterpolationGetSharedResourceDescriptions(&interpolation, &is), "interpolation resources"))
                return false;
            const FfxCreateResourceDescription *d[5] = {&os.opticalFlowVector, &os.opticalFlowSCD, &is.dilatedDepth, &is.dilatedMotionVectors, &is.reconstructedPrevNearestDepth};
            for (; sharedMade < 5u; ++sharedMade)
            {
                if (!ok(ffx.fpCreateResource(&ffx, d[sharedMade], 0u, &shared[sharedMade]), "a shared image"))
                    return false;
                sharedRes[sharedMade] = ffx.fpGetResource(&ffx, shared[sharedMade]);
            }
            return true;
        }

        bool makePipelines(Context &ctx, VkPipelineCache cache)
        {
            const struct
            {
                const uint32_t *code;
                size_t size;
            } code[4] = {{fgspv::motion_vert, sizeof(fgspv::motion_vert)}, {fgspv::motion_frag, sizeof(fgspv::motion_frag)}, {fgspv::hud_vert, sizeof(fgspv::hud_vert)}, {fgspv::hud_frag, sizeof(fgspv::hud_frag)}};
            for (int i = 0; i < 4; ++i)
            {
                VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                ci.codeSize = code[i].size;
                ci.pCode = code[i].code;
                MOKVK_CHECK(vkCreateShaderModule(ctx.device, &ci, nullptr, &modules[i]));
            }
            VkDescriptorSetLayoutBinding b[2]{};
            for (uint32_t i = 0; i < 2u; ++i)
                b[i] = {i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            sl.bindingCount = 2;
            sl.pBindings = b;
            MOKVK_CHECK(vkCreateDescriptorSetLayout(ctx.device, &sl, nullptr, &hudSet));
            const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
            VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pl.pushConstantRangeCount = 1;
            pl.pPushConstantRanges = &range;
            MOKVK_CHECK(vkCreatePipelineLayout(ctx.device, &pl, nullptr, &motionLayout));
            pl.setLayoutCount = 1;
            pl.pSetLayouts = &hudSet;
            MOKVK_CHECK(vkCreatePipelineLayout(ctx.device, &pl, nullptr, &hudLayout));
            return pipeline(ctx, cache, true, motionPipe) && pipeline(ctx, cache, false, hudPipe);
        }

        bool pipeline(Context &ctx, VkPipelineCache cache, bool world, VkPipeline &out)
        {
            VkPipelineShaderStageCreateInfo stages[2]{};
            for (int i = 0; i < 2; ++i)
            {
                stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                stages[i].module = modules[(world ? 0 : 2) + i];
                stages[i].pName = "main";
            }
            const VkVertexInputBindingDescription vb{0, world ? uint32_t(sizeof(MotionVertex)) : uint32_t(sizeof(HudVertex)), VK_VERTEX_INPUT_RATE_VERTEX};
            const VkVertexInputAttributeDescription va[2] = {{0, 0, world ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 16}};
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            vi.vertexBindingDescriptionCount = 1;
            vi.pVertexBindingDescriptions = &vb;
            vi.vertexAttributeDescriptionCount = world ? 2u : 1u;
            vi.pVertexAttributeDescriptions = va;
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            ds.depthTestEnable = ds.depthWriteEnable = world;
            ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
            VkPipelineColorBlendAttachmentState ba[2]{};
            ba[0].colorWriteMask = ba[1].colorWriteMask = 0xF;
            if (!world)
            {
                ba[0].blendEnable = VK_TRUE;
                ba[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                ba[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                ba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            }
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = world ? 2u : 1u;
            cb.pAttachments = ba;
            const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dy.dynamicStateCount = 2;
            dy.pDynamicStates = dyn;
            const VkFormat formats[2] = {world ? kMotionFormat : Passes::kTargetFormat, kDepthFormat};
            VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            ri.colorAttachmentCount = world ? 2u : 1u;
            ri.pColorAttachmentFormats = formats;
            ri.depthAttachmentFormat = world ? kZFormat : VK_FORMAT_UNDEFINED;
            VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
            ci.stageCount = 2;
            ci.pStages = stages;
            ci.pVertexInputState = &vi;
            ci.pInputAssemblyState = &ia;
            ci.pViewportState = &vp;
            ci.pRasterizationState = &rs;
            ci.pMultisampleState = &ms;
            ci.pDepthStencilState = &ds;
            ci.pColorBlendState = &cb;
            ci.pDynamicState = &dy;
            ci.layout = world ? motionLayout : hudLayout;
            MOKVK_CHECK(vkCreateGraphicsPipelines(ctx.device, cache, 1, &ci, nullptr, &out));
            return true;
        }

        bool makeOutput(Context &ctx)
        {
            Image i;
            const bool made = makeImage(ctx, i, w, h, Passes::kTargetFormat,
                                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            output.image = i.image;
            output.alloc = i.alloc;
            output.view = i.view;
            output.w = w;
            output.h = h;
            return made;
        }

        bool upload(Context &ctx, Frame &f, const FrameMotion &m)
        {
            const VkDeviceSize a = m.world.size() * sizeof(MotionVertex), b = m.hud.size() * sizeof(HudVertex);
            if (f.size < a + b + 16u)
            {
                if (f.buffer)
                    vmaDestroyBuffer(ctx.allocator, f.buffer, f.alloc);
                f.buffer = VK_NULL_HANDLE;
                f.size = 0;
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = (a + b) * 3u / 2u + 65536u;
                bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
                VmaAllocationCreateInfo aci{};
                aci.usage = VMA_MEMORY_USAGE_AUTO;
                aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
                VmaAllocationInfo info{};
                MOKVK_CHECK(vmaCreateBuffer(ctx.allocator, &bci, &aci, &f.buffer, &f.alloc, &info));
                f.data = static_cast<uint8_t *>(info.pMappedData);
                f.size = bci.size;
            }
            if (a)
                std::memcpy(f.data, m.world.data(), a);
            if (b)
                std::memcpy(f.data + a, m.hud.data(), b);
            vmaFlushAllocation(ctx.allocator, f.alloc, 0, VK_WHOLE_SIZE);
            return true;
        }
    };

    FrameGen::FrameGen() : m(std::make_unique<Impl>()) {}
    FrameGen::~FrameGen() = default;
    const Target &FrameGen::out() const { return m->output; }
    bool FrameGen::sizeIs(uint32_t width, uint32_t height) const { return m->w == width && m->h == height; }

    bool FrameGen::supported(const Context &ctx, const char **why)
    {
        const char *reason = nullptr;
        if (!ctx.shared)
            reason = "the GS renderer does not draw with Vulkan";
        else if (!ctx.shared->frameGeneration)
            reason = "the graphics card lacks a feature it needs";
        if (why)
            *why = reason;
        return !reason;
    }

    bool FrameGen::create(Context &ctx, VkPipelineCache cache, uint32_t width, uint32_t height)
    {
        const double t0 = nowMs();
        m->w = width;
        m->h = height;
        constexpr VkImageUsageFlags use = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!makeImage(ctx, m->motion, kMotionW, kMotionH, kMotionFormat, use, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !makeImage(ctx, m->depth, kMotionW, kMotionH, kDepthFormat, use, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !makeImage(ctx, m->z, kMotionW, kMotionH, kZFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT) || !m->makeOutput(ctx) ||
            !m->makePipelines(ctx, cache) || !m->makeFfx(ctx))
            return false;
        for (Impl::Frame &f : m->frames)
        {
            VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            q.queryType = VK_QUERY_TYPE_TIMESTAMP;
            q.queryCount = 4;
            MOKVK_CHECK(vkCreateQueryPool(ctx.device, &q, nullptr, &f.queries));
        }
        logf("FSR frame generation %ux%u ready in %.0f ms", width, height, nowMs() - t0);
        return true;
    }

    void FrameGen::destroy(Context &ctx)
    {
        Impl &d = *m;
        for (uint32_t i = 0; i < d.sharedMade; ++i)
            d.ffx.fpDestroyResource(&d.ffx, d.shared[i], 0u);
        if (d.interpolationMade)
            ffxFrameInterpolationContextDestroy(&d.interpolation);
        if (d.flowMade)
            ffxOpticalflowContextDestroy(&d.flow);
        for (Impl::Frame &f : d.frames)
        {
            if (f.buffer)
                vmaDestroyBuffer(ctx.allocator, f.buffer, f.alloc);
            if (f.queries)
                vkDestroyQueryPool(ctx.device, f.queries, nullptr);
        }
        for (VkPipeline p : {d.motionPipe, d.hudPipe})
            if (p)
                vkDestroyPipeline(ctx.device, p, nullptr);
        for (VkPipelineLayout p : {d.motionLayout, d.hudLayout})
            if (p)
                vkDestroyPipelineLayout(ctx.device, p, nullptr);
        if (d.hudSet)
            vkDestroyDescriptorSetLayout(ctx.device, d.hudSet, nullptr);
        for (VkShaderModule s : d.modules)
            if (s)
                vkDestroyShaderModule(ctx.device, s, nullptr);
        for (Image *i : {&d.motion, &d.depth, &d.z})
            dropImage(ctx, *i);
        d.output.destroy(ctx);
        m = std::make_unique<Impl>();
    }

    bool FrameGen::times(Context &ctx, uint32_t frame, double (&ms)[3])
    {
        Impl::Frame &f = m->frames[frame];
        uint64_t t[4]{};
        if (!f.timed || vkGetQueryPoolResults(ctx.device, f.queries, 0, 4, sizeof(t), t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return false;
        f.timed = false;
        for (int i = 0; i < 3; ++i)
            ms[i] = double(t[i + 1] - t[i]) * ctx.props.limits.timestampPeriod / 1.0e6;
        return true;
    }

    bool FrameGen::record(Context &ctx, VkCommandBuffer cmd, uint32_t frame, const Target &older, const Target &newer, const FrameMotion &motion, bool restart)
    {
        Impl &d = *m;
        Impl::Frame &f = d.frames[frame];
        if (!d.upload(ctx, f, motion))
            return false;
        vkCmdResetQueryPool(cmd, f.queries, 0, 4);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.queries, 0);
        f.timed = true;

        // ---- Motion and depth ----
        const VkImageLayout attach = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr VkPipelineStageFlags2 colour = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                        zStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        for (const Image *i : {&d.motion, &d.depth})
            barrier(cmd, i->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, attach, kReaders, 0, colour, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        barrier(cmd, d.z.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, zStages,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, zStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca[2]{}, za{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        for (int i = 0; i < 2; ++i)
        {
            ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            ca[i].imageView = i ? d.depth.view : d.motion.view;
            ca[i].imageLayout = attach;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        za.imageView = d.z.view;
        za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // 0: farthest
        za.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {kMotionW, kMotionH}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 2;
        ri.pColorAttachments = ca;
        ri.pDepthAttachment = &za;
        vkCmdBeginRendering(cmd, &ri);
        const auto setup = [&](VkPipeline pipe, VkPipelineLayout layout, uint32_t w, uint32_t h, VkDeviceSize offset) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            const VkViewport vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
            const VkRect2D sc{{0, 0}, {w, h}};
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &sc);
            const Push push{{motion.width, motion.height}, {float(w), float(h)}};
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.buffer, &offset);
        };
        if (!motion.world.empty())
        {
            setup(d.motionPipe, d.motionLayout, kMotionW, kMotionH, 0);
            vkCmdDraw(cmd, static_cast<uint32_t>(motion.world.size()), 1, 0, 0);
        }
        vkCmdEndRendering(cmd);
        for (const Image *i : {&d.motion, &d.depth})
            barrier(cmd, i->image, VK_IMAGE_ASPECT_COLOR_BIT, attach, read, colour, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        for (const Target *t : {&older, &newer}) // composed a moment ago, perhaps in this command buffer
            barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, read, read, colour, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        barrier(cmd, d.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, kReaders, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.queries, 1);

        // ---- FSR ----
        ++d.frameId;
        const FfxCommandList list = ffxGetCommandListVK(cmd);
        const FfxResource now = resource(newer.image, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, d.w, d.h, FFX_RESOURCE_USAGE_READ_ONLY, FFX_RESOURCE_STATE_COMPUTE_READ, L"mok newer");
        FfxOpticalflowDispatchDescription od{};
        od.commandList = list;
        od.color = now;
        od.opticalFlowVector = d.sharedRes[0];
        od.opticalFlowSCD = d.sharedRes[1];
        od.reset = restart;
        od.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        od.minMaxLuminance = {0.0f, 1.0f};
        if (!Impl::ok(ffxOpticalflowContextDispatch(&d.flow, &od), "optical flow"))
            return false;

        FfxFrameInterpolationPrepareDescription pd{};
        pd.commandList = list;
        pd.renderSize = {kMotionW, kMotionH};
        pd.motionVectorScale = {1.0f, 1.0f};
        pd.frameTimeDelta = 1000.0f / 60.0f;
        pd.cameraNear = 1.0f; // depth is 1 / distance
        pd.cameraFar = FLT_MAX;
        pd.viewSpaceToMetersFactor = 1.0f;
        pd.cameraFovAngleVertical = 0.9f;
        pd.depth = resource(d.depth.image, FFX_SURFACE_FORMAT_R32_FLOAT, kMotionW, kMotionH, FFX_RESOURCE_USAGE_READ_ONLY, FFX_RESOURCE_STATE_COMPUTE_READ, L"mok depth");
        pd.motionVectors = resource(d.motion.image, FFX_SURFACE_FORMAT_R16G16_FLOAT, kMotionW, kMotionH, FFX_RESOURCE_USAGE_READ_ONLY, FFX_RESOURCE_STATE_COMPUTE_READ, L"mok motion");
        pd.frameID = d.frameId;
        pd.dilatedDepth = d.sharedRes[2];
        pd.dilatedMotionVectors = d.sharedRes[3];
        pd.reconstructedPrevDepth = d.sharedRes[4];
        if (!Impl::ok(ffxFrameInterpolationPrepare(&d.interpolation, &pd), "interpolation set-up"))
            return false;

        FfxFrameInterpolationDispatchDescription id{};
        id.commandList = list;
        id.displaySize = {d.w, d.h};
        id.renderSize = pd.renderSize;
        id.currentBackBuffer = now;
        id.output = resource(d.output.image, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, d.w, d.h, FFX_RESOURCE_USAGE_UAV, FFX_RESOURCE_STATE_UNORDERED_ACCESS, L"mok generated");
        id.interpolationRect = {0, 0, static_cast<int32_t>(d.w), static_cast<int32_t>(d.h)};
        id.opticalFlowVector = d.sharedRes[0];
        id.opticalFlowSceneChangeDetection = d.sharedRes[1];
        id.opticalFlowBufferSize = {d.sharedRes[0].description.width, d.sharedRes[0].description.height};
        id.opticalFlowScale = {1.0f / d.w, 1.0f / d.h};
        id.opticalFlowBlockSize = 8;
        id.cameraNear = pd.cameraNear;
        id.cameraFar = pd.cameraFar;
        id.cameraFovAngleVertical = pd.cameraFovAngleVertical;
        id.viewSpaceToMetersFactor = pd.viewSpaceToMetersFactor;
        id.frameTimeDelta = pd.frameTimeDelta;
        id.reset = restart;
        id.backBufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        id.minMaxLuminance[1] = 1.0f;
        id.frameID = d.frameId;
        id.dilatedDepth = d.sharedRes[2];
        id.dilatedMotionVectors = d.sharedRes[3];
        id.reconstructedPrevDepth = d.sharedRes[4];
        if (!Impl::ok(ffxFrameInterpolationDispatch(&d.interpolation, &id), "interpolation"))
            return false;
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.queries, 2);

        // ---- 2D items ----
        const bool hud = !motion.hud.empty() && !restart;
        barrier(cmd, d.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, hud ? attach : read, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, hud ? colour : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                hud ? VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (hud)
        {
            VkRenderingAttachmentInfo oa{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            oa.imageView = d.output.view;
            oa.imageLayout = attach;
            oa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            oa.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            ri.renderArea.extent = {d.w, d.h};
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &oa;
            ri.pDepthAttachment = nullptr;
            vkCmdBeginRendering(cmd, &ri);
            setup(d.hudPipe, d.hudLayout, d.w, d.h, motion.world.size() * sizeof(MotionVertex));
            const VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, newer.view, read}, {VK_NULL_HANDLE, older.view, read}};
            VkWriteDescriptorSet ws[2]{};
            for (uint32_t i = 0; i < 2u; ++i)
            {
                ws[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                ws[i].dstBinding = i;
                ws[i].descriptorCount = 1;
                ws[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                ws[i].pImageInfo = &ii[i];
            }
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.hudLayout, 0, 2, ws);
            vkCmdDraw(cmd, static_cast<uint32_t>(motion.hud.size()), 1, 0, 0);
            vkCmdEndRendering(cmd);
            barrier(cmd, d.output.image, VK_IMAGE_ASPECT_COLOR_BIT, attach, read, colour, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.queries, 3);
        return true;
    }
}
