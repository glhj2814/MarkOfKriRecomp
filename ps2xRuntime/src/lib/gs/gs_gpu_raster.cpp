#include "runtime/gs/gs_hires.h"
#include "runtime/gs/gs_gpu_raster.h"
#include "../mok_mem_log.h"
#include "mok_crash_report.h"

#if defined(_WIN32) && (!defined(MOK_RENDERER_D3D11) || MOK_RENDERER_D3D11) // 0: left out, see MOK_RENDERERS in CMakeLists.txt

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <map>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr uint32_t kPageSize = 8192u;
    constexpr uint32_t kPageCount = 512u;
    constexpr uint32_t kVramBytes = kPageSize * kPageCount;
    constexpr uint32_t kTileShift = 4u; // 16x16 pixel tiles, one thread per pixel
    constexpr uint32_t kTilesPerRow = 2048u >> kTileShift;
    constexpr uint32_t kTileCount = kTilesPerRow * kTilesPerRow;
    // Four of these fill the 131072-primitive upload rings exactly, so no batch can make UploadRing grow them: a grown
    // ring and every copy the driver makes of it stay until exit (+220 MB measured for one batch of 65536).
    constexpr uint32_t kMaxBatchPrims = 1u << 15;

    // The shader repeats the CPU rasterizer (gs_cpu_backend.cpp) operation for operation: every float
    // expression is `precise` (no fused multiply-add, no reassociation) and divisions go through double
    // precision, whose single rounding to float equals IEEE float division. Conversions to integers
    // follow x86 (cvttss2si: INT_MIN when out of range; doubles to u32 through a 64-bit truncation).
    const char *const kShaderPart1 = R"HLSL(
struct Prim { uint4 hdr; int4 box; float4 vx; float4 vy; uint4 zlo; uint4 zhi; uint4 col; float4 s; float4 t; float4 q; uint4 uv; float4 aux; float4 aux2; };
struct State { uint4 frame; uint4 zbuf; uint4 pipe; uint4 scissor; uint4 tex; uint4 tex2; uint4 region; };

RWByteAddressBuffer g_vram : register(u0);
ByteAddressBuffer g_swz : register(t0);
StructuredBuffer<Prim> g_prims : register(t1);
StructuredBuffer<State> g_states : register(t2);
StructuredBuffer<uint> g_clut : register(t3);
StructuredBuffer<uint4> g_tiles : register(t4);
StructuredBuffer<uint> g_tilePrims : register(t5);

#define TB_C32 0u
#define TB_Z32 65536u
#define TB_C16 131072u
#define TB_C16S 262144u
#define TB_Z16 393216u
#define TB_Z16S 524288u
#define TB_P8 655360u
#define TB_P4 917504u

#define F_ABE 1u
#define F_PABE 2u
#define F_FBA 4u
#define F_DATEREAD 8u
#define F_FGE 16u
#define F_IIP 32u
#define F_TME 64u
#define F_FST 128u

#ifdef SHADOW
uint texLoad(uint tbase, uint o)
{
    [branch] if (tbase == TBASE_CPU)
        return g_cpuMem.Load(g_bank + o);
    return g_vram.Load(tbase + o);
}
#else
#define TBASE_CPU 0u
#endif

uint swzEntry(uint index)
{
    uint w = g_swz.Load((index >> 1) << 2);
    return (index & 1u) != 0u ? (w >> 16) : (w & 0xFFFFu);
}

// PixelStorageTraits::Address: page * pixels per page + table[block % 32][y % page height][x % page width].
uint pixelAddr(uint tb, uint pwLog, uint phLog, uint block, uint bw, uint x, uint y)
{
    uint page = (block >> 5) + (y >> phLog) * ((bw * 64u) >> pwLog) + (x >> pwLog);
    uint idx = ((((block & 31u) << phLog) + (y & ((1u << phLog) - 1u))) << pwLog) + (x & ((1u << pwLog) - 1u));
    return page * (1u << (pwLog + phLog)) + swzEntry(tb + idx);
}

// How the texture's format is stored, worked out once per primitive (setTexFormat): table, log2 of the page's width and height,
// log2 of the bits per texel, first bit, mask. One read for all formats: a copy per format in every tap made the shader so large
// that the driver ran out of registers and kept values in memory, at half the speed.
static uint g_tfTable = 0u, g_tfPw = 0u, g_tfPh = 0u, g_tfBits = 0u, g_tfFirst = 0u, g_tfMask = 0u;

void texFormat(uint tb, uint pw, uint ph, uint bits, uint first, uint mask)
{
    g_tfTable = tb;
    g_tfPw = pw;
    g_tfPh = ph;
    g_tfBits = bits;
    g_tfFirst = first;
    g_tfMask = mask;
}

void setTexFormat(uint psm)
{
    switch (psm & 0x3Fu)
    {
    case 0u: texFormat(TB_C32, 6u, 5u, 5u, 0u, 0xFFFFFFFFu); break;
    case 1u: texFormat(TB_C32, 6u, 5u, 5u, 0u, 0x00FFFFFFu); break;
    case 2u: texFormat(TB_C16, 6u, 6u, 4u, 0u, 0xFFFFu); break;
    case 10u: texFormat(TB_C16S, 6u, 6u, 4u, 0u, 0xFFFFu); break;
    case 19u: texFormat(TB_P8, 7u, 6u, 3u, 0u, 0xFFu); break;
    case 20u: texFormat(TB_P4, 7u, 7u, 2u, 0u, 0xFu); break;
    case 27u: texFormat(TB_C32, 6u, 5u, 5u, 24u, 0xFFu); break;
    case 36u: texFormat(TB_C32, 6u, 5u, 5u, 24u, 0xFu); break;
    case 44u: texFormat(TB_C32, 6u, 5u, 5u, 28u, 0xFu); break;
    case 48u: texFormat(TB_Z32, 6u, 5u, 5u, 0u, 0xFFFFFFFFu); break;
    case 49u: texFormat(TB_Z32, 6u, 5u, 5u, 0u, 0x00FFFFFFu); break;
    case 50u: texFormat(TB_Z16, 6u, 6u, 4u, 0u, 0xFFFFu); break;
    case 58u: texFormat(TB_Z16S, 6u, 6u, 4u, 0u, 0xFFFFu); break;
    default: texFormat(TB_C32, 6u, 5u, 5u, 0u, 0u); break;
    }
}

uint readTexture(uint bp, uint bw, uint x, uint y, uint tbase)
{
    uint bit = (pixelAddr(g_tfTable, g_tfPw, g_tfPh, bp, bw, x, y) << g_tfBits) + g_tfFirst;
    return (VT_LOAD((bit >> 3) & 0x3FFFFCu) >> (bit & 31u)) & g_tfMask;
}

bool is16(uint psm) { return psm == 2u || psm == 10u || psm == 50u || psm == 58u; }

uint targetOffset(uint psm, uint bp, uint bw, uint x, uint y)
{
    switch (psm)
    {
    case 0u:
    case 1u: return (pixelAddr(TB_C32, 6u, 5u, bp, bw, x, y) << 2) & 0x3FFFFCu;
    case 48u:
    case 49u: return (pixelAddr(TB_Z32, 6u, 5u, bp, bw, x, y) << 2) & 0x3FFFFCu;
    case 2u: return (pixelAddr(TB_C16, 6u, 6u, bp, bw, x, y) << 1) & 0x3FFFFEu;
    case 10u: return (pixelAddr(TB_C16S, 6u, 6u, bp, bw, x, y) << 1) & 0x3FFFFEu;
    case 50u: return (pixelAddr(TB_Z16, 6u, 6u, bp, bw, x, y) << 1) & 0x3FFFFEu;
    case 58u: return (pixelAddr(TB_Z16S, 6u, 6u, bp, bw, x, y) << 1) & 0x3FFFFEu;
    default: return 0u;
    }
}

uint readTarget(uint psm, uint off)
{
    if (psm == 1u || psm == 49u)
        return VR_LOAD(off) & 0x00FFFFFFu;
    if (is16(psm))
    {
        uint w = VR_LOAD(off & ~3u);
        return (off & 2u) != 0u ? (w >> 16) : (w & 0xFFFFu);
    }
    return VR_LOAD(off);
}

void writeTarget(uint psm, uint off, uint value)
{
    if (psm == 1u || psm == 49u)
    {
        VR_STORE(off, (VR_LOAD(off) & 0xFF000000u) | (value & 0x00FFFFFFu));
        return;
    }
    if (is16(psm))
    {
        // The other half of the word belongs to another pixel, possibly another thread's.
        uint sh = (off & 2u) << 3;
        uint word = off & ~3u;
        VR_AND(word, ~(0xFFFFu << sh));
        VR_OR(word, (value & 0xFFFFu) << sh);
        return;
    }
    VR_STORE(off, value);
}

int cvtt(float f) { return abs(f) < 2147483648.0f ? (int)f : asint(0x80000000u); }
// a * b exactly, as the rounded product p and its error e (factors split into 12 bits each).
void twoProd(float a, float b, out float p, out float e)
{
    precise float ah = asfloat(asuint(a) & 0xFFFFF000u), bh = asfloat(asuint(b) & 0xFFFFF000u);
    precise float al = a - ah, bl = b - bh;
    precise float pp = a * b;
    precise float ee = (((ah * bh - pp) + ah * bl) + al * bh) + al * bl;
    p = pp;
    e = ee;
}

// a + b exactly, as the rounded sum s and its error e.
void twoSum(float a, float b, out float s, out float e)
{
    precise float ss = a + b;
    precise float bb = ss - a;
    precise float ee = (a - (ss - bb)) + (b - bb);
    s = ss;
    e = ee;
}

// The correctly rounded quotient, which is what (float)((double)a / (double)b) gives. Consumer GPUs run double precision
// at 1/32 or 1/64 speed, so it is worked out in single precision with the remainder, and in double precision only
// when the remainder does not settle the rounding or the numbers are extreme.
float fdiv(float a, float b)
{
    float aa = abs(a), ab = abs(b);
    [branch] if (aa > 1.0e-12f && aa < 1.0e12f && ab > 1.0e-12f && ab < 1.0e12f)
    {
        precise float q = a / b;
        float p, e;
        twoProd(q, b, p, e);
        precise float r = (a - p) - e;
        precise float c = r / b;
        float ulp = asfloat(asuint(q) & 0x7F800000u) * 1.1920929e-7f;
        float part = abs(c) / ulp;
        if (part < 0.24f)
            return q;
        if (part < 2.0f && abs(part - 0.5f) > 1.0e-3f && abs(part - 0.25f) > 1.0e-3f && abs(part - 1.5f) > 1.0e-3f && (asuint(q) & 0x007FFFFFu) > 4u && (asuint(q) & 0x007FFFFFu) < 0x007FFFF8u)
        {
            precise float better = q + c;
            return better;
        }
    }
    double q = (double)a / (double)b;
    return (float)q;
}
int clampU8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
float fabsQ(float q) { return abs(q) > 1.0e-8f ? q : 1.0f; }

// (u32) of a double as MSVC x64 converts it: the low 32 bits of a truncation to int64.
uint doubleToU32(double d)
{
    double two63 = asdouble(0u, 0x43E00000u);
    double two32 = asdouble(0u, 0x41F00000u);
    if (!(d < two63 && d > -two63))
        return 0u;
    bool neg = d < asdouble(0u, 0u);
    double a = neg ? -d : d;
    if (a >= two32)
    {
        uint hi = (uint)(a / two32);
        a = a - (double)hi * two32;
    }
    uint lo = (uint)a;
    return neg ? (0u - lo) : lo;
}

// The integer part of z0 * w0 + z1 * w1 + z2 * w2 + 0.5, given z2 + 0.5 = base + frac and the exact differences
// d0 = z0 - z2, d1 = z1 - z2, with w2 = (1 - w0) - w1 as rounded. False when single precision with tracked errors cannot
// settle it: next to an integer, or out of range.
bool interpolateZ(float w0, float w1, uint base, float frac, float d0, float d1, out uint z)
{
    float t, e1, w2, e2, p0, r0, p1, r1, s, es;
    twoSum(1.0f, -w0, t, e1);
    twoSum(t, -w1, w2, e2);
    twoProd(w0, d0, p0, r0);
    twoProd(w1, d1, p1, r1);
    twoSum(p0, p1, s, es);
    float k = floor(s);
    precise float f = (((s - k) + frac) + ((es + r0) + r1)) - (float)base * (e1 + e2);
    float kf = floor(f);
    precise float rest = f - kf;
    float whole = k + kf;
    z = base + asuint((int)k) + asuint((int)kf);
    return rest > 1.0e-3f && rest < 0.999f && abs(k) < 1.0e9f && (whole >= 0.0f ? (float)(0xFFFFFFFFu - base) > whole + 512.0f : (float)base > 512.0f - whole);
}

uint rgba5551to8888(uint c)
{
    return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c >> 15) & 1u) << 31);
}

uint rgba8888to5551(uint c)
{
    uint r = (c & 0xFFu) >> 3;
    uint g = ((c >> 8) & 0xFFu) >> 3;
    uint b = ((c >> 16) & 0xFFu) >> 3;
    uint a = ((c >> 24) & 0xFFu) >> 7;
    return r | (g << 5) | (b << 10) | (a << 15);
}

uint applyTexa(uint texa, uint psm, uint texel)
{
    if (psm == 0u)
        return texel;
    uint r = texel & 0xFFu, g = (texel >> 8) & 0xFFu, b = (texel >> 16) & 0xFFu;
    bool rgbZero = r == 0u && g == 0u && b == 0u;
    uint a = (texel >> 24) & 0xFFu;
    uint ta0 = texa & 0xFFu, aem = (texa >> 8) & 1u, ta1 = (texa >> 16) & 0xFFu;
    if (psm == 1u)
        a = (aem != 0u && rgbZero) ? 0u : ta0;
    else if (psm == 2u || psm == 10u)
        a = (a & 0x80u) != 0u ? ta1 : ((aem != 0u && rgbZero) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

uint convertTexel(State st, uint clutBase, uint raw)
{
    if (clutBase != 0xFFFFFFFFu)
        return g_clut[clutBase + (raw & 0xFFu)];
    uint psm = st.tex.z;
    if (psm == 0u || psm == 48u || psm == 1u || psm == 49u)
        return applyTexa(st.tex2.w, psm, raw);
#ifdef FAST
    return raw;
#endif
    if (is16(psm))
        return applyTexa(st.tex2.w, psm, rgba5551to8888(raw & 0xFFFFu));
    return 0xFFFF00FFu;
}
)HLSL";

    const char *const kShaderPart2 = R"HLSL(
struct Axis { int c0; int c1; float frac; };
#ifdef SHADOW
// Texels (umin, vmin, umax, vmax) a bilinear tap may reach while a triangle is drawn; max < min: no limit (setTile).
static int4 g_tile = int4(0, 0, -1, -1);
#endif

int wrapCoord(int c, int size, uint mode, int rmin, int rmax)
{
    switch (mode & 3u)
    {
    case 0u: return asint(asuint(c) & asuint(size - 1));
    case 1u: return c < 0 ? 0 : (c > size - 1 ? size - 1 : c);
    case 2u: return min(max(c, rmin), rmax);
    default: return asint((asuint(c) & asuint(rmin)) | asuint(rmax));
    }
}

Axis prepareAxis(float coord, int size, uint mode, int rmin, int rmax, bool useLinear)
{
    Axis a;
    a.c0 = 0;
    a.c1 = 0;
    a.frac = 0.0f;
    if (!useLinear)
    {
        a.c0 = wrapCoord(cvtt(coord), size, mode, rmin, rmax);
        return a;
    }
    precise float sample = coord - 0.5f;
    int c0 = cvtt(sample);
    if (c0 != asint(0x80000000u) && (float)c0 > sample)
        c0 = c0 - 1;
    precise float fr = sample - (float)c0;
    a.frac = fr;
    a.c0 = wrapCoord(c0, size, mode, rmin, rmax);
    a.c1 = wrapCoord(c0 + 1, size, mode, rmin, rmax);
    return a;
}

#ifdef SHADOW
// Bilinear taps kept inside lo..hi (texels before wrapping).
Axis limitAxis(Axis a, float coord, int size, int lo, int hi)
{
    if (hi < lo)
        return a;
    int c = (int)floor(coord - 0.5f);
    a.c0 = wrapCoord(clamp(c, lo, hi), size, 0u, 0, 0);
    a.c1 = wrapCoord(clamp(c + 1, lo, hi), size, 0u, 0, 0);
    return a;
}
#endif

uint lerpTexels(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    uint o = 0u;
    [unroll] for (uint sh = 0u; sh < 32u; sh += 8u)
    {
        precise float f00 = (float)((c00 >> sh) & 0xFFu);
        precise float f10 = (float)((c10 >> sh) & 0xFFu);
        precise float f01 = (float)((c01 >> sh) & 0xFFu);
        precise float f11 = (float)((c11 >> sh) & 0xFFu);
        precise float top = f00 + (f10 - f00) * fx;
        precise float bottom = f01 + (f11 - f01) * fx;
        precise float value = top + (bottom - top) * fy;
        int tr = cvtt(value);
        precise float fraction = value - (float)tr;
        int r = tr + (fraction >= 0.5f ? 1 : 0);
        r = min(max(r, 0), 255);
        o |= (uint)r << sh;
    }
    return o;
}

uint lerpChannel(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    precise float top = (float)c00 + ((float)c10 - (float)c00) * fx;
    precise float bottom = (float)c01 + ((float)c11 - (float)c01) * fx;
    precise float v = top + (bottom - top) * fy;
    // std::lround: halves away from zero, LONG_MIN when out of range (0 after the clamp).
    if (!(abs(v) < 2147483648.0f))
        return 0u;
    int t = (int)v;
    precise float f = v - (float)t;
    if (f >= 0.5f)
        t = t + 1;
    else if (f <= -0.5f)
        t = t - 1;
    return (uint)clampU8(t);
}

uint sampleTexel(State st, uint clutBase, int u, int v)
{
    return convertTexel(st, clutBase, readTexture(st.tex.x, st.tex.y, (uint)u, (uint)v, TBASE_CPU));
}

#ifdef SHADOW
// Between texels, a see-through texel's colour (black around the game's letters) must not darken its
// neighbours: where source alpha blends the primitive, colours count by their alpha. At the PS2's
// resolution letters sample texel centres only, so the ring this leaves at finer sample grids never showed.
float3 texelRgb(uint c) { return float3((float)(c & 0xFFu), (float)((c >> 8) & 0xFFu), (float)((c >> 16) & 0xFFu)); }

uint fixFringe(State st, uint c00, uint c10, uint c01, uint c11, float fx, float fy, uint plain)
{
    if ((st.pipe.z & F_ABE) == 0u || ((st.pipe.y >> 4) & 3u) != 0u || (st.tex.w & 1u) == 0u)
        return plain;
    float4 a = float4((float)(c00 >> 24), (float)(c10 >> 24), (float)(c01 >> 24), (float)(c11 >> 24));
    if (a.x == a.y && a.x == a.z && a.x == a.w)
        return plain;
    float4 w = a * float4((1.0f - fx) * (1.0f - fy), fx * (1.0f - fy), (1.0f - fx) * fy, fx * fy);
    float sum = w.x + w.y + w.z + w.w;
    if (!(sum > 0.0f))
        return plain;
    float3 rgb = (texelRgb(c00) * w.x + texelRgb(c10) * w.y + texelRgb(c01) * w.z + texelRgb(c11) * w.w) / sum;
    uint3 o = (uint3)min(rgb + 0.5f, 255.0f);
    return o.x | (o.y << 8) | (o.z << 16) | (plain & 0xFF000000u);
}
#define FIX_FRINGE(plain) fixFringe(st, c00, c10, c01, c11, fx, fy, plain)
#else
#define FIX_FRINGE(plain) (plain)
#endif

uint sampleAxes(State st, uint clutBase, Axis u, Axis v)
{
    bool useLinear = ((st.tex.w >> 16) & 1u) != 0u;
    if (!useLinear)
        return sampleTexel(st, clutBase, u.c0, v.c0);
    uint c00 = sampleTexel(st, clutBase, u.c0, v.c0);
    uint c10 = sampleTexel(st, clutBase, u.c1, v.c0);
    uint c01 = sampleTexel(st, clutBase, u.c0, v.c1);
    uint c11 = sampleTexel(st, clutBase, u.c1, v.c1);
    float fx = u.frac;
    float fy = v.frac;
#ifndef FAST
    if (fx >= 0.0f && fx <= 1.0f && fy >= 0.0f && fy <= 1.0f)
#endif
        return FIX_FRINGE(lerpTexels(c00, c10, c01, c11, fx, fy));
#ifndef FAST
    uint o = 0u;
    [unroll] for (uint sh = 0u; sh < 32u; sh += 8u)
        o |= lerpChannel((c00 >> sh) & 0xFFu, (c10 >> sh) & 0xFFu, (c01 >> sh) & 0xFFu, (c11 >> sh) & 0xFFu, fx, fy) << sh;
    return o;
#endif
}

#ifdef SHADOW
int floorDivS(int c, int s) { return (int)floor((float)c / (float)s); } // exact for these small integers

// Sampling a picture the GPU drew at the higher resolution: coordinates on the S-times finer grid,
// each tap from the plane that holds that sub-pixel, so a 1:1 copy reads back exactly what was drawn.
uint hiResTap(State st, uint clutBase, int tu, int tv)
{
    int S = (int)g_scale;
    int nu = floorDivS(tu, S), nv = floorDivS(tv, S);
    int su = tu - nu * S, sv = tv - nv * S;
    nu = wrapCoord(nu, (int)st.tex2.x, st.tex2.z & 3u, (int)st.region.x, (int)st.region.y);
    nv = wrapCoord(nv, (int)st.tex2.y, (st.tex2.z >> 8) & 3u, (int)st.region.z, (int)st.region.w);
    uint tbase = (uint)(sv * S + su) * 0x400000u;
    return convertTexel(st, clutBase, readTexture(st.tex.x, st.tex.y, (uint)nu, (uint)nv, tbase));
}

uint sampleHiRes(State st, uint clutBase, float u, float v)
{
    bool useLinear = ((st.tex.w >> 16) & 1u) != 0u;
    float S = (float)g_scale;
    if (!useLinear)
        return hiResTap(st, clutBase, (int)floor(u * S), (int)floor(v * S));
    float hu = u * S - 0.5f, hv = v * S - 0.5f;
    int cu = (int)floor(hu), cv = (int)floor(hv);
    float fx = hu - (float)cu, fy = hv - (float)cv;
    uint c00 = hiResTap(st, clutBase, cu, cv);
    uint c10 = hiResTap(st, clutBase, cu + 1, cv);
    uint c01 = hiResTap(st, clutBase, cu, cv + 1);
    uint c11 = hiResTap(st, clutBase, cu + 1, cv + 1);
    return lerpTexels(c00, c10, c01, c11, fx, fy);
}
#endif

Axis axisFor(State st, float coord, bool isU)
{
    bool useLinear = ((st.tex.w >> 16) & 1u) != 0u;
#ifdef SHADOW
    if (useLinear && isU)
        return limitAxis(prepareAxis(coord, (int)st.tex2.x, st.tex2.z & 3u, (int)st.region.x, (int)st.region.y, true), coord, (int)st.tex2.x, g_tile.x, g_tile.z);
    if (useLinear)
        return limitAxis(prepareAxis(coord, (int)st.tex2.y, (st.tex2.z >> 8) & 3u, (int)st.region.z, (int)st.region.w, true), coord, (int)st.tex2.y, g_tile.y, g_tile.w);
#endif
    if (isU)
        return prepareAxis(coord, (int)st.tex2.x, st.tex2.z & 3u, (int)st.region.x, (int)st.region.y, useLinear);
    return prepareAxis(coord, (int)st.tex2.y, (st.tex2.z >> 8) & 3u, (int)st.region.z, (int)st.region.w, useLinear);
}

#ifdef SHADOW
// A real branch: "a ? f() : g()" evaluates both sides in HLSL, which ran the hi-res taps for every texel.
uint sampleTexS(State st, uint clut, float u, float v)
{
#ifdef PICTURE
    return sampleHiRes(st, clut, u, v); // every texture this one is given is such a picture
#endif
#ifndef FAST
    [branch] if (g_primHiRes)
        return sampleHiRes(st, clut, u, v);
#endif
    return sampleAxes(st, clut, axisFor(st, u, true), axisFor(st, v, false));
}
#endif

// combineTexture: the vertex colour v (rgba) with the texel, by TFX/TCC.
uint4 combineTexture(uint texw, uint4 v, uint texel)
{
    bool hasA = (texw & 0xFFu) != 0u;
    uint tfx = (texw >> 8) & 0xFFu;
    int tr = (int)(texel & 0xFFu), tg = (int)((texel >> 8) & 0xFFu), tb = (int)((texel >> 16) & 0xFFu), ta = (int)(texel >> 24);
    int vr = (int)v.x, vg = (int)v.y, vb = (int)v.z, va = (int)v.w;
    uint4 o;
    if (tfx == 0u)
    {
        o = uint4(clampU8((tr * vr) >> 7), clampU8((tg * vg) >> 7), clampU8((tb * vb) >> 7), hasA ? clampU8((ta * va) >> 7) : va);
    }
    else if (tfx == 2u)
    {
        o = uint4(clampU8(((tr * vr) >> 7) + va), clampU8(((tg * vg) >> 7) + va), clampU8(((tb * vb) >> 7) + va), hasA ? clampU8(ta + va) : va);
    }
    else if (tfx == 3u)
    {
        o = uint4(clampU8(((tr * vr) >> 7) + va), clampU8(((tg * vg) >> 7) + va), clampU8(((tb * vb) >> 7) + va), hasA ? ta : va);
    }
    else
    {
        o = uint4(tr, tg, tb, hasA ? ta : va);
    }
    return o;
}

bool passesAlphaTest(uint test, uint a)
{
    if ((test & 1u) == 0u)
        return true;
    uint aref = (test >> 4) & 0xFFu;
    switch ((test >> 1) & 7u)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return a < aref;
    case 3u: return a <= aref;
    case 4u: return a == aref;
    case 5u: return a >= aref;
    case 6u: return a > aref;
    default: return a != aref;
    }
}

