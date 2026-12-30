// Fullscreen triangle (no vertex buffer: vkCmdDraw(cmd, 3, 1, 0, 0)). The viewport is the GL
// DrawTexturePro destination rectangle; uv spans the source rectangle via pc.uvXform.
// Vulkan clip space has y pointing down, so base (0,0) is the viewport's top-left corner and the
// image row 0 (top) is sampled there: no GL-style negative-height flips.
#include "present_common.hlsli"

VsOut main(uint id : SV_VertexID)
{
    const float2 base = float2((id << 1) & 2, id & 2); // (0,0) (2,0) (0,2)
    VsOut o;
    o.pos = float4(base * 2.0 - 1.0, 0.0, 1.0);
    o.uv = pc.uvXform.xy + base * pc.uvXform.zw;
    return o;
}
