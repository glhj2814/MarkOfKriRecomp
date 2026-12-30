// SMAA 1x (Jimenez et al., MIT; third_party/smaa/SMAA.hlsl) for the Vulkan presenter: HLSL 4.1
// path, ULTRA preset, at the PS2 picture's resolution, same settings as the GL passes.
// Each smaa_*.hlsl file holds the vertex (VSMain) and pixel (PSMain) stage of one pass; the
// vertex stage draws the same fullscreen triangle as fullscreen_vs.hlsl over a w x h target.
#ifndef MOK_SMAA_COMMON_HLSLI
#define MOK_SMAA_COMMON_HLSLI
#include "present_push.h"

#define SMAA_HLSL_4_1
#define SMAA_PRESET_ULTRA
#define SMAA_RT_METRICS pc.smaaMetrics
// SMAA.hlsl declares "SamplerState LinearSampler/PointSampler { ... }" (effect-state syntax that DXC
// ignores); they get descriptor bindings 0 and 1 (first free numbers, declaration order). The real
// filter/address state comes from the VkSamplers the C++ side binds there (present_push.h).
#include "../../third_party/smaa/SMAA.hlsl"

// Fullscreen triangle; uv (0,0) = top-left = image row 0, as in Direct3D, which is the orientation
// SMAA.hlsl and AreaTex.h/SearchTex.h are authored for.
float4 MokSmaaFullscreen(uint id, out float2 texcoord)
{
    const float2 base = float2((id << 1) & 2, id & 2);
    texcoord = base;
    return float4(base * 2.0 - 1.0, 0.0, 1.0);
}
#endif