uint keptBitsFast(uint psm, uint v) { return (psm & 1u) != 0u ? (v & 0x00FFFFFFu) : v; }

int pickRGB(uint sel, int cs, int cd) { return sel == 0u ? cs : (sel == 1u ? cd : 0); }

int blendChannel(uint sel, int cs, int cd, int cAlpha)
{
    return clampU8((((pickRGB(sel & 3u, cs, cd) - pickRGB((sel >> 2) & 3u, cs, cd)) * cAlpha) >> 7) + pickRGB((sel >> 6) & 3u, cs, cd));
}
)HLSL";

    const char *const kShaderPart3 = R"HLSL(
#ifdef FAST
// Nearly everything the game draws is of one kind: triangles in perspective, into one 32- or 24-bit picture with one such depth
// buffer, textures of 8 or 4 bits with a palette or of 32 or 24 bits, and plain rectangles (cleared buffers, fades). This shader
// holds only that: a fifth of the size, and one word of the picture and of the depth read and written per thread. GSVkRaster::FrontFlags
// says what it can draw, FindRuns when it does.
static uint g_frameNow = 0u, g_depthNow = 0u;
static uint g_depthMask = 0xFFFFFFFFu;
static bool g_frameDirty = false, g_depthDirty = false;
uint loadDepth() { return g_depthNow; }
void writePixel(State st, int x, int y, uint z, uint r, uint g, uint b, uint a, uint fog)
{
    if (x < (int)st.scissor.x || x > (int)st.scissor.y || y < (int)st.scissor.z || y > (int)st.scissor.w)
        return;
    uint flags = st.pipe.z, test = st.pipe.x;
    bool keepDepth = st.zbuf.z != 0u;
    if ((flags & F_FGE) != 0u)
    {
        uint inv = 255u - fog;
        r = (((fog * r) >> 8) + ((inv * (st.pipe.w & 0xFFu)) >> 8)) & 0xFFu;
        g = (((fog * g) >> 8) + ((inv * ((st.pipe.w >> 8) & 0xFFu)) >> 8)) & 0xFFu;
        b = (((fog * b) >> 8) + ((inv * ((st.pipe.w >> 16) & 0xFFu)) >> 8)) & 0xFFu;
    }
    if ((test & 1u) != 0u)
    {
        uint method = (test >> 1) & 7u, aref = (test >> 4) & 0xFFu; // 0 never, 1 always, 5 at least, 6 more than
        if (method == 0u || (method != 1u && (method == 5u ? a < aref : a <= aref)))
        {
            if (((test >> 12) & 3u) == 0u)
                return;
            keepDepth = true; // 1: the picture is written all the same, the depth is not
        }
    }
    if ((flags & F_ABE) != 0u)
    {
        uint back = g_frameNow, sel = st.pipe.y;
        int k = (int)(((sel >> 4) & 3u) == 0u ? a : (sel >> 8) & 0xFFu);
        r = (uint)blendChannel(sel, (int)r, (int)(back & 0xFFu), k);
        g = (uint)blendChannel(sel, (int)g, (int)((back >> 8) & 0xFFu), k);
        b = (uint)blendChannel(sel, (int)b, (int)((back >> 16) & 0xFFu), k);
    }
    g_frameNow = keptBitsFast(st.frame.z, r | (g << 8) | (b << 16) | (a << 24));
    g_frameDirty = true;
    if (!keepDepth)
    {
        g_depthNow = z & g_depthMask;
        g_depthDirty = true;
    }
}
uint4 unpackColor(uint c) { return uint4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24); }
#else
// This thread's pixel in the frame and depth buffers. Its values are kept here while the primitives of the batch are
// drawn over it and stored once, when the target changes or the batch ends: a store to memory followed by a load for
// the next layer costs about a microsecond, and crowded pixels have hundreds of layers. No other thread uses the pixel.
struct Target { uint key0; uint key1; uint psm; uint off; uint val; bool have; bool dirty; };
static Target g_f = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u, 0u, false, false };
static Target g_z = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u, 0u, false, false };
static bool g_alias = false; // both are in the same word of memory: nothing is kept

void storeTargets()
{
    if (g_f.dirty)
        writeTarget(g_f.psm, g_f.off, g_f.val);
    if (g_z.dirty)
        writeTarget(g_z.psm, g_z.off, g_z.val);
    g_f.dirty = false;
    g_z.dirty = false;
}

void targetsChanged()
{
    g_f.have = false;
    g_z.have = false;
    g_alias = g_f.key1 != 0xFFFFFFFFu && g_z.key1 != 0xFFFFFFFFu && (g_f.off >> 2) == (g_z.off >> 2);
}

void setFrame(uint bp, uint bw, uint psm, int x, int y)
{
    uint key1 = (bw << 8) | psm;
    [branch] if (bp != g_f.key0 || key1 != g_f.key1)
    {
        storeTargets();
        g_f.key0 = bp;
        g_f.key1 = key1;
        g_f.psm = psm;
        g_f.off = targetOffset(psm, bp, bw, (uint)x, (uint)y);
        targetsChanged();
    }
}

void setDepth(uint bp, uint bw, uint psm, int x, int y)
{
    uint key1 = (bw << 8) | psm;
    [branch] if (bp != g_z.key0 || key1 != g_z.key1)
    {
        storeTargets();
        g_z.key0 = bp;
        g_z.key1 = key1;
        g_z.psm = psm;
        g_z.off = targetOffset(psm, bp, bw, (uint)x, (uint)y);
        targetsChanged();
    }
}

uint keptBits(uint psm, uint v) { return (psm == 1u || psm == 49u) ? (v & 0x00FFFFFFu) : (is16(psm) ? (v & 0xFFFFu) : v); }

uint loadFrame()
{
    [branch] if (!g_f.have)
    {
        g_f.val = readTarget(g_f.psm, g_f.off);
        g_f.have = !g_alias;
    }
    return g_f.val;
}

uint loadDepth()
{
    [branch] if (!g_z.have)
    {
        g_z.val = readTarget(g_z.psm, g_z.off);
        g_z.have = !g_alias;
    }
    return g_z.val;
}

void storeFrame(uint v)
{
    g_f.val = keptBits(g_f.psm, v);
    g_f.dirty = true;
    g_f.have = !g_alias;
    [branch] if (g_alias)
        storeTargets();
}

void storeDepth(uint v)
{
    g_z.val = keptBits(g_z.psm, v);
    g_z.dirty = true;
    g_z.have = !g_alias;
    [branch] if (g_alias)
        storeTargets();
}
// WritePixelFor.
void writePixel(State st, int x, int y, uint z, uint r, uint g, uint b, uint a, uint fog)
{
    if (x < (int)st.scissor.x || x > (int)st.scissor.y || y < (int)st.scissor.z || y > (int)st.scissor.w)
        return;
    uint flags = st.pipe.z;
    if ((flags & F_FGE) != 0u)
    {
        uint inv = 255u - fog;
        r = (((fog * r) >> 8) + ((inv * (st.pipe.w & 0xFFu)) >> 8)) & 0xFFu;
        g = (((fog * g) >> 8) + ((inv * ((st.pipe.w >> 8) & 0xFFu)) >> 8)) & 0xFFu;
        b = (((fog * b) >> 8) + ((inv * ((st.pipe.w >> 16) & 0xFFu)) >> 8)) & 0xFFu;
    }
    uint fbp = st.frame.x, fbw = st.frame.y, fpsm = st.frame.z, fbmsk = st.frame.w;
    uint zbp = st.zbuf.x, zpsm = st.zbuf.y;
    uint test = st.pipe.x;
    bool writeRgb = true, writeAlpha = true, writeDepth = true;
    if (!passesAlphaTest(test, a))
    {
        uint afail = (test >> 12) & 3u;
        if (afail == 1u)
            writeDepth = false;
        else if (afail == 2u)
        {
            writeRgb = false;
            writeAlpha = false;
        }
        else if (afail == 3u)
        {
            writeDepth = false;
            if (fpsm == 0u)
                writeAlpha = false;
        }
        else
        {
            writeRgb = false;
            writeAlpha = false;
            writeDepth = false;
        }
    }
    bool writesFb = writeRgb || writeAlpha;
    if (!writesFb && !writeDepth)
        return;
    bool abe = (flags & F_ABE) != 0u;
    bool preserveDA = writeRgb && !writeAlpha && fpsm == 0u;
    bool frmw = (flags & F_DATEREAD) != 0u || (writesFb && (fbmsk != 0u || abe || preserveDA));
    setFrame(fbp, fbw, fpsm, x, y);
    uint raw = 0u, fbrgba = 0u;
    if (frmw)
    {
        raw = loadFrame();
        fbrgba = raw;
        if (is16(fpsm))
            fbrgba = rgba5551to8888(raw & 0xFFFFu);
        else if (fpsm == 1u)
            fbrgba = fbrgba | 0x80000000u;
    }
    if (((test >> 14) & 1u) != 0u)
    {
        bool datm = ((test >> 15) & 1u) != 0u;
        if (fpsm == 0u && ((((raw >> 31) & 1u) != 0u) != datm))
            return;
        if ((fpsm == 2u || fpsm == 10u) && ((((raw >> 15) & 1u) != 0u) != datm))
            return;
    }
    // The depth was tested before the primitive was shaded (earlyDepth).
    if (writesFb)
    {
        if (abe && !((flags & F_PABE) != 0u && (a & 0x80u) == 0u))
        {
            uint sel = st.pipe.y;
            uint csel = (sel >> 4) & 3u;
            int da = (int)(fbrgba >> 24);
            int cAlpha = csel == 0u ? (int)a : (csel == 1u ? da : (int)((sel >> 8) & 0xFFu));
            r = (uint)blendChannel(sel, (int)r, (int)(fbrgba & 0xFFu), cAlpha);
            g = (uint)blendChannel(sel, (int)g, (int)((fbrgba >> 8) & 0xFFu), cAlpha);
            b = (uint)blendChannel(sel, (int)b, (int)((fbrgba >> 16) & 0xFFu), cAlpha);
        }
        if (writeAlpha && (flags & F_FBA) != 0u)
            a = a | 0x80u;
        uint pixel = r | (g << 8) | (b << 16) | (a << 24);
        if (fbmsk != 0u)
            pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
        if (preserveDA)
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        if (is16(fpsm))
            pixel = rgba8888to5551(pixel);
        storeFrame(pixel);
    }
    if (writeDepth && st.zbuf.z == 0u)
    {
        setDepth(zbp, fbw, zpsm, x, y);
        storeDepth(z);
    }
}

uint4 unpackColor(uint c) { return uint4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24); }

// The depth test, made before the texture is sampled: a pixel that fails it writes nothing at all,
// whatever the alpha and destination tests say, so hidden pixels need no texels.
bool earlyDepth(State st, int x, int y, uint z)
{
    uint ztm = st.zbuf.w;
    if (ztm < 2u)
        return ztm == 1u;
    setDepth(st.zbuf.x, st.frame.y, st.zbuf.y, x, y);
    uint stored = loadDepth();
    return ztm == 2u ? z >= stored : z > stored;
}
#endif // FAST

#ifdef SHADOW
static uint g_foundZ = 0u; // depth of the triangle main() found
// Set by the CPU in hdr.w (GSVkRaster::Queue):
#define P_COVERS 32u     // whatever its texture holds, it replaces colour and depth wherever it passes the depth test
#define P_GEQUAL 64u     // depth test: at least as near
#define P_GREATER 128u   // depth test: nearer
#define P_DEPTH 256u     // may write depth
#define P_ONETARGET 512u // the whole batch draws into one picture and one depth buffer

// Is the sample on the inner side of the edge from a to b? The two triangles that share an edge work out the very
// same number (always from the end that comes first), so exactly one of them takes each sample. Comparing weights
// with a tolerance is not enough: a weight is a distance divided by the triangle's own height, and a sample could
// be too far out for one and still "the neighbour's" for the other, which left dark pinholes along the ground tiles.
bool edgeIn(float ax, float ay, float bx, float by, float px, float py, float wind)
{
    bool swapped = ay > by || (ay == by && ax > bx);
    float4 l = swapped ? float4(bx, by, ax, ay) : float4(ax, ay, bx, by);
    float side = swapped ? -wind : wind;
    precise float e = (l.z - l.x) * (py - l.y) - (l.w - l.y) * (px - l.x);
    return e == 0.0f ? side > 0.0f : e * side > 0.0f;
}

// Depth in single precision: the host stores z2 + 0.5 split into an integer base and a fraction,
// and the other vertices relative to z2 (aux), so z = base + floor(frac + w0*d0 + w1*d1).
uint shadowZ(float4 aux, float w0, float w1)
{
    uint base = asuint(aux.x);
    float k = floor((w0 * aux.y + w1 * aux.z) + aux.w);
    uint z;
    if (k < 0.0f)
    {
        uint u = (uint)min(-k, 4294967040.0f);
        z = u >= base ? 0u : base - u;
    }
    else
    {
        uint u = (uint)min(k, 4294967040.0f);
        z = u > 0xFFFFFFFFu - base ? 0xFFFFFFFFu : base + u;
    }
    return z;
}

#ifdef ANISO
// Texture coordinate (texels) of a triangle at a screen position, for the footprint of a sub-pixel.
float2 triUV(Prim p, State st, float px, float py)
{
    float w0 = (((p.vy.y - p.vy.z) * (px - p.vx.z) + (p.vx.z - p.vx.y) * (py - p.vy.z)) * p.vx.w) * p.vy.w;
    float w1 = (((p.vy.z - p.vy.x) * (px - p.vx.z) + (p.vx.x - p.vx.z) * (py - p.vy.z)) * p.vx.w) * p.vy.w;
    float w2 = (1.0f - w0) - w1;
#ifndef FAST
    if ((st.pipe.z & F_FST) != 0u)
    {
        float fu = (float)(p.uv.x & 0xFFFFu) * w0 + (float)(p.uv.y & 0xFFFFu) * w1 + (float)(p.uv.z & 0xFFFFu) * w2;
        float fv = (float)(p.uv.x >> 16) * w0 + (float)(p.uv.y >> 16) * w1 + (float)(p.uv.z >> 16) * w2;
        return float2(fu, fv) * 0.0625f;
    }
#endif
    float is = p.s.x * w0 + p.s.y * w1 + p.s.z * w2;
    float it = p.t.x * w0 + p.t.y * w1 + p.t.z * w2;
    float iq = p.q.x * w0 + p.q.y * w1 + p.q.z * w2;
    float invQ = 1.0f / fabsQ(iq);
    return float2(is * invQ * (float)st.tex2.x, it * invQ * (float)st.tex2.y);
}

