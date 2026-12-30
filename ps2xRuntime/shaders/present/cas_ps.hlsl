// AMD FidelityFX CAS (contrast-adaptive sharpening), same-size form. Same as kCasFs.
// Two changes to the original: one strength for all three colours (separate ones left red and green dots along
// edges), and the result stays within 3 steps of what the pixel and its neighbours show, so that an edge gets steeper but
// never a bright or dark line along it (the borders of the ground tiles stood out as squares).
#include "present_common.hlsli"

static float2 g_uv;
float3 S(float2 o) { return Tex0(clamp(g_uv + o * pc.texel, pc.uvClamp.xy, pc.uvClamp.zw)).rgb; }

float4 main(VsOut i) : SV_Target0
{
    g_uv = i.uv;
    float3 a = S(float2(-1.0, -1.0)), b = S(float2(0.0, -1.0)), c = S(float2(1.0, -1.0));
    float3 d = S(float2(-1.0, 0.0)), e = S(float2(0.0, 0.0)), f = S(float2(1.0, 0.0));
    float3 g = S(float2(-1.0, 1.0)), h = S(float2(0.0, 1.0)), k = S(float2(1.0, 1.0));
    float3 mn = min(min(min(d, e), min(f, b)), h);
    float3 mn2 = min(mn, min(min(a, c), min(g, k)));
    mn += mn2;
    float3 mx = max(max(max(d, e), max(f, b)), h);
    float3 mx2 = max(mx, max(max(a, c), max(g, k)));
    mx += mx2;
    float3 lo = min(min(min(d, e), min(f, b)), h), hi = max(max(max(d, e), max(f, b)), h);
    float3 amp = saturate(min(mn, 2.0 - mx) / max(mx, float3(1e-5, 1e-5, 1e-5)));
    float w = sqrt(dot(amp, float3(0.299, 0.587, 0.114))) * (-1.0 / lerp(8.0, 5.0, pc.sharpness));
    float3 outc = (b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w);
    return float4(clamp(outc, lo - 0.012, hi + 0.012), 1.0);
}
