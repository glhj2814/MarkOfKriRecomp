// SMAA pass 1: luma edge detection. colorTex = the picture copy (GL g_passTarget[0]).
// Output: RG8 (or RGBA8) edges target, CLEARED TO 0 before the pass (the pixel stage discards
// pixels without edges, like GL's ClearBackground(BLANK) + draw).
#include "smaa_common.hlsli"

[[vk::binding(MOK_SMAA_BINDING_TEX0, 0)]] Texture2D colorTex;

struct EdgeV2P
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float2 texcoord : TEXCOORD0;
    [[vk::location(1)]] float4 offset[3] : TEXCOORD1;
};

EdgeV2P VSMain(uint id : SV_VertexID)
{
    EdgeV2P o;
    o.pos = MokSmaaFullscreen(id, o.texcoord);
    SMAAEdgeDetectionVS(o.texcoord, o.offset);
    return o;
}

float4 PSMain(EdgeV2P i) : SV_Target0
{
    return float4(SMAALumaEdgeDetectionPS(i.texcoord, i.offset, colorTex), 0.0, 0.0);
}