// Anisotropic filtering: up to g_aniso bilinear samples along the longer side of the sub-pixel's
// footprint in the texture (oblique floors and walls). Alpha stays the centre sample's, so alpha
// tests (foliage, fences) cut where they always did.
uint sampleAniso(Prim p, State st, float px, float py, float u, float v)
{
#ifndef FAST
    [branch] if (g_primHiRes)
        return sampleHiRes(st, p.hdr.z, u, v);
#endif
    uint n = 1u;
    float2 axis = float2(0.0f, 0.0f);
    if (g_aniso > 1u && ((st.tex.w >> 16) & 1u) != 0u)
    {
        float h = 1.0f / (float)g_scale;
        float2 c0 = triUV(p, st, px, py);
        float2 dx = triUV(p, st, px + h, py) - c0;
        float2 dy = triUV(p, st, px, py + h) - c0;
        float lx = length(dx), ly = length(dy);
        float big = min(max(lx, ly), 4096.0f), small = max(min(lx, ly), 1.0f);
        n = big > 1.0f ? (uint)clamp(ceil(big / small), 1.0f, (float)g_aniso) : 1u;
        n = n > 1u ? (n | 1u) : 1u; // odd, so the middle tap is the centre sample (its alpha is kept)
        axis = lx >= ly ? dx : dy;
    }
    // One sample is the loop's first turn: a second copy of the sampling code costs registers the shader does not have.
    uint centre = 0u;
    float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [loop] for (uint i = 0u; i < n; ++i)
    {
        float2 q = float2(u, v);
        if (n > 1u)
            q += axis * (((float)i + 0.5f) / (float)n - 0.5f);
        uint c = sampleAxes(st, p.hdr.z, axisFor(st, q.x, true), axisFor(st, q.y, false));
        if (i == n / 2u)
            centre = c;
        acc += (float4)unpackColor(c);
    }
    acc = acc / (float)n + 0.5f;
    uint avg = (uint)acc.x | ((uint)acc.y << 8) | ((uint)acc.z << 16) | (centre & 0xFF000000u);
    return n > 1u ? avg : centre;
}
#define SAMPLE_TRI(p, st, px, py, u, v) sampleAniso(p, st, px, py, u, v)
#else
#define SAMPLE_TRI(p, st, px, py, u, v) SAMPLE_TEX(st, p.hdr.z, u, v)
#endif // ANISO
#else
#define SAMPLE_TRI(p, st, px, py, u, v) SAMPLE_TEX(st, p.hdr.z, u, v)
#endif

#ifdef SHADOW
// A repeating texture that a triangle uses only once must not blend in its opposite edge: half a texel from
// the edge, bilinear filtering wraps around, which at the finer sample grid showed as a thin line of the wrong
// colour (moss from the bottom of a rock texture along the top of the rock).
void setTile(Prim p, State st)
{
    g_tile = int4(0, 0, -1, -1);
    float2 size = float2((float)st.tex2.x, (float)st.tex2.y);
    float3 u, v;
#ifndef FAST
    if ((st.pipe.z & F_FST) != 0u)
    {
        u = (float3)(p.uv.xyz & 0xFFFFu) * 0.0625f;
        v = (float3)(p.uv.xyz >> 16) * 0.0625f;
    }
    else
#endif
    {
        float3 q = max(abs(p.q.xyz), 1.0e-30f);
        u = p.s.xyz / q * size.x;
        v = p.t.xyz / q * size.y;
    }
    float2 lo = float2(min(u.x, min(u.y, u.z)), min(v.x, min(v.y, v.z))) + 0.25f;
    float2 hi = float2(max(u.x, max(u.y, u.z)), max(v.x, max(v.y, v.z))) - 0.25f;
    float2 t0 = floor(lo / size), t1 = floor(hi / size);
    if ((st.tex2.z & 3u) == 0u && t1.x <= t0.x && abs(t0.x) < 4096.0f)
    {
        g_tile.x = (int)(t0.x * size.x);
        g_tile.z = g_tile.x + (int)size.x - 1;
    }
)HLSL" // one literal is too long for Visual Studio 2022
    R"HLSL(    if (((st.tex2.z >> 8) & 3u) == 0u && t1.y <= t0.y && abs(t0.y) < 4096.0f)
    {
        g_tile.y = (int)(t0.y * size.y);
        g_tile.w = g_tile.y + (int)size.y - 1;
    }
}
#endif

void drawTriangle(Prim p, State st, int x, int y)
{
    precise float px = (float)x + PIX_OX;
    precise float py = (float)y + PIX_OY;
    float fx0 = p.vx.x, fx1 = p.vx.y, fx2 = p.vx.z, wind = p.vx.w;
    float fy0 = p.vy.x, fy1 = p.vy.y, fy2 = p.vy.z, inv = p.vy.w;
    precise float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * wind) * inv;
    precise float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * wind) * inv;
    precise float w2 = (1.0f - w0) - w1;
#ifdef SHADOW
    // Samples on an edge two triangles share are drawn by exactly one of them; the native tolerance would
    // draw them twice, which at the finer sample grid showed as a bright seam across blended full-screen quads.
    // main() has already made sure that this triangle takes the sample.
    uint flags = st.pipe.z;
    uint z = g_foundZ;
#ifndef FAST
    [branch] if ((p.hdr.w & P_ONETARGET) == 0u)
    {
        if (!earlyDepth(st, x, y, z))
            return;
    }
#endif
#else
    if (w0 < -1.0e-4f || w1 < -1.0e-4f || w2 < -1.0e-4f)
        return;
    uint flags = st.pipe.z;

    uint z = 0u;
    bool settled = false;
    [branch] if (st.zbuf.w < 2u && (st.zbuf.z != 0u || st.zbuf.w == 0u))
        settled = true; // neither tested nor stored
    else if ((p.hdr.w & 8u) != 0u)
        settled = interpolateZ(w0, w1, asuint(p.aux.x), p.aux.w, p.aux.y, p.aux.z, z);
    [branch] if (!settled)
    {
        precise double zd = (asdouble(p.zlo.x, p.zhi.x) * (double)w0 + asdouble(p.zlo.y, p.zhi.y) * (double)w1) + asdouble(p.zlo.z, p.zhi.z) * (double)w2;
        precise double zh = zd + asdouble(0u, 0x3FE00000u);
        z = doubleToU32(zh);
    }
    if (!earlyDepth(st, x, y, z))
        return;
#endif
)HLSL" // two literals: Visual Studio 2022 rejects one longer than 16380 bytes (C2026)
    R"HLSL(
    uint4 c0 = unpackColor(p.col.x), c1 = unpackColor(p.col.y), c2 = unpackColor(p.col.z);
    uint4 color;
    if ((flags & F_IIP) != 0u)
    {
        precise float4 sum = ((float4)c0 * w0 + (float4)c1 * w1) + (float4)c2 * w2;
        color = uint4(clampU8(cvtt(sum.x)), clampU8(cvtt(sum.y)), clampU8(cvtt(sum.z)), clampU8(cvtt(sum.w)));
    }
    else
    {
        color = c2;
    }
    if ((flags & F_TME) != 0u)
    {
        precise float texUf;
        precise float texVf;
#ifndef FAST
        if ((flags & F_FST) != 0u)
        {
            precise float fu = ((float)(p.uv.x & 0xFFFFu) * w0 + (float)(p.uv.y & 0xFFFFu) * w1) + (float)(p.uv.z & 0xFFFFu) * w2;
            precise float fv = ((float)(p.uv.x >> 16) * w0 + (float)(p.uv.y >> 16) * w1) + (float)(p.uv.z >> 16) * w2;
            uint iu = asuint(cvtt(fu)) & 0xFFFFu;
            uint iv = asuint(cvtt(fv)) & 0xFFFFu;
            texUf = (float)iu * 0.0625f;
            texVf = (float)iv * 0.0625f;
        }
        else
#endif
        {
            precise float is = (p.s.x * w0 + p.s.y * w1) + p.s.z * w2;
            precise float it = (p.t.x * w0 + p.t.y * w1) + p.t.z * w2;
            precise float iq = (p.q.x * w0 + p.q.y * w1) + p.q.z * w2;
            precise float invQ = FDIV(1.0f, fabsQ(iq));
            texUf = (is * invQ) * (float)st.tex2.x;
            texVf = (it * invQ) * (float)st.tex2.y;
        }
        setTexFormat(st.tex.z);
#ifdef SHADOW
        setTile(p, st);
#endif
        uint texel = SAMPLE_TRI(p, st, px, py, texUf, texVf);
#ifdef SHADOW
        g_tile = int4(0, 0, -1, -1); // sprites have their own limits
#endif
        color = combineTexture(st.tex.w, color, texel);
    }
    uint f0 = p.col.w & 0xFFu, f1 = (p.col.w >> 8) & 0xFFu, f2 = (p.col.w >> 16) & 0xFFu;
    precise float fogf = ((float)f0 * w0 + (float)f1 * w1) + (float)f2 * w2;
    uint fog = (uint)clampU8(cvtt(fogf));
    writePixel(st, x, y, z, color.x, color.y, color.z, color.w, fog);
}

#ifndef FAST
#ifdef SHADOW
// The game's letters are cut out: every texel is fully there or not at all, so between texels their edges are
// staircases as soon as they are drawn larger than the PS2 did. For such sprites the outline is taken from a
// smooth (cubic B-spline) reading of the cut-out, made firm again, which keeps each letter's size and shape.
// Returns false for anything else (soft edges, all opaque, all clear), which is sampled as usual.
bool sampleCutout(State st, uint clut, float u, float v, float4 rect, out uint texel)
{
    texel = 0u;
    float hu = u - 0.5f, hv = v - 0.5f;
    int cu = (int)floor(hu), cv = (int)floor(hv);
    float fx = hu - (float)cu, fy = hv - (float)cv;
    float4 wx = float4((1.0f - fx) * (1.0f - fx) * (1.0f - fx), 4.0f - 6.0f * fx * fx + 3.0f * fx * fx * fx,
                       1.0f + 3.0f * fx + 3.0f * fx * fx - 3.0f * fx * fx * fx, fx * fx * fx) / 6.0f;
    float4 wy = float4((1.0f - fy) * (1.0f - fy) * (1.0f - fy), 4.0f - 6.0f * fy * fy + 3.0f * fy * fy * fy,
                       1.0f + 3.0f * fy + 3.0f * fy * fy - 3.0f * fy * fy * fy, fy * fy * fy) / 6.0f;
    int4 lim = int4((int)floor(min(rect.x, rect.z)), (int)floor(min(rect.y, rect.w)), (int)ceil(max(rect.x, rect.z)) - 1, (int)ceil(max(rect.y, rect.w)) - 1);
    uint solid = 0u, clear = 0u;
    bool cutout = true;
    float sum = 0.0f;
    float3 rgb = 0.0f;
    [loop] for (int i = 0; i < 16; ++i)
    {
        int tu = clamp(cu + (i & 3) - 1, lim.x, max(lim.z, lim.x));
        int tv = clamp(cv + (i >> 2) - 1, lim.y, max(lim.w, lim.y));
        tu = wrapCoord(tu, (int)st.tex2.x, st.tex2.z & 3u, (int)st.region.x, (int)st.region.y);
        tv = wrapCoord(tv, (int)st.tex2.y, (st.tex2.z >> 8) & 3u, (int)st.region.z, (int)st.region.w);
        uint c = sampleTexel(st, clut, tu, tv);
        uint a = c >> 24;
        if (a == 0u)
        {
            ++clear;
            continue;
        }
        cutout = cutout && (solid == 0u || solid == a);
        solid = a;
        float w = wx[i & 3] * wy[i >> 2];
        sum += w;
        rgb += texelRgb(c) * w;
    }
    if (!cutout || solid == 0u || clear == 0u)
        return false;
    uint3 o = (uint3)min(rgb / max(sum, 1e-6f) + 0.5f, 255.0f);
    uint alpha = (uint)(saturate((sum - 0.5f) * 2.0f + 0.5f) * (float)solid + 0.5f);
    texel = o.x | (o.y << 8) | (o.z << 16) | (alpha << 24);
    return true;
}

bool mayBeCutout(Prim p, State st)
{
    uint psm = st.tex.z;
    return !g_primHiRes && (st.pipe.z & (F_ABE | F_FST)) == (F_ABE | F_FST) && ((st.pipe.y >> 4) & 3u) == 0u && (st.tex.w & 1u) != 0u &&
           ((st.tex.w >> 16) & 1u) != 0u && (psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu) &&
           abs(p.aux.z - p.aux.x) < p.aux2.x * (float)g_scale && abs(p.aux.w - p.aux.y) < p.aux2.y * (float)g_scale;
}
#endif

void drawSprite(Prim p, State st, int x, int y)
{
    uint4 color = unpackColor(p.col.x);
    uint flags = st.pipe.z;
    if ((flags & F_TME) != 0u)
    {
        int ux0 = asint(p.aux2.z), uy0 = asint(p.aux2.w);
        precise float tx = FDIV((float)(x - ux0) + PIX_OX, p.aux2.x);
        precise float ty = FDIV((float)(y - uy0) + PIX_OY, p.aux2.y);
        precise float texUf = p.aux.x + (p.aux.z - p.aux.x) * tx;
        precise float texVf = p.aux.y + (p.aux.w - p.aux.y) * ty;
        if ((flags & F_FST) == 0u)
        {
            float tw = (float)st.tex2.x, th = (float)st.tex2.y;
            texUf = FDIV(texUf, tw) * tw;
            texVf = FDIV(texVf, th) * th;
        }
#ifdef SHADOW
        // Bilinear at sub-pixel positions must not reach past the sprite's texels (seams between strips).
        if (((st.tex.w >> 16) & 1u) != 0u)
        {
            texUf = clamp(texUf, min(p.aux.x, p.aux.z) + 0.5f, max(max(p.aux.x, p.aux.z) - 0.5f, min(p.aux.x, p.aux.z) + 0.5f));
            texVf = clamp(texVf, min(p.aux.y, p.aux.w) + 0.5f, max(max(p.aux.y, p.aux.w) - 0.5f, min(p.aux.y, p.aux.w) + 0.5f));
        }
#endif
        setTexFormat(st.tex.z);
        uint texel = 0u;
#if defined(SHADOW) && !defined(EXP_NOSMOOTHTEXT)
        bool done = false;
        [branch] if (mayBeCutout(p, st))
            done = sampleCutout(st, p.hdr.z, texUf, texVf, p.aux, texel);
        [branch] if (!done)
            texel = SAMPLE_TEX(st, p.hdr.z, texUf, texVf);
#else
        texel = SAMPLE_TEX(st, p.hdr.z, texUf, texVf);
#endif
        color = combineTexture(st.tex.w, color, texel);
    }
    writePixel(st, x, y, p.zlo.x, color.x, color.y, color.z, color.w, p.col.w & 0xFFu);
}

#endif // FAST

#ifndef RESOLVE
// Native: one thread per pixel of a 16x16 tile.
// Higher resolution (SHADOW): one thread per sub-pixel. A tile is 16S x 16S sub-pixels, cut into S x S blocks of 16x16 neighbouring
// sub-pixels (gid.x): one group covers 16/S pixels across, so most of the tile's primitives miss it and are
// skipped once for the whole group, and its threads mostly draw the same primitive. Sub-pixel (i, j) of a
// pixel lives in plane j * S + i.
groupshared uint gs_primIdx[256];
groupshared float4 gs_primX[256];
groupshared float4 gs_primY[256];
#ifdef SHADOW
groupshared float4 gs_primZ[256]; // a triangle's aux; other things: their depth in x
#endif
// Which of the 256 listed primitives' boxes reach each row and each column of the group's pixels (16 x 8 words). A
// pixel's candidates are its row's bits and its column's bits together: no box is tested pixel by pixel.
groupshared uint gs_rows[128];
groupshared uint gs_cols[128];
#define GS_TRIANGLE 0x80000000u

// Can primitive i of the group's list, whose box holds the sample, cover it? Never says no to one that drawTriangle would draw: the
// weights are drawTriangle's own, with ten times its tolerance.
#ifdef SHADOW
#define ID_COVERS 0x40000000u
#define ID_GEQUAL 0x20000000u
#define ID_GREATER 0x10000000u
#define ID_DEPTH 0x08000000u
#define ID_MASK 0x07FFFFFFu
// For each thread, which of the 256 primitives take its sample.
groupshared uint gs_keep[2048];
// Does primitive i take the sample?
bool takes(uint i, int x, int y)
{
    if ((gs_primIdx[i] & GS_TRIANGLE) == 0u)
        return true;
    float4 vx = gs_primX[i], vy = gs_primY[i];
    float px = (float)x + PIX_OX;
    float py = (float)y + PIX_OY;
    // Where a large ground tile meets smaller ones their edges differ by the rounding of the corners. The samples above 4x fall into
    // those gaps (dotted light lines), so what replaces all that is below it reaches 1/16 pixel further there, thin triangles less.
    [branch] if (g_scale > 4u && (gs_primIdx[i] & ID_COVERS) != 0u)
    {
        float most = 0.02f / vy.w;
        float3 dx = vx.zxy - vx.yzx, dy = vy.zxy - vy.yzx;
        float3 e = (dx * (py - vy.yzx) - dy * (px - vx.yzx)) * vx.w;
        return all(e >= -min(max(abs(dx), abs(dy)) * 0.0625f, most));
    }
    if (!edgeIn(vx.y, vy.y, vx.z, vy.z, px, py, vx.w) || !edgeIn(vx.z, vy.z, vx.x, vy.x, px, py, vx.w) || !edgeIn(vx.x, vy.x, vx.y, vy.y, px, py, vx.w))
        return false;
    return true;
}
uint depthOf(uint i, int x, int y)
{
    float4 a = gs_primZ[i];
    if ((gs_primIdx[i] & GS_TRIANGLE) == 0u)
        return asuint(a.x);
    float4 vx = gs_primX[i], vy = gs_primY[i];
    float px = (float)x + PIX_OX;
    float py = (float)y + PIX_OY;
    float w0 = (((vy.y - vy.z) * (px - vx.z) + (vx.z - vx.y) * (py - vy.z)) * vx.w) * vy.w;
    float w1 = (((vy.z - vy.x) * (px - vx.z) + (vx.x - vx.z) * (py - vy.z)) * vx.w) * vy.w;
    return shadowZ(a, w0, w1);
}
// Is something at depth z hidden by what is at depth `stored`?
bool hidden(uint id, uint z, uint stored)
{
    return ((id & ID_GEQUAL) != 0u && z < stored) || ((id & ID_GREATER) != 0u && z <= stored);
}
#else
#define ID_MASK 0x7FFFFFFFu
bool mayCover(uint i, int x, int y)
{
    if ((gs_primIdx[i] & GS_TRIANGLE) == 0u)
        return true;
    float4 vx = gs_primX[i], vy = gs_primY[i];
    precise float px = (float)x + PIX_OX;
    precise float py = (float)y + PIX_OY;
    precise float w0 = (((vy.y - vy.z) * (px - vx.z) + (vx.z - vx.y) * (py - vy.z)) * vx.w) * vy.w;
    precise float w1 = (((vy.z - vy.x) * (px - vx.z) + (vx.x - vx.z) * (py - vy.z)) * vx.w) * vy.w;
    precise float w2 = (1.0f - w0) - w1;
    return !(w0 < -1.0e-3f || w1 < -1.0e-3f || w2 < -1.0e-3f);
}
#endif

