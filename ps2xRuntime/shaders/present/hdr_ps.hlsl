// SDR composite (gamma 2.2 or sRGB as shown on an SDR screen) -> scRGB (linear, 1.0 = 80 nits) for
// an R16G16B16A16_SFLOAT swapchain in VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT. Port of kHdrFs.
// Below the knee everything stays at paper white; brighter parts are lifted towards the peak,
// keeping their hue. Bind a POINT srcSampler (GL composite uses TEXTURE_FILTER_POINT).
#include "present_common.hlsli"

static const uint kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

float bayer(float2 p)
{
    const uint2 i = uint2(p) & 3u; // p = SV_Position.xy >= 0, so this equals GLSL mod(p, 4.0)
    return (float(kBayer[i.y * 4u + i.x]) + 0.5) / 16.0;
}

float4 main(VsOut i) : SV_Target0
{
    float3 c = Tex0(i.uv).rgb;
    c = saturate(c + (bayer(i.pos.xy) - 0.5) / 255.0);
    float3 lin;
    if (pc.srgb > 0.5)
        lin = lerp(c / 12.92, pow((c + 0.055) / 1.055, float3(2.4, 2.4, 2.4)), step(float3(0.04045, 0.04045, 0.04045), c));
    else
        lin = pow(c, float3(2.2, 2.2, 2.2));
    float y = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float t = saturate((y - pc.knee) / (1.0 - pc.knee));
    float3 o = lin * (1.0 + (pc.peakRatio - 1.0) * t * t);
    o *= min(1.0, pc.peakRatio / max(max(o.r, o.g), max(o.b, 1e-6)));
    return float4(o * pc.paperScale, 1.0);
}
