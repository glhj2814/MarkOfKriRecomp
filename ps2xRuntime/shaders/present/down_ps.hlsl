// Supersampling downsample: averages the footprint of each window pixel (bilinear taps on a
// k x k grid, k = ceil(ratio) clamped to 1..8). Port of kDownFs. Bind a LINEAR srcSampler.
#include "present_common.hlsli"

float4 main(VsOut i) : SV_Target0
{
    const int kx = int(clamp(ceil(pc.ratio.x), 1.0, 8.0));
    const int ky = int(clamp(ceil(pc.ratio.y), 1.0, 8.0));
    float3 sum = float3(0.0, 0.0, 0.0);
    [loop] for (int j = 0; j < ky; ++j)
        [loop] for (int k = 0; k < kx; ++k)
        {
            float2 o = (float2((float(k) + 0.5) / float(kx), (float(j) + 0.5) / float(ky)) - 0.5) * pc.ratio;
            sum += Tex0(clamp(i.uv + o * pc.texel, pc.uvClamp.xy, pc.uvClamp.zw)).rgb;
        }
    return float4(sum / float(kx * ky), 1.0);
}
