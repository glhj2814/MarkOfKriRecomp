// SMAA pass 2: blending weight calculation. edgesTex = pass-1 target, areaTex/searchTex = the
// lookup tables from AreaTex.h (R8G8_UNORM 160x560) and SearchTex.h (R8_UNORM 64x16), uploaded
// row 0 first (no flip). Output: RGBA8 weights target, cleared to 0 before the pass.
#include "smaa_common.hlsli"

[[vk::binding(MOK_SMAA_BINDING_TEX0, 0)]] Texture2D edgesTex;
[[vk::binding(MOK_SMAA_BINDING_TEX1, 0)]] Texture2D areaTex;
[[vk::binding(MOK_SMAA_BINDING_TEX2, 0)]] Texture2D searchTex;

struct WeightV2P
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float2 texcoord : TEXCOORD0;
    [[vk::location(1)]] float2 pixcoord : TEXCOORD1;
    [[vk::location(2)]] float4 offset[3] : TEXCOORD2;
};

WeightV2P VSMain(uint id : SV_VertexID)
{
    WeightV2P o;
    o.pos = MokSmaaFullscreen(id, o.texcoord);
    SMAABlendingWeightCalculationVS(o.texcoord, o.pixcoord, o.offset);
    return o;
}

float4 PSMain(WeightV2P i) : SV_Target0
{
    return SMAABlendingWeightCalculationPS(i.texcoord, i.pixcoord, i.offset, edgesTex, areaTex, searchTex, float4(0.0, 0.0, 0.0, 0.0));
}