// Can the primitive touch the block of pixels x0..x1, y0..y1? Triangles are tested edge by edge against the
// block grown by a pixel, which is far more than the inside test's tolerance.
bool touchesBlock(Prim p, int x0, int y0, int x1, int y1)
{
    if (p.box.x > x1 || p.box.z < x0 || p.box.y > y1 || p.box.w < y0)
        return false;
    if (p.hdr.x != 2u)
        return true;
    float2 lo = float2((float)x0 - 1.0f, (float)y0 - 1.0f), hi = float2((float)x1 + 2.0f, (float)y1 + 2.0f);
    float3 gx = p.vx.w * float3(p.vy.y - p.vy.z, p.vy.z - p.vy.x, p.vy.x - p.vy.y);
    float3 gy = p.vx.w * float3(p.vx.z - p.vx.y, p.vx.x - p.vx.z, p.vx.y - p.vx.x);
    float3 ax = float3(p.vx.z, p.vx.z, p.vx.y), ay = float3(p.vy.z, p.vy.z, p.vy.y);
    float3 e = gx * ((gx > 0.0f ? hi.xxx : lo.xxx) - ax) + gy * ((gy > 0.0f ? hi.yyy : lo.yyy) - ay);
    return !any(e < 0.0f);
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 at : SV_GroupThreadID)
{
    uint t = at.y * 16u + at.x;
    // 32 threads that run in step are 8 x 4 neighbouring pixels rather than two long rows: more of them draw the same triangle.
    uint2 lid = uint2((t & 7u) | ((t >> 5) & 1u) << 3, ((t >> 3) & 3u) | (t >> 6) << 2);
#ifdef SHADOW
    uint S = g_scale;
    uint2 sub = uint2(gid.x % S, gid.x / S) * 16u + lid.xy; // sub-pixel within the tile
    uint2 part = sub % S;
    uint plane = part.y * S + part.x;
    g_rtBase = plane * 0x400000u;
    g_ox = ((float)part.x + 0.5f) / (float)S;
    g_oy = ((float)part.y + 0.5f) / (float)S;
    uint4 tile = g_tiles[gid.y];
    int x = (int)(tile.x + sub.x / S);
    int y = (int)(tile.y + sub.y / S);
    int bx0 = (int)(tile.x + (gid.x % S) * 16u / S), bx1 = (int)(tile.x + ((gid.x % S) * 16u + 15u) / S);
    int by0 = (int)(tile.y + (gid.x / S) * 16u / S), by1 = (int)(tile.y + ((gid.x / S) * 16u + 15u) / S);
#else
    uint4 tile = g_tiles[gid.x];
    int x = (int)(tile.x + lid.x);
    int y = (int)(tile.y + lid.y);
    int bx0 = (int)tile.x, bx1 = bx0 + 15, by0 = (int)tile.y, by1 = by0 + 15;
#endif
    // The tile's primitive indices and boxes, loaded once per group into shared memory (256 at a time):
    // a thread loads a whole primitive only when its pixel is inside the box. The list keeps its order.
#ifdef SHADOW
    // With one picture and one depth buffer for the whole batch, the depth here is known from the start.
#ifdef FAST
    const bool oneTarget = true;
    State first = g_states[g_prims[g_tilePrims[tile.z]].hdr.y];
    uint frameAt = (pixelAddr(TB_C32, 6u, 5u, first.frame.x, first.frame.y, (uint)x, (uint)y) << 2) & 0x3FFFFCu;
    // Depth has 32, 24 or 16 bits; two depths of 16 bits share a word, and the other one may be another thread's.
    uint zpsm = first.zbuf.y;
    bool z16 = zpsm == 50u || zpsm == 58u;
    uint depthAt = z16 ? (pixelAddr(zpsm == 58u ? TB_Z16S : TB_Z16, 6u, 6u, first.zbuf.x, first.frame.y, (uint)x, (uint)y) << 1) & 0x3FFFFEu
                       : (pixelAddr(TB_Z32, 6u, 5u, first.zbuf.x, first.frame.y, (uint)x, (uint)y) << 2) & 0x3FFFFCu;
    uint depthShift = z16 ? (depthAt & 2u) << 3 : 0u;
    depthAt &= ~3u;
    g_depthMask = z16 ? 0xFFFFu : ((zpsm & 1u) != 0u ? 0x00FFFFFFu : 0xFFFFFFFFu);
    uint frameWas = VR_LOAD(frameAt), depthWas = (VR_LOAD(depthAt) >> depthShift) & g_depthMask;
    bool frame24 = (first.frame.z & 1u) != 0u;
    g_frameNow = keptBitsFast(first.frame.z, frameWas);
    g_depthNow = depthWas;
#else
    bool oneTarget = false;
    if (tile.w != 0u)
    {
        uint4 hdr = g_prims[g_tilePrims[tile.z]].hdr;
        oneTarget = (hdr.w & P_ONETARGET) != 0u;
        if (oneTarget)
        {
            State first = g_states[hdr.y];
            setDepth(first.zbuf.x, first.frame.y, first.zbuf.y, x, y);
        }
    }
#endif // FAST
#endif
    for (uint base = 0u; base < tile.w; base += 256u)
    {
        uint n = min(256u, tile.w - base);
        GroupMemoryBarrierWithGroupSync();
        if (t < 128u)
        {
            gs_rows[t] = 0u;
            gs_cols[t] = 0u;
        }
        GroupMemoryBarrierWithGroupSync();
        if (t < n)
        {
            uint id = g_tilePrims[tile.z + base + t];
            Prim c = g_prims[id];
            if (touchesBlock(c, bx0, by0, bx1, by1))
            {
#ifdef SHADOW
                // Without ONETARGET (all or none have it) the other flags mean nothing.
                uint f = oneTarget ? c.hdr.w : 0u;
                gs_primIdx[t] = id | (c.hdr.x == 2u ? GS_TRIANGLE : 0u) | ((f & P_COVERS) != 0u ? ID_COVERS : 0u) | ((f & P_GEQUAL) != 0u ? ID_GEQUAL : 0u) |
                                ((f & P_GREATER) != 0u ? ID_GREATER : 0u) | ((f & P_DEPTH) != 0u ? ID_DEPTH : 0u);
                gs_primZ[t] = c.hdr.x == 2u ? c.aux : float4(asfloat(c.zlo.x), 0.0f, 0.0f, 0.0f);
#else
                gs_primIdx[t] = c.hdr.x == 2u ? (id | GS_TRIANGLE) : id;
#endif
                gs_primX[t] = c.vx;
                gs_primY[t] = c.vy;
                uint bit = 1u << (t & 31u);
                int4 box = c.box;
#ifndef SHADOW
                if (c.hdr.x == 2u)
                    box = max(asint(c.aux2), int4(c.box.xy, -0x7FFFFFFF, -0x7FFFFFFF)); // the pixels whose centre it can reach
                box.zw = min(box.zw, c.box.zw);
#endif
                int k;
)HLSL" // one literal is too long for Visual Studio 2022
    R"HLSL(                [loop] for (k = max(box.y, by0) - by0; k <= min(box.w, by1) - by0; ++k)
                    InterlockedOr(gs_rows[(uint)k * 8u + (t >> 5)], bit);
                [loop] for (k = max(box.x, bx0) - bx0; k <= min(box.z, bx1) - bx0; ++k)
                    InterlockedOr(gs_cols[(uint)k * 8u + (t >> 5)], bit);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        // Each thread first finds the next primitive that covers its own sample, then draws it. Threads run in step,
        // so finding inside the drawing loop made every thread wait for the drawing of every primitive in the tile.
        uint word = 0u, words = (n + 31u) >> 5, row = (uint)(y - by0) * 8u, col = (uint)(x - bx0) * 8u;
        uint bits = gs_rows[row] & gs_cols[col];
#ifdef SHADOW
        // The last primitive sure to replace everything drawn here before it: what comes earlier need not be drawn at all.
        // `top` is never below the depth that the drawing would have reached by then.
        // On the way each thread notes which primitives take its sample (gs_keep), so that no edge is tested twice.
        uint must = 0xFFFFFFFFu; // drawn whatever depth is stored: a clear before it may have been left out
        uint top = 0u;
        [branch] if (oneTarget)
            top = loadDepth();
        [loop] for (uint w = 0u; w < words; ++w)
        {
            uint b = gs_rows[row + w] & gs_cols[col + w], keep = 0u;
            [loop] while (b != 0u)
            {
                uint k = firstbitlow(b), i = (w << 5) + k;
                b &= b - 1u;
                if (!takes(i, x, y))
                    continue;
                keep |= 1u << k;
                uint id = gs_primIdx[i];
                [branch] if ((id & ID_DEPTH) != 0u)
                {
                    uint z = depthOf(i, x, y);
                    if (hidden(id, z, top))
                        continue;
                    // One that asks for no depth and is sure to be drawn sets it, lower or not (a cleared buffer).
                    top = (id & (ID_COVERS | ID_GEQUAL | ID_GREATER)) == ID_COVERS ? z : max(top, z);
                    if ((id & ID_COVERS) != 0u)
                    {
                        must = i;
                        word = w;
                        keep = 1u << k;
                    }
                }
            }
            gs_keep[t * 8u + w] = keep;
        }
        bits = gs_keep[t * 8u + word];
#endif
        [loop] while (true)
        {
            uint found = 0xFFFFFFFFu;
            [loop] while (found == 0xFFFFFFFFu)
            {
                if (bits == 0u)
                {
                    if (++word >= words)
                        break;
#ifdef SHADOW
                    bits = gs_keep[t * 8u + word];
#else
                    bits = gs_rows[row + word] & gs_cols[col + word];
#endif
                    continue;
                }
                uint i = (word << 5) + firstbitlow(bits);
                bits &= bits - 1u;
#ifdef SHADOW
                uint z = depthOf(i, x, y);
                if (!(oneTarget && i != must && hidden(gs_primIdx[i], z, loadDepth())))
                {
                    found = i;
                    g_foundZ = z;
                }
#else
                if (mayCover(i, x, y))
                    found = i;
#endif
            }
            if (found == 0xFFFFFFFFu)
                break;
            Prim p = g_prims[gs_primIdx[found] & ID_MASK];
#ifdef SHADOW
            g_primHiRes = (p.hdr.w & 2u) != 0u;
#endif
            State st = g_states[p.hdr.y];
#ifdef SHADOW
            g_bank = (st.tex2.z >> 16) << 22;
#endif
#ifdef FAST
            [branch] if (p.hdr.x == 2u)
                drawTriangle(p, st, x, y);
            else
            {
                uint4 c = unpackColor(p.col.x); // a plain rectangle
                writePixel(st, x, y, g_foundZ, c.x, c.y, c.z, c.w, p.col.w & 0xFFu);
            }
#else
            if (p.hdr.x == 2u)
                drawTriangle(p, st, x, y);
            else if (!earlyDepth(st, x, y, p.zlo.x))
                continue;
            else if (p.hdr.x == 3u)
                drawSprite(p, st, x, y);
            else
            {
                uint4 c = unpackColor(p.col.x);
                writePixel(st, x, y, p.zlo.x, c.x, c.y, c.z, c.w, p.col.w & 0xFFu);
            }
#endif
        }
    }
#ifdef FAST
    if (g_frameDirty)
        VR_STORE(frameAt, frame24 ? (frameWas & 0xFF000000u) | g_frameNow : g_frameNow);
    if (g_depthDirty)
    {
        if (g_depthMask == 0xFFFFFFFFu)
            VR_STORE(depthAt, g_depthNow);
        else if (g_depthNow != depthWas)
            g_vram.InterlockedXor(g_rtBase + depthAt, (g_depthNow ^ depthWas) << depthShift); // no other thread changes these bits
    }
#else
    storeTargets();
#endif
}
#endif

#ifdef RESOLVE
// The displayed buffer at S times the resolution: output pixel (X, Y) is sub-pixel (X % S, Y % S)
// of PS2 pixel (X / S, Y / S), converted to RGBA8 as CopyFrameToHostRgba does (alpha opaque).
#ifdef RESOLVE_TEX
RWTexture2D<unorm float4> g_outTex : register(u1); // shared with the window (no CPU copy)
#else
RWByteAddressBuffer g_out : register(u1);
#endif
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint S = g_scale;
    uint outW = g_res.z * S, outH = g_res.w * S;
    if (id.x >= outW || id.y >= outH)
        return;
    uint x = id.x / S, y = id.y / S;
    uint plane = (id.y % S) * S + (id.x % S);
    g_rtBase = plane * 0x400000u;
    uint psm = g_res2.x, bp = g_res2.y, bw = g_res2.z;
    uint off = targetOffset(psm, bp, bw, g_res.x + x, g_res.y + y);
    uint c = readTarget(psm, off);
    uint rgba;
    if (is16(psm))
    {
        uint r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
        rgba = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16);
    }
    else
        rgba = c & 0x00FFFFFFu;
#ifdef RESOLVE_TEX
    g_outTex[id.xy] = float4((float)(rgba & 0xFFu), (float)((rgba >> 8) & 0xFFu), (float)((rgba >> 16) & 0xFFu), 255.0f) / 255.0f;
#else
    g_out.Store((id.y * outW + id.x) * 4u, rgba | 0xFF000000u);
#endif
}
#endif
)HLSL";

    // Variant preludes. The native one expands to exactly the original memory accesses and arithmetic.
    const char *const kPreludeNative = R"HLSL(
#define VT_LOAD(o) g_vram.Load(o)
#define VR_LOAD(o) g_vram.Load(o)
#define VR_STORE(o, v) g_vram.Store(o, v)
#define VR_AND(o, v) g_vram.InterlockedAnd(o, v)
#define VR_OR(o, v) g_vram.InterlockedOr(o, v)
#define PIX_OX 0.5f
#define PIX_OY 0.5f
#define FDIV(a, b) fdiv(a, b)
#define SAMPLE_TEX(st, clut, u, v) sampleAxes(st, clut, axisFor(st, u, true), axisFor(st, v, false))
)HLSL";
    // Higher resolution: the UAV is S*S planes of GS memory, 4 MiB apart.
    const char *const kPreludeShadow = R"HLSL(
#define SHADOW 1
#define precise
cbuffer HiRes : register(b0) { uint g_scale; uint g_aniso; uint2 g_pad; };
static uint g_rtBase = 0u;
static float g_ox = 0.5f;
static float g_oy = 0.5f;
static bool g_primHiRes = false;
static uint g_bank = 0u; // which copy of g_cpuMem the primitive reads (State.tex2.z bits 16-18; see gs_vk_raster.cpp)
// GS memory as the CPU last wrote it, read-only and so cached far better than the planes: for every texture that was not
// itself drawn at the higher resolution (tbase = TBASE_CPU).
ByteAddressBuffer g_cpuMem : register(t6);
#define TBASE_CPU 0xFFFFFFFFu
uint texLoad(uint tbase, uint o);
#define VT_LOAD(o) texLoad(tbase, o)
#define VR_LOAD(o) g_vram.Load(g_rtBase + (o))
#define VR_STORE(o, v) g_vram.Store(g_rtBase + (o), v)
#define VR_AND(o, v) g_vram.InterlockedAnd(g_rtBase + (o), v)
#define VR_OR(o, v) g_vram.InterlockedOr(g_rtBase + (o), v)
#define PIX_OX g_ox
#define PIX_OY g_oy
#define FDIV(a, b) ((a) / (b))
#define SAMPLE_TEX(st, clut, u, v) sampleTexS(st, clut, u, v)
)HLSL";
    const char *const kPreludeResolve = R"HLSL(
#define RESOLVE 1
cbuffer HiRes : register(b0) { uint g_scale; uint3 g_pad; uint4 g_res; uint4 g_res2; };
static uint g_rtBase = 0u;
#define VT_LOAD(o) g_vram.Load(o)
#define VR_LOAD(o) g_vram.Load(g_rtBase + (o))
#define VR_STORE(o, v) g_vram.Store(g_rtBase + (o), v)
#define VR_AND(o, v) g_vram.InterlockedAnd(g_rtBase + (o), v)
#define VR_OR(o, v) g_vram.InterlockedOr(g_rtBase + (o), v)
#define PIX_OX 0.5f
#define PIX_OY 0.5f
#define FDIV(a, b) fdiv(a, b)
#define SAMPLE_TEX(st, clut, u, v) sampleAxes(st, clut, axisFor(st, u, true), axisFor(st, v, false))
)HLSL";

    // Compiling the shader takes seconds (IEEE-strict, doubles): the bytecode is kept for the process and
    // in a file beside the executable, named by a hash of the source so an edited shader recompiles.
    // Set once a variant's bytecode exists (compiled or loaded); the higher-resolution variants are
    // prepared on a background thread at start-up, because compiling them takes tens of seconds.
    std::atomic<bool> g_shaderReady[5] = {};

    // variant: 0 native (bit-exact), 1 higher-resolution planes, 2 display resolve, 3 resolve into a texture,
    // 4 higher-resolution planes with anisotropic filtering.
    const std::vector<uint8_t> &ShaderBytecode(bool &cached, int variant = 0)
    {
        static std::mutex mutexes[5]; // per variant: a long compile of one doesn't block loading another
        static std::vector<uint8_t> codes[5];
        std::lock_guard<std::mutex> lock(mutexes[variant]);
        std::vector<uint8_t> &code = codes[variant];
        cached = true;
        if (!code.empty())
            return code;
        const char *prelude = variant == 0 ? kPreludeNative : ((variant == 1 || variant == 4) ? kPreludeShadow : kPreludeResolve);
        // PS2X_HIRES_EXPERIMENT=NAME[,NAME]: profiling switches for the higher-resolution shader (#define NAME 1).
        std::string experiment;
        if (const char *e = std::getenv(variant == 0 ? "PS2X_NATIVE_EXPERIMENT" : "PS2X_HIRES_EXPERIMENT"); e && (variant == 0 || variant == 1 || variant == 4))
        {
            std::string list = e;
            for (size_t at = 0; at < list.size();)
            {
                size_t comma = list.find(',', at);
                if (comma == std::string::npos)
                    comma = list.size();
                if (comma > at)
                    experiment += "#define " + list.substr(at, comma - at) + " 1\n";
                at = comma + 1;
            }
        }
        const std::string source = experiment + std::string(variant == 3 ? "#define RESOLVE_TEX 1\n" : (variant == 4 ? "#define ANISO 1\n" : "")) + prelude + kShaderPart1 + kShaderPart2 + kShaderPart3;
        uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : source)
            hash = (hash ^ c) * 1099511628211ull;
        char modulePath[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
        std::string path = modulePath;
        const size_t slash = path.find_last_of("\\/");
        path = (slash == std::string::npos ? std::string() : path.substr(0, slash + 1));
        char name[64];
        std::snprintf(name, sizeof(name), "gs_gpu_raster_%016llx.cso", static_cast<unsigned long long>(hash));
        path += name;
        if (FILE *file = std::fopen(path.c_str(), "rb"))
        {
            std::fseek(file, 0, SEEK_END);
            const long size = std::ftell(file);
            std::fseek(file, 0, SEEK_SET);
            if (size > 0)
            {
                code.resize(static_cast<size_t>(size));
                if (std::fread(code.data(), 1, code.size(), file) != code.size())
                    code.clear();
            }
            std::fclose(file);
            if (!code.empty())
            {
                g_shaderReady[variant].store(true);
                return code;
            }
        }
        cached = false;
        ComPtr<ID3DBlob> blob, errors;
        const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | ((variant == 1 || variant == 4) ? 0u : static_cast<UINT>(D3DCOMPILE_IEEE_STRICTNESS));
        const mokcrash::Busy compiling;
        const HRESULT hr = D3DCompile(source.data(), source.size(), "gs_gpu_raster.hlsl", nullptr, nullptr, "main", "cs_5_0", flags, 0,
                                      &blob, &errors);
        if (FAILED(hr))
        {
            if (errors && errors->GetBufferSize() > 1u)
                std::fprintf(stderr, "[gs:gpu] shader compiler: %.*s\n", static_cast<int>(errors->GetBufferSize()),
                             static_cast<const char *>(errors->GetBufferPointer()));
            return code;
        }
        const uint8_t *begin = static_cast<const uint8_t *>(blob->GetBufferPointer());
        code.assign(begin, begin + blob->GetBufferSize());
        g_shaderReady[variant].store(true);
        if (FILE *file = std::fopen(path.c_str(), "wb"))
        {
            std::fwrite(code.data(), 1, code.size(), file);
            std::fclose(file);
        }
        return code;
    }

    bool gpuStatsEnabled()
    {
        static const bool enabled = std::getenv("PS2X_GS_STATS") != nullptr;
        return enabled;
    }

    struct DynamicBuffer
    {
        ComPtr<ID3D11Buffer> buffer;
        ComPtr<ID3D11ShaderResourceView> srv;
        uint32_t capacity = 0u;
        uint32_t stride = 0u;
    };

    // A dynamic buffer used as a ring: each batch writes its part after the previous batches' parts
    // (MAP_WRITE_NO_OVERWRITE, no driver renaming and no wait), and the shader sees it through a view
    // that starts at that part, so the shaders index from 0 as before. Only wrapping around renames
    // the buffer (MAP_WRITE_DISCARD), once per many batches.
    struct RingBuffer
    {
        static constexpr uint32_t kGranule = 256u; // elements; parts start on a multiple of this
        ComPtr<ID3D11Buffer> buffer;
        std::vector<ComPtr<ID3D11ShaderResourceView>> views; // by start / kGranule, made when first used
        uint32_t capacity = 0u;
        uint32_t stride = 0u;
        uint32_t head = 0u;
        bool discardNext = true;
        ~RingBuffer() { mokpc::g_mem.ringBytes.fetch_sub(uint64_t{capacity} * stride, std::memory_order_relaxed); }
    };
}

