// SMAA pass 3: neighbourhood blending. colorTex = the picture copy, blendTex = pass-2 weights.
// Output: the anti-aliased picture (GL g_passTarget[1]), alpha forced to 1 like the GL pass.
#include "smaa_common.hlsli"

[[vk::binding(MOK_SMAA_BINDING_TEX0, 0)]] Texture2D colorTex;
[[vk::binding(MOK_SMAA_BINDING_TEX1, 0)]] Texture2D blendTex;

struct BlendV2P
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float2 texcoord : TEXCOORD0;
    [[vk::location(1)]] float4 offset : TEXCOORD1;
};

BlendV2P VSMain(uint id : SV_VertexID)
{
    BlendV2P o;
    o.pos = MokSmaaFullscreen(id, o.texcoord);
    SMAANeighborhoodBlendingVS(o.texcoord, o.offset);
    return o;
}

float4 PSMain(BlendV2P i) : SV_Target0
{
    return float4(SMAANeighborhoodBlendingPS(i.texcoord, i.offset, colorTex, blendTex).rgb, 1.0);
}
