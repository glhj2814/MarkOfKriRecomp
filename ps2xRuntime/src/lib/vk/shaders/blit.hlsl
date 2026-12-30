// Vulkan presenter blit: one fullscreen-triangle vertex shader plus a pixel shader with two modes.
//   mode 0: SDR copy (RGBA8 sRGB-encoded picture -> B8G8R8A8_UNORM swapchain), nearest or bilinear.
//   mode 1: HDR scRGB mapping, a 1:1 port of kHdrFs (mok_pc_settings.cpp) -> R16G16B16A16_SFLOAT +
//           VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT.
// Default build: the hand-assembled equivalent in blit_spirv.h (gen_blit_spirv.py), because the Windows SDK DXC
// has no SPIR-V codegen. With MOK_DXC_PATH (SPIR-V capable DXC) MokVulkan.cmake compiles this file instead.
// Both use mode/srgb/linearFilter as 0/1 floats and select with lerp (no branches).

struct Push
{
    float2 uvScale;   // source sub-rectangle in normalized texture coordinates
    float2 uvOffset;
    float2 uvClamp;   // max uv (half a texel inside the used area) so bilinear never reads the ring's unused part
    float mode;       // 0 SDR, 1 HDR scRGB
    float srgb;       // HDR: 1 = sRGB curve, 0 = gamma 2.2
    float paperScale; // HDR: paper white nits / 80
    float peakRatio;  // HDR: peak / paper
    float knee;       // HDR: highlight knee (0.55 in the GL path)
    float linearFilter; // 1 bilinear, 0 nearest
};
[[vk::push_constant]] Push pc;

// Two combined image samplers over the same image (binding 0 linear, binding 1 nearest), as in gen_blit_spirv.py.
[[vk::combinedImageSampler]] [[vk::binding(0, 0)]] Texture2D<float4> g_texL;
[[vk::combinedImageSampler]] [[vk::binding(0, 0)]] SamplerState g_linear;
[[vk::combinedImageSampler]] [[vk::binding(1, 0)]] Texture2D<float4> g_texN;
[[vk::combinedImageSampler]] [[vk::binding(1, 0)]] SamplerState g_nearest;

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID)
{
    VSOut o;
    float2 t = float2((id << 1) & 2, id & 2); // (0,0) (2,0) (0,2)
    o.pos = float4(t * float2(2.0, 2.0) - 1.0, 0.0, 1.0); // Vulkan: y down in NDC, so uv (0,0) is top-left
    o.uv = t;
    return o;
}

float bayer(float2 p)
{
    static const int m[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    uint2 i = uint2(p) & 3u;
    return (float(m[i.y * 4 + i.x]) + 0.5) / 16.0;
}

float4 ps_main(VSOut i) : SV_Target0
{
    float2 uv = min(i.uv * pc.uvScale + pc.uvOffset, pc.uvClamp);
    float3 c = lerp(g_texN.SampleLevel(g_nearest, uv, 0).rgb, g_texL.SampleLevel(g_linear, uv, 0).rgb, pc.linearFilter);
    float3 cIn = c;
    c = saturate(c + (bayer(i.pos.xy) - 0.5) / 255.0);
    float3 lin = lerp(pow(c, 2.2), lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)), pc.srgb);
    float y = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float t = saturate((y - pc.knee) / (1.0 - pc.knee));
    float3 o = lin * (1.0 + (pc.peakRatio - 1.0) * t * t);
    o *= min(1.0, pc.peakRatio / max(max(o.r, o.g), max(o.b, 1e-6)));
    return float4(lerp(cIn, o * pc.paperScale, pc.mode), 1.0);
}