namespace mokpc
{
    void memLogStart()
    {
        static const bool s_started = [] {
            const char *e = std::getenv("PS2X_PC_DEBUG");
            if (!e || e[0] != '1')
                return false;
            std::thread([] {
                const auto t0 = std::chrono::steady_clock::now();
                for (;;)
                {
                    PROCESS_MEMORY_COUNTERS_EX pmc{};
                    pmc.cb = sizeof(pmc);
                    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc));
                    DWORD handles = 0;
                    GetProcessHandleCount(GetCurrentProcess(), &handles);
                    // Write-combined memory is what the graphics driver keeps for uploads; the rest is ours (heap, stacks).
                    uint64_t driver = 0u, other = 0u;
                    MEMORY_BASIC_INFORMATION mbi{};
                    for (const uint8_t *p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);
                         p = static_cast<const uint8_t *>(mbi.BaseAddress) + mbi.RegionSize)
                        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE)
                            ((mbi.Protect & PAGE_WRITECOMBINE) ? driver : other) += mbi.RegionSize;
                    constexpr double kMb = 1.0 / (1024.0 * 1024.0);
                    std::fprintf(stderr,
                                 "[mem] t=%.0fs ws=%.0fMB private=%.0fMB peakws=%.0fMB handles=%lu | private regions: driver uploads %.0fMB, other %.0fMB"
                                 " | rings %.0fMB (created %u, wraps %u, largest batch %u) | gs queue max %u cmds, %.1fMB data | gif pool %.2fMB\n",
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), pmc.WorkingSetSize * kMb,
                                 pmc.PrivateUsage * kMb, pmc.PeakWorkingSetSize * kMb, static_cast<unsigned long>(handles), driver * kMb, other * kMb,
                                 g_mem.ringBytes.load() * kMb, g_mem.ringsCreated.load(), g_mem.ringWraps.load(), g_mem.maxBatchPrims.load(),
                                 g_mem.gsQueueMax.load(), g_mem.gsDataMax.load() * kMb, g_mem.gifPoolBytes.load() * kMb);
                    std::this_thread::sleep_for(std::chrono::seconds(30));
                }
            }).detach();
            return true;
        }();
        (void)s_started;
    }
}

struct GSGpuRaster::Impl
{
    uint8_t *vram = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Buffer> vramBuffer;
    ComPtr<ID3D11UnorderedAccessView> vramUav;
    ComPtr<ID3D11Buffer> swzBuffer;
    ComPtr<ID3D11ShaderResourceView> swzSrv;
    ComPtr<ID3D11Buffer> staging;
    ComPtr<ID3D11ComputeShader> shader;
    std::string adapter;
    bool lowEnd = false;
    uint64_t cardBytes = 0u;

    // Higher resolution (SetScale).
    uint32_t scale = 1u;
    uint32_t aniso = 1u;
    ComPtr<ID3D11ComputeShader> shadowShader, resolveShader;
    ComPtr<ID3D11ComputeShader> shadowAnisoShader; // created once its background compile is done
    ID3D11ComputeShader *ShadowShaderFor()
    {
        if (aniso > 1u)
        {
            if (!shadowAnisoShader && g_shaderReady[4].load() && hiDevice)
            {
                bool cached = true;
                const std::vector<uint8_t> &code = ShaderBytecode(cached, 4);
                if (!code.empty() && SUCCEEDED(hiDevice->CreateComputeShader(code.data(), code.size(), nullptr, &shadowAnisoShader)))
                    std::fprintf(stderr, "[gs:hires] anisotropic filtering shader ready\n");
            }
            if (shadowAnisoShader)
                return shadowAnisoShader.Get();
        }
        return shadowShader.Get();
    }
    ComPtr<ID3D11Buffer> shadowBuffer, cbuffer;
    ComPtr<ID3D11UnorderedAccessView> shadowUav;
    ComPtr<ID3D11Buffer> resolveBuffer, resolveStaging;
    ComPtr<ID3D11UnorderedAccessView> resolveUav;
    uint32_t resolveBytes = 0u;
    // Bits of each 32-bit word of this page whose planes differ (drawn at the higher resolution). A 24-bit
    // target leaves the top byte alone, where the game keeps palettized textures (PSMT8H/4HL/4HH).
    std::array<uint32_t, kPageCount> hiResPage{};

    // Content generation per page: bumped by every GPU batch and CPU write that changes the page.
    std::array<uint64_t, kPageCount> pageGen{};
    uint64_t genCounter = 0u;
    uint32_t batchesSinceSubmit = 0u;

    // Zero-copy ring (EnsureShareRing / ResolveToSlot).
    struct ShareSlot
    {
        ComPtr<ID3D11Texture2D> tex;  // shared with the window
        ComPtr<ID3D11Texture2D> work; // private UAV target when the driver will not share a UAV texture
        ComPtr<ID3D11UnorderedAccessView> uav;
        HANDLE handle = nullptr;
    };
    std::array<ShareSlot, kShareSlots> ring;
    uint32_t ringW = 0u, ringH = 0u, ringGen = 0u;
    ComPtr<ID3D11ComputeShader> resolveTexShader;
    ComPtr<ID3D11Fence> fence;
    ComPtr<ID3D11DeviceContext4> context4; // of hiContext

    // The higher-resolution drawing runs on a second Direct3D device on the same GPU: its own queue, so
    // the GS thread's read-backs of the native copy never wait behind the (much heavier) plane drawing.
    ComPtr<IDXGIAdapter1> adapterObj;
    std::vector<uint8_t> swzTables;
    ComPtr<ID3D11Device> hiDevice;
    ComPtr<ID3D11DeviceContext> hiContext;
    ComPtr<ID3D11ShaderResourceView> hiMirrorSrv;
    ComPtr<ID3D11Buffer> hiSwzBuffer, hiMirror; // swizzle tables; staging copy of CPU-written pages
    ComPtr<ID3D11ShaderResourceView> hiSwzSrv;
    DynamicBuffer hPrims, hStates, hCluts, hTiles, hTilePrims;
    RingBuffer rPrims, rStates, rCluts, rTiles, rTilePrims; // used instead when hiRings
    RingBuffer nPrims, nStates, nCluts, nTiles, nTilePrims; // the native pass's own rings (nativeRings)
    int nativeRings = -1;                                   // -1: not tried yet
    bool hiRings = false;
    uint32_t hiBatchesSinceSubmit = 0u;
    // The high-resolution queue may run at most two displayed frames behind (ResolveToSlot).
    std::array<uint64_t, 2> frameFence{};
    uint32_t frameFenceAt = 0u;
    HANDLE throttleEvent = nullptr; // not waitEvent: that one is used by the window thread (WaitFence)
    std::atomic<uint64_t> fenceValue{0u};
    HANDLE waitEvent = nullptr;
    uint64_t luid = 0u;
    mutable std::mutex shareMutex; // guards the ring description read by the window thread
    uint32_t pagesPerPlane() const { return kVramBytes; }

    void ReleaseRing()
    {
        std::lock_guard<std::mutex> lock(shareMutex);
        for (ShareSlot &slot : ring)
            slot = ShareSlot{}; // the shared handle of a legacy shared resource is not closed by the owner
        ringW = ringH = 0u;
        ++ringGen;
    }

    // Runs the resolve shader into an output view (raw buffer or texture).
    bool DispatchResolve(ID3D11ComputeShader *cs, ID3D11UnorderedAccessView *out, uint32_t psm, uint32_t baseBlock, uint32_t bw,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        const uint32_t S = scale;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(hiContext->Map(cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        const uint32_t cb[12] = {S, aniso, 0u, 0u, x, y, w, h, psm, baseBlock, std::max<uint32_t>(bw, 1u), 0u};
        std::memcpy(mapped.pData, cb, sizeof(cb));
        hiContext->Unmap(cbuffer.Get(), 0);
        ID3D11UnorderedAccessView *uavs[2] = {shadowUav.Get(), out};
        ID3D11ShaderResourceView *swz = hiSwzSrv.Get();
        ID3D11Buffer *cbp = cbuffer.Get();
        hiContext->CSSetShader(cs, nullptr, 0);
        hiContext->CSSetShaderResources(0, 1, &swz);
        hiContext->CSSetConstantBuffers(0, 1, &cbp);
        hiContext->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        hiContext->Dispatch((w * S + 15u) / 16u, (h * S + 15u) / 16u, 1u);
        ID3D11UnorderedAccessView *none[2] = {nullptr, nullptr};
        hiContext->CSSetUnorderedAccessViews(0, 2, none, nullptr);
        // Back to the drawing constants.
        if (SUCCEEDED(hiContext->Map(cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            uint32_t cb2[12] = {S, aniso};
            std::memcpy(mapped.pData, cb2, sizeof(cb2));
            hiContext->Unmap(cbuffer.Get(), 0);
        }
        return true;
    }

    // Copies native pages [first, end) into every plane.
    void BroadcastPages(uint32_t first, uint32_t end)
    {
        if (scale <= 1u || !shadowBuffer)
            return;
        D3D11_BOX box{first * kPageSize, 0u, 0u, end * kPageSize, 1u, 1u};
        hiContext->UpdateSubresource(hiMirror.Get(), 0, &box, vram + first * kPageSize, 0, 0);
        for (uint32_t plane = 0; plane < scale * scale; ++plane)
            hiContext->CopySubresourceRegion(shadowBuffer.Get(), 0, plane * kVramBytes + first * kPageSize, 0, 0, hiMirror.Get(), 0, &box);
    }

    // Pages a primitive's box covers in a target (block base, width in 64-pixel units, format).
    template <typename Fn>
    static void ForBoxPages(uint32_t bp, uint32_t bw, uint32_t psm, const int32_t box[4], Fn &&fn)
    {
        const bool b16 = psm == 2u || psm == 10u || psm == 50u || psm == 58u;
        const uint32_t ph = b16 ? 64u : 32u;
        bw = std::max<uint32_t>(bw, 1u);
        const uint32_t x0 = static_cast<uint32_t>(std::max(box[0], 0)) / 64u, x1 = static_cast<uint32_t>(std::max(box[2], 0)) / 64u;
        const uint32_t y0 = static_cast<uint32_t>(std::max(box[1], 0)) / ph, y1 = static_cast<uint32_t>(std::max(box[3], 0)) / ph;
        for (uint32_t py = y0; py <= y1; ++py)
            for (uint32_t px = x0; px <= x1; ++px)
                fn(((bp >> 5) + py * bw + px) % kPageCount);
    }

    DynamicBuffer prims, states, cluts, tiles, tilePrims;

    std::vector<GSGpuPrim> pendingPrims;
    std::vector<GSGpuState> pendingStates;
    std::vector<uint32_t> pendingCluts;
    uint64_t lastClutKey = 0u;
    std::array<uint32_t, kPageCount> pendingWriteMask{};
    std::array<uint32_t, kPageCount> pendingWriteKey{};
    std::array<uint32_t, kPageCount> pendingReadMask{};
    std::array<uint8_t, kPageCount> gpuNewer{};
    std::array<uint8_t, kPageCount> cpuNewer{};
    // Of the cpuNewer pages, those whose planes must take the CPU's copy too. A page the CPU wrote for a
    // primitive that the higher-resolution pass redraws itself (CpuWrite planesFollow) keeps its planes.
    std::array<uint8_t, kPageCount> planeStale{};
    bool anyCpuNewer = false;
    // Pages the batch's native-drawn primitives write (shadow-only primitives write the planes only).
    std::array<uint8_t, kPageCount> pendingNativeWrite{};
    std::vector<PageAccess> lastWrites, lastReads; // what the last queued primitive reached (Queue)
    bool lastAccessValid = false, lastAccessSettled = false;
    uint32_t pendingShadowOnly = 0u;
    std::vector<uint32_t> nativeTouched, nativeTileList, nativeTilePrimList; // the native pass's own tiles (Flush)

    std::vector<uint32_t> tileCount = std::vector<uint32_t>(kTileCount, 0u);
    std::vector<uint32_t> tileCursor = std::vector<uint32_t>(kTileCount, 0u);
    std::vector<uint32_t> touched;
    std::vector<uint32_t> tileList; // uint4 per tile
    std::vector<uint32_t> tilePrimList;

    struct Stats
    {
        uint64_t prims = 0, batches = 0, tiles = 0, tilePrims = 0;
        uint64_t flushConflict = 0, flushFull = 0, flushCpuRead = 0, flushCpuWrite = 0, flushOther = 0;
        uint64_t readbacks = 0, readbackPages = 0, uploads = 0, uploadPages = 0;
        double readbackMs = 0.0, flushMs = 0.0;
        double binMs = 0.0, uploadMs = 0.0, submitMs = 0.0, mapWaitMs = 0.0; // CPU parts of Flush
        double gpuNativeMs = 0.0, gpuShadowMs = 0.0; // GPU time (timestamp queries)
        uint64_t gpuSamples = 0;
        double hiMapMs = 0.0, hiThrottleMs = 0.0; // high-resolution uploads' map time; waits for that queue
        uint64_t hiRingWraps = 0, hiThrottles = 0;
    } stats;

    // GPU timestamps around each batch's dispatches (PS2X_GS_STATS), read back later without waiting.
    struct TimingQuery
    {
        ComPtr<ID3D11Query> disjoint, t0, t1;
        char what[200] = {}; // PS2X_GS_BATCH_LOG
    };
    struct TimerRing
    {
        std::array<TimingQuery, 64> q;
        uint32_t head = 0u, tail = 0u;
    } nativeTimer, hiTimer;
    GSGpuRaster::Load load_; // since the last TakeLoad
    bool measureLoad = false;
    void PollTiming(TimerRing &r, ID3D11DeviceContext *ctx, double &accMs)
    {
        while (r.tail != r.head)
        {
            TimingQuery &q = r.q[r.tail % r.q.size()];
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            if (ctx->GetData(q.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                return;
            UINT64 a = 0, b = 0;
            ctx->GetData(q.t0.Get(), &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            ctx->GetData(q.t1.Get(), &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (!dj.Disjoint && dj.Frequency != 0u && b >= a)
            {
                accMs += double(b - a) * 1000.0 / double(dj.Frequency);
                double &load = &r == &hiTimer ? load_.sharpMs : load_.nativeMs;
                load += double(b - a) * 1000.0 / double(dj.Frequency);
                if (q.what[0] != 0)
                    std::fprintf(stderr, "[gs:batch] %s ms=%.4f %s\n", &r == &hiTimer ? "sharp" : "native", double(b - a) * 1000.0 / double(dj.Frequency), q.what);
                ++stats.gpuSamples;
            }
            ++r.tail;
        }
    }
    TimingQuery *BeginTiming(TimerRing &r, ID3D11Device *dev, ID3D11DeviceContext *ctx, double &accMs)
    {
        if (!gpuStatsEnabled() && !measureLoad)
            return nullptr;
        PollTiming(r, ctx, accMs);
        if (r.head - r.tail >= r.q.size())
            return nullptr;
        TimingQuery &q = r.q[r.head % r.q.size()];
        if (!q.disjoint)
        {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
            if (FAILED(dev->CreateQuery(&d, &q.disjoint)) || FAILED(dev->CreateQuery(&t, &q.t0)) || FAILED(dev->CreateQuery(&t, &q.t1)))
                return nullptr;
        }
        ctx->Begin(q.disjoint.Get());
        ctx->End(q.t0.Get());
        return &q;
    }
    void EndTiming(TimerRing &r, ID3D11DeviceContext *ctx, TimingQuery *q)
    {
        if (!q)
            return;
        ctx->End(q->t1.Get());
        ctx->End(q->disjoint.Get());
        ++r.head;
    }

    // Creates the second device (on the GS renderer's adapter) for the higher-resolution planes.
    bool EnsureHiDevice()
    {
        if (hiDevice)
            return true;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        if (FAILED(D3D11CreateDevice(adapterObj.Get(), adapterObj ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                     D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
            return false;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(swzTables.size());
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_SUBRESOURCE_DATA init{swzTables.data(), 0, 0};
        ComPtr<ID3D11Buffer> swz;
        ComPtr<ID3D11ShaderResourceView> swzSrvLocal;
        if (FAILED(dev->CreateBuffer(&desc, &init, &swz)))
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        srv.BufferEx.NumElements = static_cast<UINT>(swzTables.size() / 4u);
        srv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(dev->CreateShaderResourceView(swz.Get(), &srv, &swzSrvLocal)))
            return false;
        D3D11_BUFFER_DESC md{};
        md.ByteWidth = kVramBytes;
        md.Usage = D3D11_USAGE_DEFAULT;
        md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        md.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        ComPtr<ID3D11Buffer> mirror;
        if (FAILED(dev->CreateBuffer(&md, nullptr, &mirror)))
            return false;
        srv.BufferEx.NumElements = kVramBytes / 4u;
        ComPtr<ID3D11ShaderResourceView> mirrorSrv;
        if (FAILED(dev->CreateShaderResourceView(mirror.Get(), &srv, &mirrorSrv)))
            return false;
        ComPtr<ID3D11Device5> dev5;
        ComPtr<ID3D11DeviceContext4> ctx4;
        ComPtr<ID3D11Fence> f;
        if (SUCCEEDED(dev.As(&dev5)) && SUCCEEDED(ctx.As(&ctx4)) && SUCCEEDED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))))
        {
            fence = f;
            context4 = ctx4;
            if (!waitEvent)
                waitEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        if (!CreateDynamic(hPrims, sizeof(GSGpuPrim), 4096u, dev.Get()) || !CreateDynamic(hStates, sizeof(GSGpuState), 1024u, dev.Get()) ||
            !CreateDynamic(hCluts, 4u, 65536u, dev.Get()) || !CreateDynamic(hTiles, 16u, 4096u, dev.Get()) ||
            !CreateDynamic(hTilePrims, 4u, 65536u, dev.Get()))
            return false;
        // Ring uploads need NO_OVERWRITE maps of dynamic buffers read through shader resource views
        // (Direct3D 11.1 option). PS2X_HIRES_RING=0 keeps one discarded buffer per upload (old path).
        {
            D3D11_FEATURE_DATA_D3D11_OPTIONS opts{};
            const char *e = std::getenv("PS2X_HIRES_RING");
            const bool wanted = !(e && e[0] == '0');
            hiRings = wanted && SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts))) &&
                      opts.MapNoOverwriteOnDynamicBufferSRV;
            if (hiRings && (!CreateRing(rPrims, sizeof(GSGpuPrim), 131072u, dev.Get()) || !CreateRing(rStates, sizeof(GSGpuState), 16384u, dev.Get()) ||
                            !CreateRing(rCluts, 4u, 524288u, dev.Get()) || !CreateRing(rTiles, 16u, 65536u, dev.Get()) ||
                            !CreateRing(rTilePrims, 4u, 524288u, dev.Get())))
                hiRings = false;
            std::fprintf(stderr, "[gs:hires] high-resolution uploads: %s\n",
                         hiRings ? "ring buffers (no-overwrite)" : (wanted ? "discard per batch (no-overwrite views unsupported)" : "discard per batch (PS2X_HIRES_RING=0)"));
        }
        // The driver queues up to this many "frames" of work for a device; this one never presents, so its
        // queue is bounded by ResolveToSlot (two displayed frames) instead.
        {
            ComPtr<IDXGIDevice1> dxgiDev;
            if (SUCCEEDED(dev.As(&dxgiDev)))
                dxgiDev->SetMaximumFrameLatency(16);
        }
        if (fence && !throttleEvent)
            throttleEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hiDevice = dev;
        hiContext = ctx;
        hiSwzBuffer = swz;
        hiSwzSrv = swzSrvLocal;
        hiMirror = mirror;
        hiMirrorSrv = mirrorSrv;
        std::fprintf(stderr, "[gs:hires] high-resolution drawing on its own GPU queue%s\n", fence ? "" : " (no fence: no zero-copy hand-off)");
        return true;
    }

    bool CreateDynamic(DynamicBuffer &b, uint32_t stride, uint32_t count, ID3D11Device *dev = nullptr)
    {
        if (!dev)
            dev = device.Get();
        b.buffer.Reset();
        b.srv.Reset();
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = stride * count;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        desc.StructureByteStride = stride;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &b.buffer)))
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_UNKNOWN;
        srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = count;
        if (FAILED(dev->CreateShaderResourceView(b.buffer.Get(), &srv, &b.srv)))
            return false;
        b.capacity = count;
        b.stride = stride;
        return true;
    }

    void Upload(DynamicBuffer &b, uint32_t stride, const void *data, uint32_t count, ID3D11Device *dev = nullptr,
                ID3D11DeviceContext *ctx = nullptr)
    {
        if (!dev)
            dev = device.Get(), ctx = context.Get();
        if (count == 0u)
            count = 1u, data = nullptr;
        if (b.capacity < count)
        {
            uint32_t capacity = std::max<uint32_t>(b.capacity, 256u);
            while (capacity < count)
                capacity *= 2u;
            CreateDynamic(b, stride, capacity, dev);
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto tMap = std::chrono::steady_clock::now();
        const HRESULT mapHr = ctx->Map(b.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        stats.mapWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tMap).count();
        if (SUCCEEDED(mapHr))
        {
            if (data)
                std::memcpy(mapped.pData, data, static_cast<size_t>(stride) * count);
            ctx->Unmap(b.buffer.Get(), 0);
        }
    }

    static bool CreateRing(RingBuffer &r, uint32_t stride, uint32_t count, ID3D11Device *dev)
    {
        count = (count + RingBuffer::kGranule - 1u) / RingBuffer::kGranule * RingBuffer::kGranule;
        r.buffer.Reset();
        r.views.clear();
        mokpc::g_mem.ringBytes.fetch_sub(uint64_t{r.capacity} * r.stride, std::memory_order_relaxed);
        r.capacity = r.stride = r.head = 0u;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = stride * count;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        desc.StructureByteStride = stride;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &r.buffer)))
            return false;
        r.views.resize(count / RingBuffer::kGranule);
        r.capacity = count;
        r.stride = stride;
        mokpc::g_mem.ringBytes.fetch_add(uint64_t{count} * stride, std::memory_order_relaxed);
        mokpc::g_mem.ringsCreated.fetch_add(1u, std::memory_order_relaxed);
        r.discardNext = true;
        return true;
    }

