// Ray traced ambient occlusion, shadows and water reflections for the GS renderer (gs_vk_rt.inl). Compiled by tools/gs_vk_rt_shaders.py into gs_vk_rt_spirv.h.
// Passes: TRACE (occlusion) or SHADOW, then BLUR, on a grid of 2x2 points per PS2 pixel, APPLY on every pixel of the higher-resolution picture.
// Water: REFLECT on the same grid, COMPOSE on every pixel.
struct Push
{
    uint scale, fbp, fbw, fpsm;
    uint zbp, zpsm, x0, y0;
    uint w, h, debug, known; // known: g_surface is this picture's
    float2 focal, centre;
    float zA, zB, radius, strength; // z = zA + zB / distance
    float3 toLight; uint bodyStart; // triangles from this one on are characters, those before it the world
    uint casters; float spread, reach, world; // shadows: size of the light, how far away the world still casts one, how dark
    // Water: toLight is up, spread how rough it is, reach how far it mirrors, strength how much.
};
[[vk::push_constant]] Push g;

[[vk::binding(0)]] RaytracingAccelerationStructure g_scene;
[[vk::binding(1)]] ByteAddressBuffer g_verts; // float3 per corner, seen from the camera
[[vk::binding(2)]] ByteAddressBuffer g_swz;
[[vk::binding(3)]] RWByteAddressBuffer g_planes;
[[vk::binding(4)]] RWStructuredBuffer<uint2> g_a; // distance; occlusion 8 bits, normal 2 x 12 bits
[[vk::binding(5)]] RWStructuredBuffer<uint2> g_b; // distance; occlusion (float)
[[vk::binding(7)]] RWStructuredBuffer<uint2> g_surface; // what TRACE saw for SHADOW: the depth buffer's distance; 1 + the triangle there, 0: none

struct Caster { float3 light; uint first; float3 axis; uint last; }; // a character's own shadow mesh: its light, its triangles
#ifdef REFLECT
[[vk::binding(6)]] ByteAddressBuffer g_uv; // float2 per corner of the water: where it is in its texture
#else
[[vk::binding(6)]] StructuredBuffer<Caster> g_casters;
#endif

static const uint kPoints = 2u; // per PS2 pixel and axis

uint swz(uint index)
{
    uint v = g_swz.Load((index >> 1) << 2);
    return (index & 1u) != 0u ? v >> 16 : v & 0xFFFFu;
}
// As pixelAddr in gs_gpu_raster.cpp (64 pixels a page wide); byte offset within one plane.
uint address(uint table, uint phLog, uint bytesLog, uint block, uint x, uint y)
{
    uint page = (block >> 5) + (y >> phLog) * g.fbw + (x >> 6);
    uint idx = ((((block & 31u) << phLog) + (y & ((1u << phLog) - 1u))) << 6) + (x & 63u);
    return (((page << (6u + phLog)) + swz(table + idx)) << bytesLog) & 0x3FFFFFu;
}
// p: pixel of the higher-resolution picture (within the scissor).
uint planeOf(uint2 p) { uint2 part = p % g.scale; return (part.y * g.scale + part.x) * 0x400000u; }
float distanceAt(uint2 p) // 0: nothing drawn there, or the sky
{
    uint2 px = p / g.scale + uint2(g.x0, g.y0);
    uint z;
    if (g.zpsm == 48u || g.zpsm == 49u)
    {
        z = g_planes.Load(planeOf(p) + address(65536u, 5u, 2u, g.zbp, px.x, px.y));
        z = g.zpsm == 49u ? z & 0xFFFFFFu : z;
    }
    else
    {
        uint o = address(g.zpsm == 50u ? 393216u : 524288u, 6u, 1u, g.zbp, px.x, px.y);
        z = g_planes.Load(planeOf(p) + (o & ~3u));
        z = (o & 2u) != 0u ? z >> 16 : z & 0xFFFFu;
    }
    float q = ((float)z - g.zA) / g.zB;
    return z < 4u || q <= 0.0f ? 0.0f : 1.0f / q;
}
float3 direction(uint2 p) // z = 1: times the distance gives the place
{
    float2 s = (float2(p) + 0.5f) / (float)g.scale + float2(g.x0, g.y0);
    return float3((s - g.centre) / g.focal, 1.0f);
}
uint2 pixelOf(uint2 point_) { return min(uint2((float2(point_) + 0.5f) * (float)g.scale / (float)kPoints), uint2(g.w, g.h) * g.scale - 1u); }

