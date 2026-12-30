// Shared declarations for the generic presentation passes (not SMAA). See present_push.h.
#ifndef MOK_PRESENT_COMMON_HLSLI
#define MOK_PRESENT_COMMON_HLSLI
#include "present_push.h"

[[vk::binding(MOK_PRESENT_BINDING_SAMPLER, 0)]] SamplerState srcSampler;
[[vk::binding(MOK_PRESENT_BINDING_TEXTURE0, 0)]] Texture2D<float4> texture0;

struct VsOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0; // GL fragTexCoord
};

// GLSL texture(): no mip chain on these targets, so level 0 is what GL samples too.
float4 Tex0(float2 uv) { return texture0.SampleLevel(srcSampler, uv, 0.0); }
#endif