    // Writes count elements into the ring; returns the view whose element 0 is the first of them
    // (nullptr when the ring could not be used: the caller takes the old path for this batch).
    ID3D11ShaderResourceView *UploadRing(RingBuffer &r, uint32_t stride, const void *data, uint32_t count, ID3D11Device *dev,
                                         ID3D11DeviceContext *ctx)
    {
        if (count == 0u)
            count = 1u, data = nullptr;
        const uint32_t n = (count + RingBuffer::kGranule - 1u) / RingBuffer::kGranule * RingBuffer::kGranule;
        if (r.capacity < n * 4u) // room for several batches in flight
        {
            uint32_t capacity = std::max<uint32_t>(r.capacity, RingBuffer::kGranule);
            while (capacity < n * 4u)
                capacity *= 2u;
            if (!CreateRing(r, stride, capacity, dev))
                return nullptr;
        }
        D3D11_MAP type = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (r.discardNext || r.head + n > r.capacity)
        {
            // Wrap: a fresh copy of the buffer; batches still queued keep reading the previous one.
            type = D3D11_MAP_WRITE_DISCARD;
            if (!r.discardNext)
            {
                ++stats.hiRingWraps;
                mokpc::g_mem.ringWraps.fetch_add(1u, std::memory_order_relaxed);
            }
            r.head = 0u;
            r.discardNext = false;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto tMap = std::chrono::steady_clock::now();
        const HRESULT mapHr = ctx->Map(r.buffer.Get(), 0, type, 0, &mapped);
        stats.mapWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tMap).count();
        if (FAILED(mapHr))
        {
            r.discardNext = true;
            return nullptr;
        }
        if (data)
            std::memcpy(static_cast<uint8_t *>(mapped.pData) + static_cast<size_t>(r.head) * stride, data, static_cast<size_t>(stride) * count);
        ctx->Unmap(r.buffer.Get(), 0);
        ComPtr<ID3D11ShaderResourceView> &view = r.views[r.head / RingBuffer::kGranule];
        if (!view)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            srv.Buffer.FirstElement = r.head;
            srv.Buffer.NumElements = r.capacity - r.head;
            if (FAILED(dev->CreateShaderResourceView(r.buffer.Get(), &srv, &view)))
                return nullptr;
        }
        r.head += n;
        return view.Get();
    }

    // Waits (bounded) until the high-resolution queue reached a fence value.
    void WaitHiFence(uint64_t value)
    {
        if (!fence || value == 0u || fence->GetCompletedValue() >= value)
            return;
        const auto t0 = std::chrono::steady_clock::now();
        if (throttleEvent && SUCCEEDED(fence->SetEventOnCompletion(value, throttleEvent)))
            WaitForSingleObject(throttleEvent, 250u);
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        stats.hiThrottleMs += waited;
        load_.waitMs += waited;
        ++stats.hiThrottles;
    }

    template <typename Fn>
    static void ForPages(uint32_t first, uint32_t count, Fn &&fn)
    {
        count = std::min(count, kPageCount);
        for (uint32_t i = 0; i < count; ++i)
            fn((first + i) % kPageCount);
    }

    void UploadCpuNewer()
    {
        if (!anyCpuNewer)
            return;
        uint32_t page = 0u;
        while (page < kPageCount)
        {
            if (!cpuNewer[page])
            {
                ++page;
                continue;
            }
            uint32_t end = page;
            while (end < kPageCount && cpuNewer[end])
                cpuNewer[end++] = 0u;
            D3D11_BOX box{page * kPageSize, 0u, 0u, end * kPageSize, 1u, 1u};
            context->UpdateSubresource(vramBuffer.Get(), 0, &box, vram + page * kPageSize, 0, 0);
            for (uint32_t b = page; b < end;)
            {
                if (!planeStale[b])
                {
                    ++b;
                    continue;
                }
                uint32_t e = b;
                while (e < end && planeStale[e])
                    planeStale[e++] = 0u;
                BroadcastPages(b, e);
                b = e;
            }
            ++stats.uploads;
            stats.uploadPages += end - page;
            page = end;
        }
        anyCpuNewer = false;
    }

    // CapturePages: copies in flight and the newest finished copy of each page.
    struct CaptureSlot
    {
        ComPtr<ID3D11Buffer> buffer;
        std::array<uint8_t, kPageCount> pages{};
        bool busy = false;
    };
    std::array<CaptureSlot, 4> captureSlots;
    uint32_t captureNext = 0u;
    std::vector<uint8_t> captureCopy;
    std::array<uint8_t, kPageCount> captureHave{};

    // DeferRead: small copies, taken later or never.
    struct DeferSlot
    {
        ComPtr<ID3D11Buffer> buffer;
        uint32_t count = 0u;
        std::array<uint32_t, 4> page{};
        std::array<uint8_t, 4> fromGpu{};
        std::array<std::array<uint8_t, 8192>, 4> cpu{};
    };
    std::array<DeferSlot, kDeferSlots> deferSlots;
    uint32_t deferNext = 0u;

    std::array<std::array<uint32_t, 7>, kPageCount> writer{}; // last primitive that drew on each page (diagnostics)
    std::array<uint32_t, 5> readbackTag{};
    std::map<std::array<uint32_t, 5>, std::pair<uint32_t, double>> readbackBy;

    void Readback(uint32_t first, uint32_t count)
    {
        std::array<uint8_t, kPageCount> want{};
        bool any = false;
        ForPages(first, count, [&](uint32_t p) {
            if (gpuNewer[p])
            {
                want[p] = 1u;
                any = true;
            }
        });
        if (!any)
            return;
        const auto t0 = std::chrono::steady_clock::now();
        for (uint32_t page = 0u; page < kPageCount;)
        {
            if (!want[page])
            {
                ++page;
                continue;
            }
            uint32_t end = page;
            while (end < kPageCount && want[end])
                ++end;
            D3D11_BOX box{page * kPageSize, 0u, 0u, end * kPageSize, 1u, 1u};
            context->CopySubresourceRegion(staging.Get(), 0, page * kPageSize, 0, 0, vramBuffer.Get(), 0, &box);
            page = end;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        {
            std::fprintf(stderr, "[gs:gpu] readback map failed\n");
            return;
        }
        for (uint32_t page = 0u; page < kPageCount; ++page)
        {
            if (!want[page])
                continue;
            std::memcpy(vram + page * kPageSize, static_cast<const uint8_t *>(mapped.pData) + page * kPageSize, kPageSize);
            gpuNewer[page] = 0u;
            ++stats.readbackPages;
        }
        context->Unmap(staging.Get(), 0);
        ++stats.readbacks;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        stats.readbackMs += ms;
        if (gpuStatsEnabled()) // only PrintStats empties the map
        {
            auto &by = readbackBy[readbackTag];
            ++by.first;
            by.second += ms;
        }
    }

    // Sorts the batch's primitives into 16x16 tiles by their boxes (boxOf; x0 > x1 or y0 > y1: none), each tile's list in
    // submission order.
    template <typename BoxOf>
    void BinTiles(BoxOf boxOf, std::vector<uint32_t> &tilesOut, std::vector<uint32_t> &list, std::vector<uint32_t> &prims)
    {
        const auto forTiles = [&](const GSGpuPrim &prim, auto &&fn) {
            const int32_t *box = boxOf(prim);
            if (box[0] > box[2] || box[1] > box[3])
                return;
            const uint32_t tx0 = static_cast<uint32_t>(box[0]) >> kTileShift, ty0 = static_cast<uint32_t>(box[1]) >> kTileShift;
            const uint32_t tx1 = static_cast<uint32_t>(box[2]) >> kTileShift, ty1 = static_cast<uint32_t>(box[3]) >> kTileShift;
            for (uint32_t ty = ty0; ty <= ty1; ++ty)
                for (uint32_t tx = tx0; tx <= tx1; ++tx)
                    fn(ty * kTilesPerRow + tx);
        };
        tilesOut.clear();
        for (const GSGpuPrim &prim : pendingPrims)
            forTiles(prim, [&](uint32_t tile) {
                if (tileCount[tile]++ == 0u)
                    tilesOut.push_back(tile);
            });
        // Heaviest tiles first, so a batch doesn't end with a few long tiles running on an idle GPU. Tiles
        // cover separate pixels, so their order changes nothing in the picture.
        std::sort(tilesOut.begin(), tilesOut.end(), [this](uint32_t a, uint32_t b) {
            return tileCount[a] != tileCount[b] ? tileCount[a] > tileCount[b] : a < b;
        });
        list.resize(tilesOut.size() * 4u);
        uint32_t offset = 0u;
        for (size_t i = 0; i < tilesOut.size(); ++i)
        {
            const uint32_t tile = tilesOut[i];
            list[i * 4u + 0u] = (tile % kTilesPerRow) << kTileShift;
            list[i * 4u + 1u] = (tile / kTilesPerRow) << kTileShift;
            list[i * 4u + 2u] = offset;
            list[i * 4u + 3u] = tileCount[tile];
            tileCursor[tile] = offset;
            offset += tileCount[tile];
        }
        prims.resize(offset);
        for (uint32_t index = 0; index < pendingPrims.size(); ++index)
            forTiles(pendingPrims[index], [&](uint32_t tile) { prims[tileCursor[tile]++] = index; });
        for (uint32_t tile : tilesOut)
            tileCount[tile] = 0u;
    }

    void Flush()
    {
        if (pendingPrims.empty())
            return;
        const auto t0 = std::chrono::steady_clock::now();
        UploadCpuNewer();

        // Bin primitives into 16x16 tiles, each tile's list in submission order.
        const auto tBin = std::chrono::steady_clock::now();
        BinTiles([](const GSGpuPrim &prim) { return prim.box; }, touched, tileList, tilePrimList);
        // The native pass gets lists of its own when there are planes: a triangle reaches fewer pixel centres than
        // sub-pixels (aux2: the box of those centres), and what the CPU already drew (4) is left out, so GS memory keeps
        // the CPU's exact result.
        const bool ownNativeTiles = scale > 1u;
        if (ownNativeTiles)
        {
            static constexpr int32_t kNone[4] = {0, 0, -1, -1};
            BinTiles([](const GSGpuPrim &prim) {
                return (prim.hdr[3] & 4u) != 0u ? kNone : (prim.hdr[0] == 2u ? reinterpret_cast<const int32_t *>(prim.aux2) : prim.box); },
                     nativeTouched, nativeTileList, nativeTilePrimList);
        }
        const std::vector<uint32_t> &nTouched = ownNativeTiles ? nativeTouched : touched;
        const std::vector<uint32_t> &nTileList = ownNativeTiles ? nativeTileList : tileList;
        const std::vector<uint32_t> &nTilePrimList = ownNativeTiles ? nativeTilePrimList : tilePrimList;

        const auto tUp = std::chrono::steady_clock::now();
        stats.binMs += std::chrono::duration<double, std::milli>(tUp - tBin).count();
        const std::vector<GSGpuPrim> *nativeList = &pendingPrims;
        mokpc::memPeak(mokpc::g_mem.maxBatchPrims, static_cast<uint32_t>(pendingPrims.size()));
        // Appended to rings, like the high-resolution pass: discarding a buffer for every batch runs out of
        // driver copies while the GPU is busy, and then the GS thread waits. PS2X_NATIVE_RING=0 reverts.
        if (nativeRings < 0)
        {
            const char *e = std::getenv("PS2X_NATIVE_RING");
            ID3D11Device *dev = device.Get();
            nativeRings = !(e && e[0] == '0') && CreateRing(nPrims, sizeof(GSGpuPrim), 131072u, dev) && CreateRing(nStates, sizeof(GSGpuState), 16384u, dev) &&
                          CreateRing(nCluts, 4u, 524288u, dev) && CreateRing(nTiles, 16u, 65536u, dev) && CreateRing(nTilePrims, 4u, 524288u, dev);
        }
        ID3D11ShaderResourceView *srvs[6] = {swzSrv.Get(), nullptr, nullptr, nullptr, nullptr, nullptr};
        const bool anyNative = !nTouched.empty();
        if (nativeRings > 0 && anyNative)
        {
            ID3D11Device *nd = device.Get();
            ID3D11DeviceContext *nc = context.Get();
            srvs[1] = UploadRing(nPrims, sizeof(GSGpuPrim), nativeList->data(), static_cast<uint32_t>(nativeList->size()), nd, nc);
            srvs[2] = srvs[1] ? UploadRing(nStates, sizeof(GSGpuState), pendingStates.data(), static_cast<uint32_t>(pendingStates.size()), nd, nc) : nullptr;
            srvs[3] = srvs[2] ? UploadRing(nCluts, 4u, pendingCluts.data(), static_cast<uint32_t>(pendingCluts.size()), nd, nc) : nullptr;
            srvs[4] = srvs[3] ? UploadRing(nTiles, 16u, nTileList.data(), static_cast<uint32_t>(nTouched.size()), nd, nc) : nullptr;
            srvs[5] = srvs[4] ? UploadRing(nTilePrims, 4u, nTilePrimList.data(), static_cast<uint32_t>(nTilePrimList.size()), nd, nc) : nullptr;
        }
        if (!srvs[5] && anyNative)
        {
            Upload(prims, sizeof(GSGpuPrim), nativeList->data(), static_cast<uint32_t>(nativeList->size()));
            Upload(states, sizeof(GSGpuState), pendingStates.data(), static_cast<uint32_t>(pendingStates.size()));
            Upload(cluts, 4u, pendingCluts.data(), static_cast<uint32_t>(pendingCluts.size()));
            Upload(tiles, 16u, nTileList.data(), static_cast<uint32_t>(nTouched.size()));
            Upload(tilePrims, 4u, nTilePrimList.data(), static_cast<uint32_t>(nTilePrimList.size()));
            srvs[1] = prims.srv.Get();
            srvs[2] = states.srv.Get();
            srvs[3] = cluts.srv.Get();
            srvs[4] = tiles.srv.Get();
            srvs[5] = tilePrims.srv.Get();
        }

        const auto tSub = std::chrono::steady_clock::now();
        stats.uploadMs += std::chrono::duration<double, std::milli>(tSub - tUp).count();
        TimingQuery *tq = !anyNative ? nullptr : BeginTiming(nativeTimer, device.Get(), context.Get(), stats.gpuNativeMs);
        // PS2X_GS_BATCH_LOG=1 (with PS2X_GS_STATS): one line per batch with its GPU time and what it draws.
        static const bool s_batchLog = std::getenv("PS2X_GS_BATCH_LOG") != nullptr;
        char what[200] = {};
        if (s_batchLog && tq)
        {
            uint32_t sprites = 0u, maxTile = 0u, blended = 0u, atest = 0u, textured = 0u, ztest = 0u;
            double area = 0.0;
            for (const GSGpuPrim &p : pendingPrims)
            {
                const GSGpuState &st = pendingStates[p.hdr[1]];
                sprites += p.hdr[0] == 3u ? 1u : 0u;
                blended += st.pipe[2] & 1u;
                textured += (st.pipe[2] >> 6) & 1u;
                atest += (st.pipe[0] & 1u) != 0u && ((st.pipe[0] >> 1) & 7u) != 1u ? 1u : 0u;
                ztest += st.zbuf[3] >= 2u ? 1u : 0u;
                area += double(p.box[2] - p.box[0] + 1) * double(p.box[3] - p.box[1] + 1) * (p.hdr[0] == 2u ? 0.5 : 1.0);
            }
            for (size_t i = 0; i < touched.size(); ++i)
                maxTile = std::max(maxTile, tileList[i * 4u + 3u]);
            const GSGpuState &s0 = pendingStates[pendingPrims[0].hdr[1]];
            std::snprintf(what, sizeof(what), "prims=%zu tiles=%zu maxtile=%u area=%.0f sprites=%u abe=%u atest=%u tme=%u ztest=%u fbp=%x psm=%x tpsm=%x", pendingPrims.size(),
                          touched.size(), maxTile, area, sprites, blended, atest, textured, ztest, s0.frame[0], s0.frame[2], s0.tex[2]);
            std::memcpy(tq->what, what, sizeof(what));
        }
        ID3D11UnorderedAccessView *uav = vramUav.Get();
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 6, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        if (anyNative)
            context->Dispatch(static_cast<UINT>(nTouched.size()), 1, 1);
        EndTiming(nativeTimer, context.Get(), tq);
        if (scale > 1u && shadowShader && hiContext && !touched.empty())
        {
            // The same batch at S times the resolution, on the second device's queue.
            ID3D11Device *hd = hiDevice.Get();
            ID3D11DeviceContext *hc = hiContext.Get();
            const double mapBefore = stats.mapWaitMs;
            ID3D11ShaderResourceView *hsrvs[6] = {hiSwzSrv.Get(), nullptr, nullptr, nullptr, nullptr, nullptr};
            if (hiRings)
            {
                hsrvs[1] = UploadRing(rPrims, sizeof(GSGpuPrim), pendingPrims.data(), static_cast<uint32_t>(pendingPrims.size()), hd, hc);
                hsrvs[2] = hsrvs[1] ? UploadRing(rStates, sizeof(GSGpuState), pendingStates.data(), static_cast<uint32_t>(pendingStates.size()), hd, hc) : nullptr;
                hsrvs[3] = hsrvs[2] ? UploadRing(rCluts, 4u, pendingCluts.data(), static_cast<uint32_t>(pendingCluts.size()), hd, hc) : nullptr;
                hsrvs[4] = hsrvs[3] ? UploadRing(rTiles, 16u, tileList.data(), static_cast<uint32_t>(touched.size()), hd, hc) : nullptr;
                hsrvs[5] = hsrvs[4] ? UploadRing(rTilePrims, 4u, tilePrimList.data(), static_cast<uint32_t>(tilePrimList.size()), hd, hc) : nullptr;
            }
            if (!hsrvs[5])
            {
                Upload(hPrims, sizeof(GSGpuPrim), pendingPrims.data(), static_cast<uint32_t>(pendingPrims.size()), hd, hc);
                Upload(hStates, sizeof(GSGpuState), pendingStates.data(), static_cast<uint32_t>(pendingStates.size()), hd, hc);
                Upload(hCluts, 4u, pendingCluts.data(), static_cast<uint32_t>(pendingCluts.size()), hd, hc);
                Upload(hTiles, 16u, tileList.data(), static_cast<uint32_t>(touched.size()), hd, hc);
                Upload(hTilePrims, 4u, tilePrimList.data(), static_cast<uint32_t>(tilePrimList.size()), hd, hc);
                hsrvs[1] = hPrims.srv.Get();
                hsrvs[2] = hStates.srv.Get();
                hsrvs[3] = hCluts.srv.Get();
                hsrvs[4] = hTiles.srv.Get();
                hsrvs[5] = hTilePrims.srv.Get();
            }
            stats.hiMapMs += stats.mapWaitMs - mapBefore;
            TimingQuery *hq = BeginTiming(hiTimer, hd, hc, stats.gpuShadowMs);
            if (hq)
                std::memcpy(hq->what, what, sizeof(what));
            ID3D11UnorderedAccessView *suav = shadowUav.Get();
            ID3D11Buffer *cb = cbuffer.Get();
            hc->CSSetShader(ShadowShaderFor(), nullptr, 0);
            hc->CSSetShaderResources(0, 6, hsrvs);
            ID3D11ShaderResourceView *mirrorView = hiMirrorSrv.Get();
            hc->CSSetShaderResources(6, 1, &mirrorView);
            hc->CSSetConstantBuffers(0, 1, &cb);
            hc->CSSetUnorderedAccessViews(0, 1, &suav, nullptr);
            hc->Dispatch(scale * scale, static_cast<UINT>(touched.size()), 1);
            ID3D11UnorderedAccessView *none = nullptr;
            hc->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
            EndTiming(hiTimer, hc, hq);
            static const uint32_t s_hiSubmit = [] { const char *e = std::getenv("PS2X_HIRES_SUBMIT"); return e ? static_cast<uint32_t>(std::max(1, std::atoi(e))) : 4u; }();
            if (++hiBatchesSinceSubmit >= s_hiSubmit)
            {
                hc->Flush();
                hiBatchesSinceSubmit = 0u;
            }
        }

        ++stats.batches;
        stats.prims += pendingPrims.size();
        stats.tiles += touched.size();
        stats.tilePrims += tilePrimList.size();

        const uint64_t gen = ++genCounter;
        for (uint32_t page = 0; page < kPageCount; ++page)
        {
            if (pendingWriteMask[page] != 0u)
                pageGen[page] = gen;
            if (pendingNativeWrite[page] != 0u)
                gpuNewer[page] = 1u; // only the native pass changes GS memory on the GPU
        }
        // Hand the GPU work over now and then, so it runs while the next batches are built instead of
        // all at once when something waits for it.
        static const uint32_t s_submit = [] { const char *e = std::getenv("PS2X_NATIVE_SUBMIT"); return e ? static_cast<uint32_t>(std::max(1, std::atoi(e))) : 4u; }();
        if (++batchesSinceSubmit >= s_submit)
        {
            context->Flush();
            batchesSinceSubmit = 0u;
        }
        stats.submitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSub).count();
        pendingWriteMask.fill(0u);
        pendingWriteKey.fill(0u);
        pendingReadMask.fill(0u);
        pendingNativeWrite.fill(0u);
        lastAccessValid = lastAccessSettled = false;
        pendingShadowOnly = 0u;
        pendingPrims.clear();
        pendingStates.clear();
        pendingCluts.clear();
        stats.flushMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
};