uint packNormal(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 o = n.z >= 0.0f ? n.xy : (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    uint2 u = uint2(saturate(o * 0.5f + 0.5f) * 4095.0f + 0.5f);
    return u.x | u.y << 12;
}
float3 unpackNormal(uint v)
{
    float2 o = float2(v & 4095u, (v >> 12) & 4095u) / 4095.0f * 2.0f - 1.0f;
    float3 n = float3(o, 1.0f - abs(o.x) - abs(o.y));
    if (n.z < 0.0f)
        n.xy = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    return normalize(n);
}

#if defined(TRACE) || defined(SHADOW) || defined(REFLECT)
static const uint kRays = 2u;
static const uint kOrder[16] = {0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u};
#endif

#ifdef TRACE
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size = uint2(g.w, g.h) * kPoints;
    if (any(id.xy >= size))
        return;
    uint2 p = pixelOf(id.xy);
    float w = distanceAt(p);
    uint index = id.y * size.x + id.x;
    const uint kOpen = 255u << 24;
    // Too far away for the effect to cover a pixel: open.
    if (w == 0.0f || g.radius * g.focal.x < w * 0.75f)
    {
        g_surface[index] = 0xFFFFFFFFu; // not looked for
        g_a[index] = uint2(asuint(w), kOpen);
        return;
    }
    // The surface: the triangle the depth buffer has here. None (a leaf, something drawn another way): no shading.
    float3 dir = direction(p);
    RayDesc ray;
    ray.Origin = 0.0f;
    ray.Direction = dir;
    ray.TMin = w * 0.97f - 0.01f;
    ray.TMax = w * 1.03f + 0.01f;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> eye;
    eye.TraceRayInline(g_scene, RAY_FLAG_NONE, 0xFFu, ray);
    eye.Proceed();
    if (eye.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        g_a[index] = uint2(asuint(w), kOpen);
        g_surface[index] = uint2(asuint(w), 0u);
        return;
    }
    g_surface[index] = uint2(asuint(w), eye.CommittedPrimitiveIndex() + 1u);
    w = eye.CommittedRayT();
    uint at = eye.CommittedPrimitiveIndex() * 36u;
    float3 a = asfloat(g_verts.Load3(at)), b = asfloat(g_verts.Load3(at + 12u)), c = asfloat(g_verts.Load3(at + 24u));
    float3 n = normalize(cross(b - a, c - a));
    n = dot(n, dir) > 0.0f ? -n : n;
    float3 t = normalize(abs(n.y) < 0.9f ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0))), s = cross(n, t);

    ray.Origin = dir * w + n * (0.002f * w + 0.002f);
    ray.TMin = 0.0f;
    ray.TMax = g.radius;
    uint cell = kOrder[(id.y & 3u) * 4u + (id.x & 3u)];
    float hidden = 0.0f;
    for (uint k = 0u; k < kRays; ++k)
    {
        // 16 x kRays directions spread over the half sphere, each point of a 4x4 block taking its own; BLUR adds them up.
        uint i = k * 16u + cell;
        float u = ((float)i + 0.5f) / (16.0f * (float)kRays), v = frac((float)i * 0.61803399f) * 6.2831853f;
        float r = sqrt(u);
        ray.Direction = normalize(t * (r * cos(v)) + s * (r * sin(v)) + n * sqrt(1.0f - u));
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(g_scene, RAY_FLAG_NONE, 0xFFu, ray);
        q.Proceed();
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            hidden += 1.0f - q.CommittedRayT() / g.radius; // the nearer, the darker; nothing pops in at the radius
    }
    g_a[index] = uint2(asuint(w), uint(saturate(1.0f - hidden / (float)kRays) * 255.0f + 0.5f) << 24 | packNormal(n));
}
#endif

