// The primitives of one picture in between two of the game's (mok_high_fps.cpp). The CPU hands over a batch once, for all
// the pictures drawn from it; this works out where each triangle is in one of them, exactly as blendPrim
// (mok_high_fps_match.h) and setupGpuPrim (gs_cpu_backend.cpp) do for one picture on the CPU, operation for operation.
// Compiled by tools/gs_vk_move_shader.py into gs_vk_move_spirv.h.
struct Prim { uint4 hdr; int4 box; float4 vx; float4 vy; uint4 zlo; uint4 zhi; uint4 col; float4 s; float4 t; float4 q; uint4 uv; float4 aux; float4 aux2; };
struct Older { float4 dx; float4 dy; uint4 zlo; uint4 zhi; uint4 col; float4 s; float4 t; float4 q; }; // GSOlderPrim
struct State { uint4 frame; uint4 zbuf; uint4 pipe; uint4 scissor; uint4 tex; uint4 tex2; uint4 region; };

[[vk::binding(1)]] StructuredBuffer<Prim> g_prims;
[[vk::binding(2)]] StructuredBuffer<State> g_states;
[[vk::binding(3)]] StructuredBuffer<Older> g_older;
[[vk::binding(4)]] StructuredBuffer<Prim> g_ready; // those worked out on the CPU
[[vk::binding(10)]] RWStructuredBuffer<Prim> g_out;
struct Push { float at; float back; uint count; uint firstReady; };
[[vk::push_constant]] Push g_push;

#define MOVING 0x20000000u // GSGpuRaster::kMoving
#define READY 0x10000000u  // kEachReady

// Rounded once, as the processor divides.
float divide(float a, float b) { precise double d = (double)a / (double)b; return (float)d; }
uint mixBytes(uint o, uint n)
{
    uint r = 0u;
    for (uint k = 0u; k < 32u; k += 8u)
    {
        float b = (float)((n >> k) & 255u), a = (float)((o >> k) & 255u);
        precise float v = b + (a - b) * g_push.back;
        float whole = floor(v);
        r |= ((uint)whole + (v - whole >= 0.5f ? 1u : 0u)) << k; // never below 0
    }
    return r;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_push.count)
        return;
    Prim p = g_prims[id.x];
    const uint flags = p.hdr.w;
    [branch] if ((flags & READY) != 0u)
    {
        g_out[id.x] = g_ready[g_push.firstReady + p.uv.w];
        return;
    }
    [branch] if ((flags & MOVING) != 0u)
    {
        const Older o = g_older[id.x];
        const uint how = asuint(o.dx.w), shift = asuint(o.dy.w);
        const bool stq = (how & 1u) != 0u, sameTexels = (how & 2u) != 0u;
        precise float fx[3], fy[3];
        precise double z[3];
        float s[3], t[3], q[3];
        for (uint i = 0u; i < 3u; ++i)
        {
            const float nq = p.q[i], oq = o.q[i];
            float older = g_push.back;
            if (stq && nq > 0.0f && oq > 0.0f)
            {
                precise float a = g_push.back * nq;
                precise float b = a + g_push.at * oq;
                older = divide(a, b);
            }
            precise float x = p.vx[i] + o.dx[i] * older;
            precise float y = p.vy[i] + o.dy[i] * older;
            fx[i] = x - (float)(shift & 0xFFFFu);
            fy[i] = y - (float)(shift >> 16);
            const double nz = asdouble(p.zlo[i], p.zhi[i]), oz = asdouble(o.zlo[i], o.zhi[i]);
            z[i] = nz + (oz - nz) * (double)older;
            s[i] = p.s[i], t[i] = p.t[i], q[i] = nq;
            if (stq && nq * oq > 0.0f)
            {
                precise float qq = nq + (oq - nq) * older;
                precise float ss, tt;
                if (sameTexels)
                {
                    ss = s[i] + (o.s[i] - s[i]) * older;
                    tt = t[i] + (o.t[i] - t[i]) * older;
                }
                else
                {
                    const float k = divide(qq, nq);
                    ss = s[i] * k;
                    tt = t[i] * k;
                }
                s[i] = ss, t[i] = tt, q[i] = qq;
            }
        }
        p.s.xyz = float3(s[0], s[1], s[2]);
        p.t.xyz = float3(t[0], t[1], t[2]);
        p.q.xyz = float3(q[0], q[1], q[2]);
        p.col.x = mixBytes(o.col.x, p.col.x);
        p.col.y = mixBytes(o.col.y, p.col.y);
        p.col.z = mixBytes(o.col.z, p.col.z);
        p.col.w = mixBytes(o.col.w, p.col.w) & 0xFFFFFFu;

        const uint4 sc = g_states[p.hdr.y].scissor;
        const int x0 = (int)sc.x, x1 = (int)sc.y, y0 = (int)sc.z, y1 = (int)sc.w;
        const float lowX = min(fx[0], min(fx[1], fx[2])), highX = max(fx[0], max(fx[1], fx[2]));
        const float lowY = min(fy[0], min(fy[1], fy[2])), highY = max(fy[0], max(fy[1], fy[2]));
        int4 box = int4(clamp((int)floor(lowX), x0, x1), clamp((int)floor(lowY), y0, y1), clamp((int)ceil(highX), x0, x1), clamp((int)ceil(highY), y0, y1));
        precise float denom = (fy[1] - fy[2]) * (fx[0] - fx[2]) + (fx[2] - fx[1]) * (fy[0] - fy[2]);
        bool draws = !(abs(denom) < 0.001f);
        int4 nat = box;
        precise float wide = highX - lowX, high = highY - lowY;
        if (wide <= 64.0f && high <= 64.0f)
        {
            precise float4 low = float4(lowX - 0.05f, lowY - 0.05f, lowX - 0.05f, lowY - 0.05f);
            precise float4 top = float4(highX + 0.05f, highY + 0.05f, highX + 0.05f, highY + 0.05f);
            precise float4 lowIn = low - float4(0.5f, 0.5f, 0.875f, 0.875f), topIn = top - float4(0.5f, 0.5f, 0.125f, 0.125f);
            nat = int4(max(box.xy, (int2)ceil(lowIn.xy)), min(box.zw, (int2)floor(topIn.xy)));
            box = int4(max(box.xy, (int2)ceil(lowIn.zw)), min(box.zw, (int2)floor(topIn.zw)));
            draws = draws && box.x <= box.z && box.y <= box.w;
        }
        p.box = draws ? box : int4(0, 0, -1, -1);
        p.vx = float4(fx[0], fx[1], fx[2], denom < 0.0f ? -1.0f : 1.0f);
        p.vy = float4(fy[0], fy[1], fy[2], divide(1.0f, abs(denom)));
        for (uint j = 0u; j < 3u; ++j)
            asuint(z[j], p.zlo[j], p.zhi[j]);
        precise double zb = z[2] + 0.5;
        const uint base = zb >= 4294967295.0 ? 0xFFFFFFFFu : zb > 0.0 ? (uint)zb : 0u;
        precise double d0 = z[0] - z[2], d1 = z[1] - z[2], rest = zb - (double)base;
        p.aux = float4(asfloat(base), (float)d0, (float)d1, (float)rest);
        p.aux2 = asfloat(asuint(nat));
        p.hdr.w = flags & ~(MOVING | 8u);
    }
    g_out[id.x] = p;
}
