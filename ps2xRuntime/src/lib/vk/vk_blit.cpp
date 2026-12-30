#include "vk_blit.h"

#include "vk_pipeline_cache.h"

#if defined(MOK_VK_DXC_SHADERS)
#include "kMokVkBlitPs.h"
#include "kMokVkBlitVs.h"
#else
#include "shaders/blit_spirv.h"
#endif

namespace mokvk
{
    uint64_t Blit::shaderHash()
    {
        return fnv1a64(kMokVkBlitPs, sizeof(kMokVkBlitPs), fnv1a64(kMokVkBlitVs, sizeof(kMokVkBlitVs)));
    }

    bool Blit::create(Context &ctx)
    {
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0.0f;
        MOKVK_CHECK(vkCreateSampler(ctx.device, &sci, nullptr, &linear));
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        MOKVK_CHECK(vkCreateSampler(ctx.device, &sci, nullptr, &nearest));

        VkDescriptorSetLayoutBinding b[2]{};
        b[0].binding = 0;
        b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[0].descriptorCount = 1;
        b[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        b[0].pImmutableSamplers = &linear;
        b[1] = b[0];
        b[1].binding = 1;
        b[1].pImmutableSamplers = &nearest;
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.bindingCount = 2;
        dl.pBindings = b;
        MOKVK_CHECK(vkCreateDescriptorSetLayout(ctx.device, &dl, nullptr, &setLayout));
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(BlitPush)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &setLayout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pr;
        MOKVK_CHECK(vkCreatePipelineLayout(ctx.device, &pl, nullptr, &layout));

        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof(kMokVkBlitVs);
        mi.pCode = kMokVkBlitVs;
        MOKVK_CHECK(vkCreateShaderModule(ctx.device, &mi, nullptr, &vs));
        mi.codeSize = sizeof(kMokVkBlitPs);
        mi.pCode = kMokVkBlitPs;
        MOKVK_CHECK(vkCreateShaderModule(ctx.device, &mi, nullptr, &ps));
        return true;
    }

    VkPipeline Blit::pipelineFor(Context &ctx, VkPipelineCache cache, VkFormat format)
    {
        for (uint32_t i = 0; i < pipelineCount; ++i)
            if (pipelines[i].format == format)
                return pipelines[i].pipeline;
        if (pipelineCount == 4)
            return VK_NULL_HANDLE;
        const double t0 = nowMs();
        VkPipelineShaderStageCreateInfo st[2]{};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "vs_main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = ps;
        st[1].pName = "ps_main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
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
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &ds;
        gp.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        const VkResult r = vkCreateGraphicsPipelines(ctx.device, cache, 1, &gp, nullptr, &p);
        if (r != VK_SUCCESS)
        {
            logf("blit pipeline for format %d failed: %s", static_cast<int>(format), resultName(r));
            return VK_NULL_HANDLE;
        }
        lastPipelineMs = nowMs() - t0;
        logf("blit pipeline for format %d created in %.3f ms", static_cast<int>(format), lastPipelineMs);
        pipelines[pipelineCount++] = {format, p};
        return p;
    }

    void Blit::destroy(Context &ctx)
    {
        for (uint32_t i = 0; i < pipelineCount; ++i)
            vkDestroyPipeline(ctx.device, pipelines[i].pipeline, nullptr);
        pipelineCount = 0;
        if (vs)
            vkDestroyShaderModule(ctx.device, vs, nullptr);
        if (ps)
            vkDestroyShaderModule(ctx.device, ps, nullptr);
        if (layout)
            vkDestroyPipelineLayout(ctx.device, layout, nullptr);
        if (setLayout)
            vkDestroyDescriptorSetLayout(ctx.device, setLayout, nullptr);
        if (linear)
            vkDestroySampler(ctx.device, linear, nullptr);
        if (nearest)
            vkDestroySampler(ctx.device, nearest, nullptr);
        vs = ps = VK_NULL_HANDLE;
        layout = VK_NULL_HANDLE;
        setLayout = VK_NULL_HANDLE;
        linear = nearest = VK_NULL_HANDLE;
    }
}