#if defined(REFLECT) || defined(COMPOSE) || defined(SHADOW)
// How far away water can be and still lie clearly in front of what is at distance w (0: nothing there).
float beforeIt(float w) { return w == 0.0f ? 1.0e4f : w - w * w * 0.6f / g.zB; } // the depth's rounding
#endif

#if defined(SHADOW) || defined(REFLECT)
// 1 well inside the picture, 0 at its edges and beyond.
float inView(float3 at)
{
    float2 edge = abs(at.xy) * g.focal * 2.0f / (float2(g.w, g.h) * max(at.z, 0.001f));
    return at.z > 0.0f ? saturate((1.0f - max(edge.x, edge.y)) * 5.0f) : 0.0f;
}
#endif

#ifdef SHADOW

// Rays towards the light the game's own character shadows are cast by.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size = uint2(g.w, g.h) * kPoints;
    if (any(id.xy >= size))
        return;
    uint2 p = pixelOf(id.xy);
    float w = distanceAt(p);
    uint index = id.y * size.x + id.x;
    g_a[index] = uint2(asuint(w), 255u << 24);
    if (w == 0.0f)
        return;
    float3 dir = direction(p);
    RayDesc ray;
    ray.Origin = 0.0f;
    ray.Direction = dir;
    ray.TMin = w * 0.97f - 0.01f;
    ray.TMax = w * 1.03f + 0.01f;
    uint2 seen = g.known != 0u ? g_surface[index] : 0xFFFFFFFFu;
    if (seen.x != asuint(w) || seen.y == 0xFFFFFFFFu)
    {
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> eye;
        eye.TraceRayInline(g_scene, RAY_FLAG_NONE, 1u, ray);
        eye.Proceed();
        seen.y = eye.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? eye.CommittedPrimitiveIndex() + 1u : 0u;
    }
    if (seen.y == 0u)
        return;
    bool body = seen.y - 1u >= g.bodyStart;
    uint at = (seen.y - 1u) * 36u;
    float3 a = asfloat(g_verts.Load3(at)), b = asfloat(g_verts.Load3(at + 12u)), c = asfloat(g_verts.Load3(at + 24u));
    float3 n = cross(b - a, c - a);
    w = dot(a, n) / dot(dir, n); // where the ray meets the triangle
    n = normalize(n);
    n = dot(n, dir) > 0.0f ? -n : n;
    float3 at3 = dir * w, off = n * (0.002f * w + (body ? 0.04f : 0.004f));
    // What faces away from the light is dark in the game's own colours already.
    float facing = smoothstep(0.0f, 0.35f, dot(n, g.toLight));
    // Under water: characters shade the water, where the game puts their shadows too; the world's shadows on its bed are not for us to see.
    ray.TMin = 0.01f;
    ray.TMax = beforeIt(distanceAt(p));
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> sheet;
    sheet.TraceRayInline(g_scene, RAY_FLAG_NONE, 4u, ray);
    sheet.Proceed();
    bool wet = sheet.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    if (wet)
    {
        at3 = dir * sheet.CommittedRayT();
        off = 0.0f;
        facing = 1.0f;
        body = false;
    }
    float hidden = 0.0f;
    if (facing > 0.0f)
    {
        ray.Origin = at3 + off;
        float3 t = normalize(cross(g.toLight, float3(0.3f, 0.1f, 1.0f))), s = cross(g.toLight, t);
        uint cell = kOrder[(id.y & 3u) * 4u + (id.x & 3u)];
        for (uint k = 0u; k < kRays; ++k)
        {
            uint i = k * 16u + cell;
            float r = sqrt(((float)i + 0.5f) / (16.0f * (float)kRays)) * g.spread, v = frac((float)i * 0.61803399f) * 6.2831853f;
            float3 jitter = t * (r * cos(v)) + s * (r * sin(v));
            float dark = 0.0f;
            ray.Direction = g.toLight + jitter;
            ray.TMin = 0.0f;
            ray.TMax = g.reach;
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
            q.TraceRayInline(g_scene, RAY_FLAG_NONE, 1u, ray);
            q.Proceed();
            if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT && !wet)
                // A character shades itself with what is seen of it; the world gets its complete shadow mesh below.
                // What casts these shadows can leave the view: they fade as it nears the edge, and with their length. The same for characters:
                // some of the world (the tavern's beams) is drawn like them.
                dark = q.CommittedPrimitiveIndex() >= g.bodyStart && !body
                           ? 0.0f
                           : g.world * saturate(2.0f - 2.0f * q.CommittedRayT() / g.reach) * inView(ray.Origin + ray.Direction * q.CommittedRayT());
            for (uint m = 0u; m < g.casters && !body && dark < 1.0f; ++m)
            {
                Caster who = g_casters[m];
                float3 to = who.light - at3;
                float along = -dot(to, who.axis);
                if (along < 14.0f || dot(to, to) - along * along > 0.09f * along * along) // outside its own picture
                    continue;
                ray.Direction = to / along + jitter;
                ray.TMax = along;
                RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> one;
                one.TraceRayInline(g_scene, RAY_FLAG_NONE, 2u, ray);
                while (one.Proceed())
                    if (one.CandidatePrimitiveIndex() >= who.first && one.CandidatePrimitiveIndex() < who.last)
                    {
                        dark = 1.0f;
                        one.Abort();
                    }
            }
            hidden += dark;
        }
        hidden *= facing / (float)kRays;
    }
    g_a[index] = uint2(asuint(w), uint(saturate(1.0f - hidden) * 255.0f + 0.5f) << 24 | packNormal(n));
}
#endif

