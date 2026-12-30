// Catmull-Rom bicubic (16 taps at texel centres). Port of kBicubicFs.
// Bind a POINT srcSampler (GL sets TEXTURE_FILTER_POINT for this pass).
#include "present_common.hlsli"

float3 T(float2 p) { return Tex0(clamp((p + 0.5) / pc.texSize, pc.uvClamp.xy, pc.uvClamp.zw)).rgb; }

float4 main(VsOut i) : SV_Target0
{
    float2 p = i.uv * pc.texSize - 0.5;
    float2 ip = floor(p);
    float2 f = p - ip;
    float2 wx[4];
    wx[0] = f * (-0.5 + f * (1.0 - 0.5 * f));
    wx[1] = 1.0 + f * f * (-2.5 + 1.5 * f);
    wx[2] = f * (0.5 + f * (2.0 - 1.5 * f));
    wx[3] = f * f * (-0.5 + 0.5 * f);
    float3 sum = float3(0.0, 0.0, 0.0);
    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
            sum += T(ip + float2(float(x - 1), float(y - 1))) * (wx[x].x * wx[y].y);
    return float4(saturate(sum), 1.0);
}