GSGpuRaster::GSGpuRaster(std::unique_ptr<Impl> impl) : m(std::move(impl)) {}
GSGpuRaster::GSGpuRaster() = default;

GSGpuRaster::~GSGpuRaster() = default;

std::unique_ptr<GSGpuRaster> GSGpuRaster::Create(uint8_t *vram)
{
    if (!vram)
        return nullptr;
    auto impl = std::make_unique<Impl>();
    impl->vram = vram;

    // The adapter with the most dedicated memory (the discrete GPU on hybrid machines).
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> best;
    SIZE_T bestMemory = 0u;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u && desc.DedicatedVideoMemory > bestMemory)
            {
                bestMemory = desc.DedicatedVideoMemory;
                best = adapter;
            }
            adapter.Reset();
        }
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDevice(best.Get(), best ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                   D3D11_SDK_VERSION, &impl->device, &got, &impl->context);
    if (FAILED(hr))
        hr = D3D11CreateDevice(best.Get(), best ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels + 1, 1,
                               D3D11_SDK_VERSION, &impl->device, &got, &impl->context);
    if (FAILED(hr))
    {
        std::fprintf(stderr, "[gs:gpu] no Direct3D 11 device (0x%08lx)\n", static_cast<unsigned long>(hr));
        return nullptr;
    }
    if (best)
    {
        DXGI_ADAPTER_DESC1 desc{};
        best->GetDesc1(&desc);
        char name[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
        impl->adapter = name;
        // Integrated or small GPUs: the heaviest settings (16x supersampling) are greyed out.
        impl->cardBytes = desc.DedicatedVideoMemory;
        impl->lowEnd = desc.VendorId == 0x8086u || desc.DedicatedVideoMemory < (3ull << 30);
        impl->luid = (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
    }
    impl->adapterObj = best;
    mokcrash::watchD3D11(impl->device.Get());
    D3D11_FEATURE_DATA_DOUBLES doubles{};
    D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
    impl->device->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &doubles, sizeof(doubles));
    impl->device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options));
    if (!doubles.DoublePrecisionFloatShaderOps || !options.ExtendedDoublesShaderInstructions)
    {
        std::fprintf(stderr, "[gs:gpu] %s lacks double-precision shader division; staying on the CPU rasterizer\n", impl->adapter.c_str());
        return nullptr;
    }

    // GS local memory.
    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = kVramBytes;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_SUBRESOURCE_DATA init{vram, 0, 0};
        if (FAILED(impl->device->CreateBuffer(&desc, &init, &impl->vramBuffer)))
            return nullptr;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = kVramBytes / 4u;
        uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(impl->device->CreateUnorderedAccessView(impl->vramBuffer.Get(), &uav, &impl->vramUav)))
            return nullptr;
        D3D11_BUFFER_DESC stagingDesc{};
        stagingDesc.ByteWidth = kVramBytes;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(impl->device->CreateBuffer(&stagingDesc, nullptr, &impl->staging)))
            return nullptr;
    }
    // Swizzle tables, concatenated in the order the shader's TB_* offsets assume.
    {
        std::vector<uint8_t> tables;
        const size_t expected[8] = {131072u, 131072u, 262144u, 262144u, 262144u, 262144u, 524288u, 1048576u};
        for (uint32_t i = 0; i < 8u; ++i)
        {
            size_t bytes = 0u;
            const void *data = GSMem::SwizzleTableData(i, bytes);
            if (!data || bytes != expected[i])
            {
                std::fprintf(stderr, "[gs:gpu] unexpected swizzle table %u (%zu bytes)\n", i, bytes);
                return nullptr;
            }
            const uint8_t *begin = static_cast<const uint8_t *>(data);
            tables.insert(tables.end(), begin, begin + bytes);
        }
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(tables.size());
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_SUBRESOURCE_DATA init{tables.data(), 0, 0};
        if (FAILED(impl->device->CreateBuffer(&desc, &init, &impl->swzBuffer)))
            return nullptr;
        impl->swzTables = tables; // the high-resolution device gets its own copy
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        srv.BufferEx.NumElements = static_cast<UINT>(tables.size() / 4u);
        srv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(impl->device->CreateShaderResourceView(impl->swzBuffer.Get(), &srv, &impl->swzSrv)))
            return nullptr;
    }
    // Shader.
    {
        const auto t0 = std::chrono::steady_clock::now();
        bool cached = false;
        const std::vector<uint8_t> &code = ShaderBytecode(cached);
        if (code.empty())
            return nullptr;
        if (FAILED(impl->device->CreateComputeShader(code.data(), code.size(), nullptr, &impl->shader)))
        {
            std::fprintf(stderr, "[gs:gpu] CreateComputeShader failed\n");
            return nullptr;
        }
        std::fprintf(stderr, "[gs:gpu] rasterizing on %s (shader %s in %.0f ms)\n", impl->adapter.c_str(), cached ? "loaded" : "compiled",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    // The higher-resolution shaders, in the background (only the first run compiles; later ones load).
    std::thread([] {
        const auto t0 = std::chrono::steady_clock::now();
        bool cached = true, all = true;
        for (int variant = 1; variant <= 4; ++variant)
        {
            bool c = false;
            ShaderBytecode(c, variant);
            cached = cached && c;
            all = all && g_shaderReady[variant].load();
        }
        if (!cached)
            std::fprintf(stderr, "[gs:hires] high-resolution shaders %s in %.0f ms (first run only)\n", all ? "prepared" : "FAILED",
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }).detach();
    if (!impl->CreateDynamic(impl->prims, sizeof(GSGpuPrim), 4096u) || !impl->CreateDynamic(impl->states, sizeof(GSGpuState), 1024u) ||
        !impl->CreateDynamic(impl->cluts, 4u, 65536u) || !impl->CreateDynamic(impl->tiles, 16u, 4096u) ||
        !impl->CreateDynamic(impl->tilePrims, 4u, 65536u))
        return nullptr;
    return std::unique_ptr<GSGpuRaster>(new GSGpuRaster(std::move(impl)));
}

void GSGpuRaster::CpuRead(uint32_t first, uint32_t count)
{
    bool flush = false;
    Impl::ForPages(first, count, [&](uint32_t p) { flush = flush || m->pendingNativeWrite[p] != 0u; });
    if (flush)
    {
        ++m->stats.flushCpuRead;
        m->Flush();
    }
    m->Readback(first, count);
}

void GSGpuRaster::CpuWrite(uint32_t first, uint32_t count, bool planesFollow)
{
    bool flush = false;
    Impl::ForPages(first, count, [&](uint32_t p) { flush = flush || m->pendingWriteMask[p] != 0u || m->pendingReadMask[p] != 0u; });
    if (flush)
    {
        ++m->stats.flushCpuWrite;
        m->Flush();
    }
    m->Readback(first, count);
    const uint64_t gen = ++m->genCounter;
    planesFollow = planesFollow && m->scale > 1u;
    Impl::ForPages(first, count, [&](uint32_t p) {
        m->cpuNewer[p] = 1u;
        if (!planesFollow)
        {
            m->hiResPage[p] = 0u; // every plane gets the CPU's copy when it is uploaded
            m->planeStale[p] = 1u;
        }
        m->pageGen[p] = gen;
    });
    m->anyCpuNewer = true;
}

void GSGpuRaster::Queue(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey,
                        const PageAccess *writes, uint32_t writeCount, const PageAccess *reads, uint32_t readCount,
                        bool shadowOnly)
{
    Impl &s = *m;
    if (shadowOnly && s.scale <= 1u)
        return; // no planes: the CPU's drawing is all there is
    // Most primitives reach exactly the pages of the one before. Once such a repeat has been through the checks and
    // marks below without a conflict, they can't come out differently for the next one, until the batch is drawn.
    auto same = [](const std::vector<PageAccess> &list, const PageAccess *access, uint32_t count) {
        if (list.size() != count)
            return false;
        for (uint32_t i = 0; i < count; ++i)
            if (list[i].first != access[i].first || list[i].count != access[i].count || list[i].mask != access[i].mask || list[i].key != access[i].key)
                return false;
        return true;
    };
    const bool repeat = s.lastAccessValid && same(s.lastWrites, writes, writeCount) && same(s.lastReads, reads, readCount);
    bool settled = repeat && s.lastAccessSettled;
    bool conflict = false;
    for (uint32_t i = 0; i < readCount && !conflict && !settled; ++i)
        Impl::ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { conflict = conflict || (s.pendingWriteMask[p] & reads[i].mask) != 0u; });
    for (uint32_t i = 0; i < writeCount && !conflict && !settled; ++i)
        Impl::ForPages(writes[i].first, writes[i].count, [&](uint32_t p) {
            conflict = conflict || (s.pendingReadMask[p] & writes[i].mask) != 0u ||
                       (s.pendingWriteKey[p] != 0u && s.pendingWriteKey[p] != writes[i].key);
        });
    if (conflict)
    {
        ++s.stats.flushConflict;
        s.Flush();
    }
    else if (s.pendingPrims.size() >= kMaxBatchPrims)
    {
        ++s.stats.flushFull;
        s.Flush();
    }
    settled = settled && s.lastAccessValid; // a flush forgets the marks
    if (!repeat)
    {
        s.lastWrites.assign(writes, writes + writeCount);
        s.lastReads.assign(reads, reads + readCount);
    }
    s.lastAccessSettled = repeat && s.lastAccessValid;
    s.lastAccessValid = true;

    if (s.pendingStates.empty() || std::memcmp(&s.pendingStates.back(), &state, sizeof(state)) != 0)
        s.pendingStates.push_back(state);
    GSGpuPrim queued = prim;
    queued.hdr[1] = static_cast<uint32_t>(s.pendingStates.size() - 1u);
    queued.hdr[3] = (queued.hdr[3] & 8u) | (shadowOnly ? 4u : 0u); // 4: drawn by the CPU in GS memory, planes only
    if (s.scale > 1u)
    {
        bool hiRes = false;
        for (uint32_t i = 0; i < readCount && !hiRes; ++i)
            Impl::ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { hiRes = hiRes || (s.hiResPage[p] & reads[i].mask) != 0u; });
        if (hiRes && (state.pipe[2] & GSGpuFlags::kTme) != 0u)
            queued.hdr[3] |= 2u; // texture drawn at the higher resolution: sample its planes
        // writes: the frame buffer (in one or more parts), then the depth buffer when it is used.
        const uint32_t frameBits = writeCount != 0u ? writes[0].mask : 0xFFFFFFFFu;
        const uint32_t depthBits = writeCount != 0u ? writes[writeCount - 1u].mask : 0xFFFFFFFFu;
        Impl::ForBoxPages(state.frame[0], state.frame[1], state.frame[2], prim.box, [&](uint32_t p) { s.hiResPage[p] |= frameBits; });
        if (state.zbuf[2] == 0u)
            Impl::ForBoxPages(state.zbuf[0], state.frame[1], state.zbuf[1], prim.box, [&](uint32_t p) { s.hiResPage[p] |= depthBits; });
    }
    queued.hdr[2] = 0xFFFFFFFFu;
    if (clut)
    {
        if (s.pendingCluts.empty() || clutKey != s.lastClutKey)
        {
            s.pendingCluts.insert(s.pendingCluts.end(), clut, clut + 256);
            s.lastClutKey = clutKey;
        }
        queued.hdr[2] = static_cast<uint32_t>(s.pendingCluts.size() - 256u);
    }
    s.pendingPrims.push_back(queued);
    s.pendingShadowOnly += shadowOnly ? 1u : 0u;
    for (uint32_t i = 0; i < writeCount && !settled; ++i)
        Impl::ForPages(writes[i].first, writes[i].count, [&](uint32_t p) {
            s.pendingWriteMask[p] |= writes[i].mask;
            s.pendingWriteKey[p] = writes[i].key;
        });
    // The spans above reach from the target's start to the scissor's end; the primitive changes only its box.
    // Marking the whole span sent every palette and texture that shares it through a read-back.
    if (!shadowOnly)
    {
        const std::array<uint32_t, 7> who{state.frame[0], state.frame[2], state.frame[1], static_cast<uint32_t>(prim.box[0]), static_cast<uint32_t>(prim.box[1]),
                                          static_cast<uint32_t>(prim.box[2]), static_cast<uint32_t>(prim.box[3])};
        Impl::ForBoxPages(state.frame[0], state.frame[1], state.frame[2], prim.box, [&](uint32_t p) { s.pendingNativeWrite[p] = 1u; s.writer[p] = who; });
        if (state.zbuf[2] == 0u)
            Impl::ForBoxPages(state.zbuf[0], state.frame[1], state.zbuf[1], prim.box, [&](uint32_t p) { s.pendingNativeWrite[p] = 1u; s.writer[p] = who; s.writer[p][0] = state.zbuf[0] | 0x10000u; s.writer[p][1] = state.zbuf[1]; });
    }
    for (uint32_t i = 0; i < readCount && !settled; ++i)
        Impl::ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { s.pendingReadMask[p] |= reads[i].mask; });
}

void GSGpuRaster::Flush()
{
    if (!m->pendingPrims.empty())
        ++m->stats.flushOther;
    m->Flush();
}

uint32_t GSGpuRaster::PendingPrimitives() const
{
    return static_cast<uint32_t>(m->pendingPrims.size());
}

const char *GSGpuRaster::AdapterName() const
{
    return m->adapter.c_str();
}

uint32_t GSGpuRaster::Scale() const { return m->scale; }