#ifdef BLUR
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 size = int2(uint2(g.w, g.h) * kPoints);
    if (any(int2(id.xy) >= size))
        return;
    uint index = id.y * size.x + id.x;
    uint2 mid = g_a[index];
    float w = asfloat(mid.x);
    uint bits = mid.y & 0xFFFFFFu;
    if (w == 0.0f || bits == 0u)
    {
        g_b[index] = uint2(mid.x, asuint((float)(mid.y >> 24) / 255.0f));
        return;
    }
    float3 n = unpackNormal(bits), at = direction(pixelOf(id.xy)) * w;
    float sum = 0.0f, total = 0.0f;
    // One whole 4x4 block of directions around the point (the outer ones count half), as long as it is the same surface.
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x)
        {
            int2 o = int2(id.xy) + int2(x, y);
            if (any(o < 0) || any(o >= size))
                continue;
            uint2 other = g_a[o.y * size.x + o.x];
            uint otherBits = other.y & 0xFFFFFFu;
            if (otherBits == 0u || dot(unpackNormal(otherBits), n) < 0.7f ||
                abs(dot(direction(pixelOf(uint2(o))) * asfloat(other.x) - at, n)) > g.radius * 0.1f)
                continue;
            float k = (abs(x) == 2 ? 0.5f : 1.0f) * (abs(y) == 2 ? 0.5f : 1.0f);
            sum += k * (float)(other.y >> 24) / 255.0f;
            total += k;
        }
    g_b[index] = uint2(mid.x, asuint(sum / max(total, 1.0e-3f)));
}
#endif

