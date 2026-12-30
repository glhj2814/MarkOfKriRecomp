// Mark of Kri PC presentation passes (Vulkan path): push-constant block and descriptor bindings.
//
// This header is included by every shaders/present/*.hlsl file AND by the C++ Vulkan presenter, so
// the push-constant layout cannot drift between the two. It mirrors the GL uniforms set by
// setPassUniforms() / runSmaa() / hdrFrameEnd() in src/lib/mok_pc_settings.cpp.
//
// One pipeline layout serves every pass:
//   push constants : MokPresentPush, 96 bytes, stages VERTEX | FRAGMENT, offset 0
//   descriptor set 0 (see MOK_PRESENT_BINDING_* below), all VK_SHADER_STAGE_FRAGMENT_BIT
//
// Layout (byte offsets; identical in C++ and in the SPIR-V, checked by static_assert below and by
// OpMemberDecorate Offset in the compiled shaders):
//    0 float4 uvXform     uv = uvXform.xy + base * uvXform.zw, base in [0,1] over the viewport,
//                         top-left origin. GL equivalent: DrawTexturePro's src rectangle divided by
//                         the texture size: (src.x/texW, src.y/texH, src.w/texW, src.h/texH).
//                         Vulkan images are top-down, so src.h is always positive (no GL flip).
//   16 float4 uvClamp     GL "uvClamp": (0.5/texW, 0.5/texH, (w-0.5)/texW, (h-0.5)/texH)
//   32 float2 texel       GL "texel":   (1/texW, 1/texH)
//   40 float2 texSize     GL "texSize": (texW, texH)
//   48 float2 ratio       GL "ratio" (downsample): (|src.w|/dst.w, |src.h|/dst.h)
//   56 float  sharpness   GL "sharpness" (CAS): 0, 0.3, 0.6 or 1.0
//   60 float  pad0
//   64 float4 smaaMetrics GL "smaaMetrics" = SMAA_RT_METRICS: (1/w, 1/h, w, h)
//   80 float  paperScale  GL HDR "paperScale" = paper nits / 80
//   84 float  peakRatio   GL HDR "peakRatio"
//   88 float  knee        GL HDR "knee" (0.55)
//   92 float  srgb        GL HDR "srgb" (1 = sRGB curve, 0 = gamma 2.2)
//   96 (end)
// Fields a pass does not use are ignored by it; the C++ side may leave them zero.
#ifndef MOK_PRESENT_PUSH_H
#define MOK_PRESENT_PUSH_H

// ---- descriptor set 0 bindings -------------------------------------------------------------
// Generic passes (blit, cas, bicubic, down, hdr):
//   binding 0  VK_DESCRIPTOR_TYPE_SAMPLER        "srcSampler"  (linear or point, CLAMP_TO_EDGE;
//                                                 the C++ side picks it exactly as GL picks the
//                                                 texture filter, see parity notes)
//   binding 1  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  "texture0"
// SMAA passes (SMAA.hlsl with SMAA_HLSL_4_1 declares its own two samplers; they take the first free
// bindings, 0 and 1, which the build verifies; both are CLAMP_TO_EDGE, unnormalized = false):
//   binding 0  VK_DESCRIPTOR_TYPE_SAMPLER        LinearSampler (MIN_MAG_LINEAR_MIP_POINT)
//   binding 1  VK_DESCRIPTOR_TYPE_SAMPLER        PointSampler  (MIN_MAG_MIP_POINT)
//   binding 2  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  edge: colorTex   weight: edgesTex  blend: colorTex
//   binding 3  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  weight: areaTex (R8G8_UNORM 160x560, AreaTex.h)
//                                                blend:  blendTex (weights target)
//   binding 4  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  weight: searchTex (R8_UNORM 64x16, SearchTex.h)
#define MOK_PRESENT_BINDING_SAMPLER 0
#define MOK_PRESENT_BINDING_TEXTURE0 1
#define MOK_SMAA_BINDING_LINEAR_SAMPLER 0
#define MOK_SMAA_BINDING_POINT_SAMPLER 1
#define MOK_SMAA_BINDING_TEX0 2
#define MOK_SMAA_BINDING_TEX1 3
#define MOK_SMAA_BINDING_TEX2 4

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

namespace mokvk
{
    struct PushF2 { float x, y; };
    struct PushF4 { float x, y, z, w; };

    struct MokPresentPush
    {
        PushF4 uvXform;
        PushF4 uvClamp;
        PushF2 texel;
        PushF2 texSize;
        PushF2 ratio;
        float sharpness;
        float pad0;
        PushF4 smaaMetrics;
        float paperScale;
        float peakRatio;
        float knee;
        float srgb;
    };

    static_assert(sizeof(MokPresentPush) == 96, "MokPresentPush must be 96 bytes");
    static_assert(offsetof(MokPresentPush, uvXform) == 0, "layout");
    static_assert(offsetof(MokPresentPush, uvClamp) == 16, "layout");
    static_assert(offsetof(MokPresentPush, texel) == 32, "layout");
    static_assert(offsetof(MokPresentPush, texSize) == 40, "layout");
    static_assert(offsetof(MokPresentPush, ratio) == 48, "layout");
    static_assert(offsetof(MokPresentPush, sharpness) == 56, "layout");
    static_assert(offsetof(MokPresentPush, smaaMetrics) == 64, "layout");
    static_assert(offsetof(MokPresentPush, paperScale) == 80, "layout");
    static_assert(offsetof(MokPresentPush, peakRatio) == 84, "layout");
    static_assert(offsetof(MokPresentPush, knee) == 88, "layout");
    static_assert(offsetof(MokPresentPush, srgb) == 92, "layout");

    // Same numbers as setPassUniforms(): sampling the w x h picture in the top-left of a
    // texW x texH texture, drawn over the whole viewport.
    inline void fillPassPush(MokPresentPush &p, int texW, int texH, int w, int h, float sharp)
    {
        const float tw = static_cast<float>(texW), th = static_cast<float>(texH);
        p.uvXform = PushF4{0.0f, 0.0f, static_cast<float>(w) / tw, static_cast<float>(h) / th};
        p.uvClamp = PushF4{0.5f / tw, 0.5f / th, (static_cast<float>(w) - 0.5f) / tw, (static_cast<float>(h) - 0.5f) / th};
        p.texel = PushF2{1.0f / tw, 1.0f / th};
        p.texSize = PushF2{tw, th};
        p.sharpness = sharp;
    }
}
#else // HLSL

struct MokPresentPush
{
    float4 uvXform;
    float4 uvClamp;
    float2 texel;
    float2 texSize;
    float2 ratio;
    float sharpness;
    float pad0;
    float4 smaaMetrics;
    float paperScale;
    float peakRatio;
    float knee;
    float srgb;
};

[[vk::push_constant]] MokPresentPush pc;

#endif
#endif // MOK_PRESENT_PUSH_H
