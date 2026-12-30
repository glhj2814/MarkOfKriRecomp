// Plain copy: GL DrawTexturePro without a shader (raylib default shader, WHITE tint).
// Filtering (bilinear "smooth" / point "sharp pixels") comes from the bound srcSampler.
// Alpha is written as 1: the Vulkan passes run without blending (see parity notes).
#include "present_common.hlsli"

float4 main(VsOut i) : SV_Target0
{
    return float4(Tex0(i.uv).rgb, 1.0);
}