#ifdef APPLY
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size = uint2(g.w, g.h) * kPoints;
    if (any(id.xy >= uint2(g.w, g.h) * g.scale))
        return;
    float w = distanceAt(id.xy);
    if (w == 0.0f && g.debug == 0u)
        return;
    // The four points around the pixel, those at its own distance only.
    float2 f = (float2(id.xy) + 0.5f) * (float)kPoints / (float)g.scale - 0.5f;
    int2 base = int2(floor(f));
    f -= float2(base);
    float sum = 0.0f, total = 0.0f;
    for (uint i = 0u; i < 4u; ++i)
    {
        int2 o = clamp(base + int2(i & 1u, i >> 1), int2(0, 0), int2(size) - 1);
        uint2 v = g_b[o.y * size.x + o.x];
        float k = ((i & 1u) != 0u ? f.x : 1.0f - f.x) * ((i >> 1) != 0u ? f.y : 1.0f - f.y) + 1.0e-3f;
        k *= saturate(1.0f - abs(asfloat(v.x) - w) / (0.08f * w + 1.0e-4f)) + 1.0e-5f;
        sum += k * asfloat(v.y);
        total += k;
    }
    float light = 1.0f - g.strength * (1.0f - sum / total);
    uint2 px = id.xy / g.scale + uint2(g.x0, g.y0);
    uint o = planeOf(id.xy) + address(0u, 5u, 2u, g.fbp, px.x, px.y);
    if (light > 0.998f && g.debug == 0u)
        return;
    uint c = g_planes.Load(o);
    float3 rgb = float3(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u);
    uint3 lit = uint3((g.debug != 0u ? 200.0f : rgb) * light + 0.5f);
    g_planes.Store(o, (c & 0xFF000000u) | lit.x | lit.y << 8 | lit.z << 16);
}
#endif