void GSGpuRaster::SetAniso(uint32_t samples)
{
    Impl &s = *m;
    samples = std::clamp<uint32_t>(samples, 1u, 16u);
    if (samples == s.aniso)
        return;
    s.Flush();
    s.aniso = samples;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (s.cbuffer && SUCCEEDED(s.hiContext->Map(s.cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    {
        uint32_t cb[12] = {s.scale, s.aniso};
        std::memcpy(mapped.pData, cb, sizeof(cb));
        s.hiContext->Unmap(s.cbuffer.Get(), 0);
    }
    std::fprintf(stderr, "[gs:hires] anisotropic filtering %ux\n", s.aniso);
}
bool GSGpuRaster::LowEndAdapter() const { return m->lowEnd; }
uint32_t GSGpuRaster::HighestScale() const { return gshires::highestScale(m->lowEnd, m->cardBytes, UINT32_MAX); }
bool GSGpuRaster::HiResShadersReady() const { return g_shaderReady[1].load() && g_shaderReady[2].load() && g_shaderReady[3].load(); }

uint32_t GSGpuRaster::SetScale(uint32_t want)
{
    Impl &s = *m;
    want = std::clamp<uint32_t>(want, 1u, gshires::kMaxScale);
    if (want == s.scale)
        return s.scale;
    s.Flush();
    s.UploadCpuNewer();
    s.shadowUav.Reset();
    s.shadowBuffer.Reset();
    s.resolveUav.Reset();
    s.resolveBuffer.Reset();
    s.resolveStaging.Reset();
    s.resolveBytes = 0u;
    s.hiResPage.fill(0u);
    s.ReleaseRing();
    s.scale = 1u;
    if (want == 1u)
    {
        std::fprintf(stderr, "[gs:hires] internal resolution native\n");
        return 1u;
    }
    if (!s.EnsureHiDevice())
    {
        std::fprintf(stderr, "[gs:hires] no second GPU device, staying at native resolution\n");
        return 1u;
    }
    auto loadShader = [&](int variant, ComPtr<ID3D11ComputeShader> &out) {
        if (out)
            return true;
        bool cached = false;
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<uint8_t> &code = ShaderBytecode(cached, variant);
        if (code.empty() || FAILED(s.hiDevice->CreateComputeShader(code.data(), code.size(), nullptr, &out)))
            return false;
        std::fprintf(stderr, "[gs:hires] %s shader %s in %.0f ms\n", variant == 1 ? "high-resolution" : "resolve",
                     cached ? "loaded" : "compiled", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    };
    if (!loadShader(1, s.shadowShader) || !loadShader(2, s.resolveShader))
    {
        std::fprintf(stderr, "[gs:hires] shaders unavailable, staying at native resolution\n");
        return 1u;
    }
    if (!s.cbuffer)
    {
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = 48u;
        cd.Usage = D3D11_USAGE_DYNAMIC;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(s.hiDevice->CreateBuffer(&cd, nullptr, &s.cbuffer)))
            return 1u;
    }
    for (uint32_t sc = want; sc >= 2u; --sc)
    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = sc * sc * kVramBytes;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (FAILED(s.hiDevice->CreateBuffer(&desc, nullptr, &s.shadowBuffer)))
            continue;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = desc.ByteWidth / 4u;
        uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(s.hiDevice->CreateUnorderedAccessView(s.shadowBuffer.Get(), &uav, &s.shadowUav)))
        {
            s.shadowBuffer.Reset();
            continue;
        }
        s.scale = sc;
        break;
    }
    if (s.scale == 1u)
    {
        std::fprintf(stderr, "[gs:hires] not enough GPU memory, staying at native resolution\n");
        return 1u;
    }
    // Every plane starts as the current picture: bring the CPU copy up to date, then copy it in.
    s.Readback(0u, kPageCount);
    s.hiContext->UpdateSubresource(s.hiMirror.Get(), 0, nullptr, s.vram, 0, 0);
    for (uint32_t plane = 0; plane < s.scale * s.scale; ++plane)
        s.hiContext->CopySubresourceRegion(s.shadowBuffer.Get(), 0, plane * kVramBytes, 0, 0, s.hiMirror.Get(), 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(s.hiContext->Map(s.cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    {
        uint32_t cb[12] = {s.scale, s.aniso};
        std::memcpy(mapped.pData, cb, sizeof(cb));
        s.hiContext->Unmap(s.cbuffer.Get(), 0);
    }
    std::fprintf(stderr, "[gs:hires] internal resolution %ux (%u MiB of planes)\n", s.scale, s.scale * s.scale * 4u);
    return s.scale;
}

bool GSGpuRaster::Resolve(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          std::vector<uint8_t> &out)
{
    Impl &s = *m;
    if (s.scale <= 1u || !s.shadowBuffer || !s.resolveShader || w == 0u || h == 0u)
        return false;
    if (psm != 0u && psm != 1u && psm != 2u && psm != 10u)
        return false;
    s.Flush();
    s.UploadCpuNewer();
    const uint32_t S = s.scale;
    const uint32_t bytes = w * S * h * S * 4u;
    if (bytes > s.resolveBytes)
    {
        s.resolveUav.Reset();
        s.resolveBuffer.Reset();
        s.resolveStaging.Reset();
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = bytes;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (FAILED(s.hiDevice->CreateBuffer(&desc, nullptr, &s.resolveBuffer)))
            return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = bytes / 4u;
        uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(s.hiDevice->CreateUnorderedAccessView(s.resolveBuffer.Get(), &uav, &s.resolveUav)))
            return false;
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = bytes;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(s.hiDevice->CreateBuffer(&sd, nullptr, &s.resolveStaging)))
            return false;
        s.resolveBytes = bytes;
    }
    if (!s.DispatchResolve(s.resolveShader.Get(), s.resolveUav.Get(), psm, baseBlock, bw, x, y, w, h))
        return false;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    D3D11_BOX box{0u, 0u, 0u, bytes, 1u, 1u};
    s.hiContext->CopySubresourceRegion(s.resolveStaging.Get(), 0, 0, 0, 0, s.resolveBuffer.Get(), 0, &box);
    if (FAILED(s.hiContext->Map(s.resolveStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    out.resize(bytes);
    std::memcpy(out.data(), mapped.pData, bytes);
    s.hiContext->Unmap(s.resolveStaging.Get(), 0);
    return true;
}

bool GSGpuRaster::EnsureShareRing(uint32_t width, uint32_t height)
{
    Impl &s = *m;
    if (!s.fence || s.scale <= 1u || width == 0u || height == 0u)
        return false;
    // Grow only: the displayed height changes by a line or two between fields in menus (446..448 lines);
    // a picture smaller than the ring uses its top-left corner, so the ring (and the frames waiting in
    // it) survives those changes.
    if (s.ring[0].tex && s.ringW >= width && s.ringH >= height)
        return true;
    if (s.ring[0].tex)
    {
        width = std::max(width, s.ringW);
        height = std::max(height, s.ringH);
    }
    if (!s.resolveTexShader)
    {
        bool cached = false;
        const std::vector<uint8_t> &code = ShaderBytecode(cached, 3);
        if (code.empty() || FAILED(s.hiDevice->CreateComputeShader(code.data(), code.size(), nullptr, &s.resolveTexShader)))
        {
            std::fprintf(stderr, "[gs:hires] texture resolve shader unavailable\n");
            return false;
        }
    }
    s.ReleaseRing();
    std::array<Impl::ShareSlot, kShareSlots> ring;
    for (Impl::ShareSlot &slot : ring)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        if (FAILED(s.hiDevice->CreateTexture2D(&td, nullptr, &slot.tex)))
        {
            // Shared texture without the UAV binding, drawn through a private one and copied (GPU only).
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (FAILED(s.hiDevice->CreateTexture2D(&td, nullptr, &slot.tex)))
                return false;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            td.MiscFlags = 0u;
            if (FAILED(s.hiDevice->CreateTexture2D(&td, nullptr, &slot.work)))
                return false;
        }
        if (FAILED(s.hiDevice->CreateUnorderedAccessView(slot.work ? slot.work.Get() : slot.tex.Get(), nullptr, &slot.uav)))
            return false;
        ComPtr<IDXGIResource> res;
        if (FAILED(slot.tex.As(&res)) || FAILED(res->GetSharedHandle(&slot.handle)) || !slot.handle)
            return false;
    }
    {
        std::lock_guard<std::mutex> lock(s.shareMutex);
        s.ring = ring;
        s.ringW = width;
        s.ringH = height;
        ++s.ringGen;
    }
    std::fprintf(stderr, "[gs:hires] shared picture ring %ux%u x%u (GPU only)%s\n", width, height, kShareSlots,
                 ring[0].work ? " via copy" : "");
    return true;
}

bool GSGpuRaster::ResolveToSlot(uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w,
                                uint32_t h, uint64_t &fenceValue)
{
    Impl &s = *m;
    if (slot >= kShareSlots || !s.ring[slot].tex || s.scale <= 1u || !s.shadowBuffer || w == 0u || h == 0u)
        return false;
    if (psm != 0u && psm != 1u && psm != 2u && psm != 10u)
        return false;
    if (w * s.scale > s.ringW || h * s.scale > s.ringH)
        return false;
    s.Flush();
    s.UploadCpuNewer();
    // Keep the high-resolution queue at most two displayed frames behind: the window waits at most
    // 25 ms for a picture, and without this nothing bounds how much work this device queues.
    s.WaitHiFence(s.frameFence[s.frameFenceAt % s.frameFence.size()]);
    Impl::ShareSlot &out = s.ring[slot];
    if (!s.DispatchResolve(s.resolveTexShader.Get(), out.uav.Get(), psm, baseBlock, bw, x, y, w, h))
        return false;
    if (out.work)
        s.hiContext->CopyResource(out.tex.Get(), out.work.Get());
    fenceValue = s.fenceValue.load() + 1u;
    s.context4->Signal(s.fence.Get(), fenceValue);
    s.fenceValue.store(fenceValue);
    s.frameFence[s.frameFenceAt++ % s.frameFence.size()] = fenceValue;
    s.hiContext->Flush();
    s.batchesSinceSubmit = 0u;
    return true;
}

bool GSGpuRaster::GetShareInfo(ShareInfo &out) const
{
    std::lock_guard<std::mutex> lock(m->shareMutex);
    if (!m->ring[0].tex)
        return false;
    out.generation = m->ringGen;
    out.width = m->ringW;
    out.height = m->ringH;
    for (uint32_t i = 0; i < kShareSlots; ++i)
        out.handles[i] = m->ring[i].handle;
    out.adapterLuid = m->luid;
    return true;
}

uint64_t GSGpuRaster::AdapterLuid() const { return m->luid; }

GSGpuRaster::Load GSGpuRaster::TakeLoad()
{
    m->measureLoad = true;
    const Load load = m->load_;
    m->load_ = Load{};
    return load;
}

bool GSGpuRaster::FenceReached(uint64_t value) const { return m->fence && m->fence->GetCompletedValue() >= value; }

bool GSGpuRaster::WaitFence(uint64_t value, uint32_t milliseconds) const
{
    if (!m->fence)
        return false;
    if (m->fence->GetCompletedValue() >= value)
        return true;
    if (!m->waitEvent || FAILED(m->fence->SetEventOnCompletion(value, m->waitEvent)))
        return false;
    WaitForSingleObject(m->waitEvent, milliseconds);
    return m->fence->GetCompletedValue() >= value;
}

uint64_t GSGpuRaster::SpanGeneration(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const
{
    if (w == 0u || h == 0u)
        return 0u;
    const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
    uint64_t gen = 0u;
    Impl::ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) { gen = std::max(gen, m->pageGen[p]); });
    return gen;
}

void GSGpuRaster::SetReadbackTag(uint32_t why, uint32_t base, uint32_t psm, uint32_t width, uint32_t height)
{
    m->readbackTag = {why, base, psm, width, height};
}

bool GSGpuRaster::DeferRead(uint32_t first, uint32_t count, uint32_t busy, uint32_t &slotOut)
{
    Impl &s = *m;
    if (count == 0u || count > 4u)
        return false;
    bool pending = false, drawn = false;
    Impl::ForPages(first, count, [&](uint32_t p) {
        pending = pending || s.pendingNativeWrite[p] != 0u;
        drawn = drawn || s.gpuNewer[p] != 0u;
    });
    if (!pending && !drawn)
        return false;
    uint32_t next = s.deferNext;
    for (uint32_t i = 0; i < kDeferSlots; ++i)
    {
        next = (next + 1u) % kDeferSlots;
        if ((busy & (1u << next)) == 0u)
            break;
    }
    if ((busy & (1u << next)) != 0u)
        return false;
    Impl::DeferSlot &slot = s.deferSlots[next];
    if (!slot.buffer)
    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 4u * kPageSize;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(s.device->CreateBuffer(&desc, nullptr, &slot.buffer)))
            return false;
    }
    if (pending)
    {
        ++s.stats.flushCpuRead;
        s.Flush();
    }
    s.deferNext = next;
    slotOut = next;
    slot.count = 0u;
    Impl::ForPages(first, count, [&](uint32_t p) {
        const uint32_t i = slot.count++;
        slot.page[i] = p;
        slot.fromGpu[i] = s.gpuNewer[p];
        if (s.gpuNewer[p])
        {
            const D3D11_BOX box{p * kPageSize, 0u, 0u, (p + 1u) * kPageSize, 1u, 1u};
            s.context->CopySubresourceRegion(slot.buffer.Get(), 0, i * kPageSize, 0, 0, s.vramBuffer.Get(), 0, &box);
        }
        else
            std::memcpy(slot.cpu[i].data(), s.vram + p * kPageSize, kPageSize);
    });
    return true;
}

bool GSGpuRaster::TakeDeferred(uint32_t slotIndex, uint8_t *image)
{
    Impl &s = *m;
    Impl::DeferSlot &slot = s.deferSlots[slotIndex % kDeferSlots];
    const auto t0 = std::chrono::steady_clock::now();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!slot.buffer || FAILED(s.context->Map(slot.buffer.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    for (uint32_t i = 0; i < slot.count; ++i)
        std::memcpy(image + slot.page[i] * kPageSize, slot.fromGpu[i] ? static_cast<const uint8_t *>(mapped.pData) + i * kPageSize : slot.cpu[i].data(), kPageSize);
    s.context->Unmap(slot.buffer.Get(), 0);
    ++s.stats.readbacks;
    s.stats.readbackPages += slot.count;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    s.stats.readbackMs += ms;
    if (gpuStatsEnabled())
    {
        auto &by = s.readbackBy[s.readbackTag];
        ++by.first;
        by.second += ms;
    }
    return true;
}

void GSGpuRaster::CpuReplace(uint32_t first, uint32_t count)
{
    bool flush = false;
    Impl::ForPages(first, count, [&](uint32_t p) { flush = flush || m->pendingWriteMask[p] != 0u || m->pendingReadMask[p] != 0u; });
    if (flush)
    {
        ++m->stats.flushCpuWrite;
        m->Flush();
    }
    Impl::ForPages(first, count, [&](uint32_t p) { m->gpuNewer[p] = 0u; });
}

bool GSGpuRaster::CapturePages(const uint8_t (&want)[512], uint8_t *dst)
{
    Impl &s = *m;
    static_assert(kPageCount == 512u);
    s.Flush();
    if (s.captureCopy.empty())
        s.captureCopy.resize(kVramBytes);
    // Finished copies, oldest first.
    for (uint32_t i = 0; i < s.captureSlots.size(); ++i)
    {
        Impl::CaptureSlot &slot = s.captureSlots[(s.captureNext + i) % s.captureSlots.size()];
        if (!slot.busy)
            continue;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = s.context->Map(slot.buffer.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            break;
        if (SUCCEEDED(hr))
        {
            for (uint32_t p = 0u; p < kPageCount; ++p)
                if (slot.pages[p])
                {
                    std::memcpy(s.captureCopy.data() + p * kPageSize, static_cast<const uint8_t *>(mapped.pData) + p * kPageSize, kPageSize);
                    s.captureHave[p] = 1u;
                }
            s.context->Unmap(slot.buffer.Get(), 0);
        }
        slot.busy = false;
    }
    bool complete = true;
    for (uint32_t p = 0u; p < kPageCount; ++p)
        if (want[p] && s.gpuNewer[p])
        {
            if (s.captureHave[p])
                std::memcpy(dst + p * kPageSize, s.captureCopy.data() + p * kPageSize, kPageSize);
            else
                complete = false;
        }
    Impl::CaptureSlot &next = s.captureSlots[s.captureNext];
    if (!next.busy) // all in flight: skip this one
    {
        if (!next.buffer)
        {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = kVramBytes;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(s.device->CreateBuffer(&desc, nullptr, &next.buffer)))
                return false;
        }
        bool any = false;
        for (uint32_t p = 0u; p < kPageCount;)
        {
            next.pages[p] = want[p] && s.gpuNewer[p] ? 1u : 0u;
            if (!next.pages[p])
            {
                ++p;
                continue;
            }
            uint32_t end = p;
            while (end < kPageCount && want[end] && s.gpuNewer[end])
                next.pages[end++] = 1u;
            const D3D11_BOX box{p * kPageSize, 0u, 0u, end * kPageSize, 1u, 1u};
            s.context->CopySubresourceRegion(next.buffer.Get(), 0, p * kPageSize, 0, 0, s.vramBuffer.Get(), 0, &box);
            any = true;
            p = end;
        }
        if (any)
        {
            next.busy = true;
            s.captureNext = (s.captureNext + 1u) % static_cast<uint32_t>(s.captureSlots.size());
            s.context->Flush();
        }
    }
    return complete;
}

uint64_t GSGpuRaster::HashPlanes()
{
    Impl &s = *m;
    if (s.scale <= 1u || !s.shadowBuffer)
        return 0u;
    s.Flush();
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = kVramBytes;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> copy;
    if (FAILED(s.hiDevice->CreateBuffer(&desc, nullptr, &copy)))
        return 0u;
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t plane = 0u; plane < s.scale * s.scale; ++plane)
    {
        D3D11_BOX box{plane * kVramBytes, 0u, 0u, (plane + 1u) * kVramBytes, 1u, 1u};
        s.hiContext->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, s.shadowBuffer.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(s.hiContext->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return 0u;
        const uint64_t *words = static_cast<const uint64_t *>(mapped.pData);
        for (uint32_t i = 0u; i < kVramBytes / 8u; ++i)
            hash = (hash ^ words[i]) * 1099511628211ull;
        s.hiContext->Unmap(copy.Get(), 0);
    }
    return hash;
}

uint32_t GSGpuRaster::NativePages(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t &total) const
{
    total = 0u;
    if (w == 0u || h == 0u)
        return 0u;
    const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
    uint32_t native = 0u;
    Impl::ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) { ++total; native += m->hiResPage[p] == 0u ? 1u : 0u; });
    return native;
}

uint32_t GSGpuRaster::FirstNativePage(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const
{
    if (w == 0u || h == 0u)
        return ~0u;
    const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
    uint32_t first = ~0u;
    Impl::ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) {
        if (first == ~0u && m->hiResPage[p] == 0u)
            first = p;
    });
    return first;
}

void GSGpuRaster::PrintStats(double perSecond)
{
    Impl::Stats &st = m->stats;
    std::fprintf(stderr,
                 "[gs:gpu] prims/s=%.0f batches/s=%.1f prims/batch=%.1f tiles/batch=%.1f prims/tile=%.1f flushes/s conflict=%.1f full=%.1f cpuRead=%.1f cpuWrite=%.1f other=%.1f\n",
                 st.prims * perSecond, st.batches * perSecond, st.batches ? double(st.prims) / st.batches : 0.0,
                 st.batches ? double(st.tiles) / st.batches : 0.0, st.tiles ? double(st.tilePrims) / st.tiles : 0.0,
                 st.flushConflict * perSecond, st.flushFull * perSecond, st.flushCpuRead * perSecond, st.flushCpuWrite * perSecond,
                 st.flushOther * perSecond);
    Impl &s = *m;
    if (!s.readbackBy.empty())
    {
        std::vector<std::pair<std::array<uint32_t, 5>, std::pair<uint32_t, double>>> top(s.readbackBy.begin(), s.readbackBy.end());
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second.second > b.second.second; });
        static const char *const names[] = {"untagged", "palette", "upload", "copy", "clear", "feedback", "capture", "all pages", "cpu-drawn"};
        for (size_t i = 0; i < top.size() && i < 8u; ++i)
            std::fprintf(stderr, "[gs:readback] %s base=0x%x psm=0x%x %ux%u: %u, %.1f ms (of %zu kinds)\n", names[std::min<uint32_t>(top[i].first[0], 8u)],
                         top[i].first[1], top[i].first[2], top[i].first[3], top[i].first[4], top[i].second.first, top[i].second.second, top.size());
        for (size_t i = 0; i < top.size() && i < 8u; ++i)
            if (top[i].first[0] == 1u)
            {
                const auto &w = s.writer[(top[i].first[1] / 32u) % kPageCount];
                std::fprintf(stderr, "[gs:readback]   palette 0x%x: page last drawn by %s=0x%x psm=0x%x bw=%u box (%u,%u)-(%u,%u)\n", top[i].first[1],
                             (w[0] & 0x10000u) ? "z" : "frame", w[0] & 0xFFFFu, w[1], w[2], w[3], w[4], w[5], w[6]);
            }
        s.readbackBy.clear();
    }
    std::fprintf(stderr, "[gs:gpu] readbacks/s=%.1f (%.0f pages/s, %.2f ms/s) uploads/s=%.1f (%.0f pages/s) flush cpu ms/s=%.2f\n",
                 st.readbacks * perSecond, st.readbackPages * perSecond, st.readbackMs * perSecond, st.uploads * perSecond,
                 st.uploadPages * perSecond, st.flushMs * perSecond);
    std::fprintf(stderr, "[gs:gpu] flush cpu ms/s: bin %.1f upload %.1f (map %.1f) submit %.1f | gpu ms/s: native %.1f high-res %.1f (%llu batches timed)\n",
                 st.binMs * perSecond, st.uploadMs * perSecond, st.mapWaitMs * perSecond, st.submitMs * perSecond,
                 st.gpuNativeMs * perSecond, st.gpuShadowMs * perSecond, static_cast<unsigned long long>(st.gpuSamples));
    if (m->scale > 1u)
        std::fprintf(stderr, "[gs:gpu] high-res queue: uploads %s, map %.1f ms/s, ring wraps %.1f/s, waits for it %.1f/s (%.1f ms/s)\n",
                     m->hiRings ? "ring" : "discard", st.hiMapMs * perSecond, st.hiRingWraps * perSecond, st.hiThrottles * perSecond,
                     st.hiThrottleMs * perSecond);
    st = Impl::Stats{};
}

#else

struct GSGpuRaster::Impl
{
};
GSGpuRaster::GSGpuRaster(std::unique_ptr<Impl> impl) : m(std::move(impl)) {}
GSGpuRaster::GSGpuRaster() = default;
GSGpuRaster::~GSGpuRaster() = default;
std::unique_ptr<GSGpuRaster> GSGpuRaster::Create(uint8_t *) { return nullptr; }
void GSGpuRaster::CpuRead(uint32_t, uint32_t) {}
void GSGpuRaster::CpuWrite(uint32_t, uint32_t, bool) {}
void GSGpuRaster::Queue(const GSGpuPrim &, const GSGpuState &, const uint32_t *, uint64_t, const PageAccess *, uint32_t, const PageAccess *, uint32_t, bool) {}
void GSGpuRaster::Flush() {}
uint32_t GSGpuRaster::PendingPrimitives() const { return 0u; }
const char *GSGpuRaster::AdapterName() const { return ""; }
void GSGpuRaster::PrintStats(double) {}
uint32_t GSGpuRaster::SetScale(uint32_t) { return 1u; }
uint32_t GSGpuRaster::Scale() const { return 1u; }
void GSGpuRaster::SetAniso(uint32_t) {}
bool GSGpuRaster::Resolve(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, std::vector<uint8_t> &) { return false; }
bool GSGpuRaster::LowEndAdapter() const { return true; }
uint32_t GSGpuRaster::HighestScale() const { return 1u; }
bool GSGpuRaster::HiResShadersReady() const { return false; }
uint64_t GSGpuRaster::HashPlanes() { return 0u; }
void GSGpuRaster::CpuReplace(uint32_t, uint32_t) {}
bool GSGpuRaster::DeferRead(uint32_t, uint32_t, uint32_t, uint32_t &) { return false; }
bool GSGpuRaster::TakeDeferred(uint32_t, uint8_t *) { return false; }
void GSGpuRaster::SetReadbackTag(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
bool GSGpuRaster::CapturePages(const uint8_t (&)[512], uint8_t *) { return false; }
bool GSGpuRaster::EnsureShareRing(uint32_t, uint32_t) { return false; }
bool GSGpuRaster::ResolveToSlot(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t &) { return false; }
GSGpuRaster::Load GSGpuRaster::TakeLoad() { return {}; }
bool GSGpuRaster::GetShareInfo(ShareInfo &) const { return false; }
uint64_t GSGpuRaster::AdapterLuid() const { return 0u; }
bool GSGpuRaster::FenceReached(uint64_t) const { return false; }
bool GSGpuRaster::WaitFence(uint64_t, uint32_t) const { return false; }
uint64_t GSGpuRaster::SpanGeneration(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const { return 0u; }
uint32_t GSGpuRaster::NativePages(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t &total) const { total = 0u; return 0u; }
uint32_t GSGpuRaster::FirstNativePage(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const { return ~0u; }
void mokpc::memLogStart() {}

#endif