#ifdef REFLECT
float hash(float2 p) { return frac(sin(dot(p, float2(127.1f, 311.7f))) * 43758.5453f); }
float bumps(float2 p) // smooth noise, repeats every 64 as the texture does every 1
{
    float2 i = floor(p), f = p - i;
    f = f * f * (3.0f - 2.0f * f);
    float2 a = i - 64.0f * floor(i / 64.0f), b = i + 1.0f - 64.0f * floor((i + 1.0f) / 64.0f);
    return lerp(lerp(hash(a), hash(float2(b.x, a.y)), f.x), lerp(hash(float2(a.x, b.y)), hash(b), f.x), f.y);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size = uint2(g.w, g.h) * kPoints;
    if (any(id.xy >= size))
        return;
    uint2 p = pixelOf(id.xy);
    uint index = id.y * size.x + id.x;
    float w = distanceAt(p);
    g_a[index] = 0u; // no water
    float3 dir = direction(p);
    RayDesc ray;
    ray.Origin = 0.0f;
    ray.Direction = dir;
    ray.TMin = 0.01f;
    ray.TMax = beforeIt(w); // the water leaves the depth alone: there it is that of the ground under it
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> eye;
    eye.TraceRayInline(g_scene, RAY_FLAG_NONE, 2u, ray);
    eye.Proceed();
    if (eye.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return;
    w = eye.CommittedRayT();
    g_a[index] = uint2(asuint(w), 0u); // water that mirrors nothing yet

    uint at = eye.CommittedPrimitiveIndex() * 24u;
    float2 c = eye.CommittedTriangleBarycentrics(), t0 = asfloat(g_uv.Load2(at)), t1 = asfloat(g_uv.Load2(at + 8u)), t2 = asfloat(g_uv.Load2(at + 16u));
    float2 uv = (t0 + (t1 - t0) * c.x + (t2 - t0) * c.y) * 16.0f;
    float3 up = g.toLight, side = normalize(cross(up, float3(0.0f, 0.0f, 1.0f))), ahead = cross(side, up);
    float2 tilt = float2(bumps(uv) + bumps(uv * 2.0f + 17.0f) * 0.5f, bumps(uv + 31.0f) + bumps(uv * 2.0f + 47.0f) * 0.5f) - 0.75f;
    // A touch of roughness, spread over 4x4 points that COMPOSE smooths again.
    uint cell = kOrder[(id.y & 3u) * 4u + (id.x & 3u)];
    tilt += float2(((float)cell + 0.5f) / 16.0f - 0.5f, frac(((float)cell + 0.5f) * 0.61803399f) - 0.5f) * 0.35f;
    float3 view = normalize(dir), n = normalize(up + (side * tilt.x + ahead * tilt.y) * g.spread);
    float3 out_ = reflect(view, n);
    out_ += up * max(0.02f - dot(out_, up), 0.0f); // never into the water
    ray.Origin = dir * w + up * 0.02f;
    ray.Direction = out_;
    ray.TMin = 0.15f; // past leaves that lie on it
    ray.TMax = g.reach;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(g_scene, RAY_FLAG_NONE, 1u, ray);
    q.Proceed();
    bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    float3 there = hit ? ray.Origin + out_ * q.CommittedRayT() : out_ * 1000.0f;
    // Its colour is only known where the picture itself shows it (or shows the sky, for a ray that meets nothing).
    float sure = inView(there);
    if (sure <= 0.0f)
        return;
    float2 s = (there.xy / there.z * g.focal + g.centre - float2(g.x0, g.y0)) * (float)g.scale;
    uint2 o = min(uint2(max(s, 0.0f)), uint2(g.w, g.h) * g.scale - 1u);
    float seen = distanceAt(o);
    if (hit)
        sure *= seen == 0.0f ? 0.0f : saturate(2.0f - abs(seen - there.z) / (0.02f * there.z + 0.05f)) * saturate(3.0f - 3.0f * q.CommittedRayT() / g.reach);
    else
        sure *= seen == 0.0f ? 1.0f : 0.0f;
    float slope = 1.0f - saturate(-dot(view, up)); // more at a flat angle
    sure *= g.strength * (0.25f + 0.75f * slope * slope);
    uint2 px = o / g.scale + uint2(g.x0, g.y0);
    uint rgb = g_planes.Load(planeOf(o) + address(0u, 5u, 2u, g.fbp, px.x, px.y)) & 0xFFFFFFu;
    g_a[index] = uint2(asuint(w), rgb | uint(saturate(sure) * 255.0f + 0.5f) << 24);
}
#endif

#ifdef COMPOSE
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 size = int2(uint2(g.w, g.h) * kPoints);
    if (any(id.xy >= uint2(g.w, g.h) * g.scale))
        return;
    float2 f = (float2(id.xy) + 0.5f) * (float)kPoints / (float)g.scale - 0.5f;
    int2 mid = clamp(int2(floor(f + 0.5f)), int2(0, 0), size - 1);
    if (g_a[mid.y * size.x + mid.x].x == 0u)
        return;
    // The sheet is level, so its distance on this very pixel follows from that on the point.
    float level = dot(g.toLight, direction(pixelOf(uint2(mid)))) * asfloat(g_a[mid.y * size.x + mid.x].x);
    if (level / dot(g.toLight, direction(id.xy)) > beforeIt(distanceAt(id.xy))) // something in front of it, or on it
        return;
    float4 sum = 0.0f;
    float total = 0.0f, found = 0.0f;
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x)
        {
            int2 o = mid + int2(x, y);
            if (any(o < 0) || any(o >= size))
                continue;
            uint2 v = g_a[o.y * size.x + o.x];
            if (v.x == 0u)
                continue;
            float2 d = (float2(o) - f) / 2.6f;
            float k = max(1.0f - dot(d, d), 0.0f), sure = (float)(v.y >> 24) / 255.0f;
            found += 1.0f;
            sum += k * float4(float3(v.y & 255u, (v.y >> 8) & 255u, (v.y >> 16) & 255u) * sure, sure);
            total += k;
        }
    if (total <= 0.0f || sum.w <= 0.002f * total)
        return;
    sum /= total;
    sum *= saturate(found * 0.25f - 0.75f); // not on a lone point: a crack in the ground that shows water
    uint2 px = id.xy / g.scale + uint2(g.x0, g.y0);
    uint o = planeOf(id.xy) + address(0u, 5u, 2u, g.fbp, px.x, px.y), c = g_planes.Load(o);
    uint3 lit = uint3(min(float3(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u) * (1.0f - sum.w) + sum.rgb, 255.0f) + 0.5f);
    g_planes.Store(o, (c & 0xFF000000u) | lit.x | lit.y << 8 | lit.z << 16);
}
#endif
