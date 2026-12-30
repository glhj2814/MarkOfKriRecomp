#pragma once
// Finds each primitive of one GS picture again in the picture before it, and moves its corners between the two.
// No dependencies beyond the GS types. The method and its thresholds were measured on a recording of the training
// yard (audits/high_fps/prototype): 97 to 99.5% of the primitives found; IMPLEMENTATION_PLAN.md has the numbers.

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace mokhfps
{
    struct PrimInfo
    {
        const GSPrimitiveBatch *prim = nullptr;
        uint64_t key = 0;             // draw state that must agree
        float x[3], y[3], u[3], w[3]; // pixels relative to XYOFFSET; texture coordinates after the division by q
        bool mainTarget = false;      // drawn into the picture itself, not into a texture
        bool repeated = false;        // looks like its neighbours (particles, letters): only position tells them apart
    };
    struct PrimRun
    {
        uint64_t key = 0;
        uint32_t first = 0, count = 0;
    };
    struct Picture
    {
        std::vector<PrimInfo> prims;
        std::vector<PrimRun> runs;
    };
    struct Partner
    {
        const GSPrimitiveBatch *prim = nullptr; // null: not found, drawn where the newer picture has it
        bool sameTexels = false;                // the texture coordinates agree too
    };
    struct MatchStats
    {
        uint32_t prims = 0, matched = 0;
        float medianMove = 0.0f;    // pixels, over the matched primitives of the 3D picture
        float unmatchedArea = 0.0f; // of the 3D picture, in screens; not counting what follows the camera
        float carriedArea = 0.0f;   // that part
        uint32_t carried = 0;
        bool camera = false;
        bool usable = false;
    };

    constexpr float kTexelTolerance = 4e-3f; // of a texture
    constexpr float kMaxMove = 64.0f;        // pixels a corner may move in one vblank
    constexpr float kMaxLinkedMove = 200.0f; // the same if its neighbour moved with it (a kick, a swung weapon)
    constexpr float kMaxSpriteMove = 16.0f;
    constexpr uint32_t kRunLookahead = 96u, kPrimLookahead = 24u;

    // mainFbp: the two display buffers. They alternate, so which of them is drawn or sampled says nothing.
    inline uint64_t primKey(const GSPrimitiveBatch &b, const uint32_t (&mainFbp)[2])
    {
        const GSContext &c = b.state.context;
        const GSTex0Reg &t = c.tex0;
        const GSPrimReg &p = b.state.prim;
        const bool mainTarget = c.frame.fbp == mainFbp[0] || c.frame.fbp == mainFbp[1];
        const bool mainTexture = p.tme && (t.tbp0 == mainFbp[0] * 32u || t.tbp0 == mainFbp[1] * 32u);
        uint64_t h = 0xCBF29CE484222325ull;
        const auto mix = [&h](uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; };
        mix(mainTarget ? ~0ull : c.frame.fbp);
        if (p.tme)
        {
            mix(mainTexture ? ~0ull : t.tbp0);
            mix(uint64_t(t.tbw) | uint64_t(t.psm) << 8 | uint64_t(t.tw) << 16 | uint64_t(t.th) << 24 | uint64_t(t.tcc) << 32 |
                uint64_t(t.tfx) << 40 | uint64_t(t.cpsm) << 48 | uint64_t(t.csm) << 56);
            mix(uint64_t(t.cbp) | uint64_t(t.csa) << 32);
        }
        mix(c.alpha);
        mix(c.test);
        mix(uint64_t(p.type) | uint64_t(p.iip) << 8 | uint64_t(p.tme) << 9 | uint64_t(p.fge) << 10 | uint64_t(p.abe) << 11 |
            uint64_t(p.aa1) << 12 | uint64_t(p.fst) << 13 | uint64_t(p.ctxt) << 14 | uint64_t(b.vertexCount) << 16);
        return h;
    }

    inline PrimInfo describe(const GSPrimitiveBatch &b, const uint32_t (&mainFbp)[2])
    {
        PrimInfo i;
        i.prim = &b;
        i.key = primKey(b, mainFbp);
        i.mainTarget = b.state.context.frame.fbp == mainFbp[0] || b.state.context.frame.fbp == mainFbp[1];
        const float ox = b.state.context.xyoffset.ofx / 16.0f, oy = b.state.context.xyoffset.ofy / 16.0f;
        const uint32_t n = std::clamp<uint32_t>(b.vertexCount, 1u, 3u);
        for (uint32_t v = 0; v < 3u; ++v)
        {
            const GSVertex &s = b.vertices[std::min(v, n - 1u)];
            i.x[v] = s.x - ox;
            i.y[v] = s.y - oy;
            if (!b.state.prim.tme)
                i.u[v] = i.w[v] = 0.0f;
            else if (b.state.prim.fst)
            {
                i.u[v] = s.u / (16.0f * std::max<uint32_t>(b.state.textureWidth, 1u));
                i.w[v] = s.v / (16.0f * std::max<uint32_t>(b.state.textureHeight, 1u));
            }
            else
            {
                const float q = std::fabs(s.q) < 1e-20f ? 1.0f : s.q;
                i.u[v] = s.s / q;
                i.w[v] = s.t / q;
            }
        }
        return i;
    }

    // `parallel(count, work)` calls work(0) to work(count - 1), in any order and on any threads, and returns when all
    // are done. The result does not depend on how.
    constexpr uint32_t kPiece = 512u; // primitives
    inline uint32_t pieces(size_t n) { return static_cast<uint32_t>((n + kPiece - 1u) / kPiece); }

    // Written so that a NaN never counts as equal or near.
    inline bool sameTexels(const PrimInfo &a, const PrimInfo &b)
    {
        for (int v = 0; v < 3; ++v)
            if (!(std::fabs(a.u[v] - b.u[v]) < kTexelTolerance && std::fabs(a.w[v] - b.w[v]) < kTexelTolerance))
                return false;
        return true;
    }
    inline bool sameShape(const PrimInfo &a, const PrimInfo &b)
    {
        for (int v = 0; v < 3; ++v)
        {
            const int n = (v + 1) % 3;
            const float ax = a.x[v] - a.x[n], ay = a.y[v] - a.y[n], bx = b.x[v] - b.x[n], by = b.y[v] - b.y[n];
            if (!(std::hypot(ax - bx, ay - by) < 1.5f + 0.15f * std::hypot(bx, by)))
                return false;
        }
        return true;
    }
    inline float moved(const PrimInfo &a, const PrimInfo &b)
    {
        float d = 0.0f;
        for (int v = 0; v < 3; ++v)
        {
            const float m = std::hypot(b.x[v] - a.x[v], b.y[v] - a.y[v]);
            d = m <= 1e6f ? std::max(d, m) : 1e9f; // a NaN lands here too
        }
        return d;
    }
    inline bool nearEnough(const PrimInfo &a, const PrimInfo &b)
    {
        return moved(a, b) < (b.prim->state.prim.type == GS_PRIM_SPRITE ? kMaxSpriteMove : kMaxMove);
    }
    // Further than usual, but together with the triangle before or after it: they share an edge in both pictures.
    inline bool movedWithNeighbour(const PrimInfo *a, uint32_t p, uint32_t n, const PrimInfo *b, uint32_t q, uint32_t m)
    {
        if (b[q].prim->state.prim.type == GS_PRIM_SPRITE || a[p].repeated || b[q].repeated || !(moved(a[p], b[q]) < kMaxLinkedMove))
            return false;
        for (const int d : {-1, 1})
        {
            const int64_t p2 = int64_t(p) + d, q2 = int64_t(q) + d;
            if (p2 < 0 || q2 < 0 || p2 >= n || q2 >= m || !sameTexels(a[p2], b[q2]))
                continue;
            uint32_t shared = 0;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    shared += b[q].x[i] == b[q2].x[j] && b[q].y[i] == b[q2].y[j] && a[p].x[i] == a[p2].x[j] && a[p].y[i] == a[p2].y[j] ? 1u : 0u;
            if (shared >= 2u)
                return true;
        }
        return false;
    }
    inline bool sameColour(const PrimInfo &a, const PrimInfo &b)
    {
        for (uint32_t v = 0; v < 3u; ++v)
        {
            const GSVertex &p = a.prim->vertices[v], &q = b.prim->vertices[v];
            if (std::abs(p.r - q.r) > 40 || std::abs(p.g - q.g) > 40 || std::abs(p.b - q.b) > 40 || std::abs(p.a - q.a) > 40)
                return false;
        }
        return true;
    }

    template <typename Parallel>
    void makePicture(Picture &p, const std::vector<const GSPrimitiveBatch *> &prims, const uint32_t (&mainFbp)[2], Parallel &&parallel)
    {
        const uint32_t n = static_cast<uint32_t>(prims.size());
        p.prims.resize(n);
        p.runs.clear();
        parallel(pieces(n), [&](uint32_t piece) {
            for (uint32_t i = piece * kPiece; i < std::min(n, (piece + 1u) * kPiece); ++i)
                p.prims[i] = describe(*prims[i], mainFbp);
        });
        for (uint32_t i = 0; i < n; ++i)
        {
            if (p.runs.empty() || p.runs.back().key != p.prims[i].key)
                p.runs.push_back({p.prims[i].key, i, 0u});
            ++p.runs.back().count;
        }
        parallel(pieces(n), [&](uint32_t piece) {
            const uint32_t from = piece * kPiece, to = std::min(n, from + kPiece);
            auto r = std::upper_bound(p.runs.begin(), p.runs.end(), from, [](uint32_t i, const PrimRun &run) { return i < run.first; }) - 1;
            for (uint32_t i = from; i < to; ++i)
            {
                if (i >= r->first + r->count)
                    ++r;
                PrimInfo &a = p.prims[i];
                for (uint32_t k = 1; k <= 2u && !a.repeated; ++k)
                    a.repeated = (i >= r->first + k && sameTexels(a, p.prims[i - k])) || (i + k < r->first + r->count && sameTexels(a, p.prims[i + k]));
            }
        });
    }

    // Walks two sequences in step. Where they differ it skips as little as possible until two in a row agree again.
    // Looking far ahead costs look * look; after 32 failures in a row (a cut) it only looks 4 ahead until something agrees.
    template <typename Equal, typename Pair>
    void align(uint32_t n, uint32_t m, uint32_t look, Equal &&equal, Pair &&pair)
    {
        uint32_t i = 0, j = 0, failed = 0;
        while (i < n && j < m)
        {
            if (equal(i, j))
            {
                failed = 0;
                pair(i++, j++);
                continue;
            }
            bool found = false;
            const uint32_t reach = failed < 32u ? look : std::min(look, 4u);
            for (uint32_t s = 1; s < reach && !found; ++s)
                for (uint32_t a = 0; a <= s && !found; ++a)
                {
                    const uint32_t ii = i + a, jj = j + s - a;
                    if (ii < n && jj < m && equal(ii, jj) && (ii + 1u >= n || jj + 1u >= m || equal(ii + 1u, jj + 1u)))
                    {
                        i = ii;
                        j = jj;
                        found = true;
                    }
                }
            if (!found)
            {
                ++i;
                ++j;
                ++failed;
            }
        }
    }

    inline void matchRuns(const Picture &before, const Picture &now, uint32_t i, uint32_t j, std::vector<Partner> &partners)
    {
        const PrimRun &ra = before.runs[i], &rb = now.runs[j];
        const PrimInfo *a = &before.prims[ra.first], *b = &now.prims[rb.first];
        Partner *out = &partners[rb.first];
        if (ra.count == rb.count)
        {
            uint32_t texels = 0, shapes = 0;
            for (uint32_t k = 0; k < rb.count; ++k)
            {
                texels += sameTexels(a[k], b[k]) ? 1u : 0u;
                shapes += sameShape(a[k], b[k]) ? 1u : 0u;
            }
            if (texels * 10u >= rb.count * 9u || shapes * 20u >= rb.count * 19u)
            {
                for (uint32_t k = 0; k < rb.count; ++k)
                {
                    const bool t = sameTexels(a[k], b[k]), s = sameShape(a[k], b[k]);
                    const bool ok = b[k].repeated || a[k].repeated ? s && sameColour(a[k], b[k]) : t || s;
                    if (ok && (nearEnough(a[k], b[k]) || (t && movedWithNeighbour(a, k, ra.count, b, k, rb.count))))
                        out[k] = {a[k].prim, t};
                }
                return;
            }
        }
        // Clipping or level of detail changed the run: pair what has the same texture coordinates.
        align(ra.count, rb.count, kPrimLookahead, [&](uint32_t p, uint32_t q) { return sameTexels(a[p], b[q]); },
              [&](uint32_t p, uint32_t q) {
                  if (!a[p].repeated && !b[q].repeated && (nearEnough(a[p], b[q]) || movedWithNeighbour(a, p, ra.count, b, q, rb.count)))
                      out[q] = {a[p].prim, true};
              });
    }

    // Where the camera was one picture ago, worked out from the primitives that were found again. A point of the
    // world at (x, y) with q = 1/w was at x' = m0.p / m2.p, y' = m1.p / m2.p with q' = q / m2.p, p = (x, y, 1, q);
    // each row is linear in what is known. Primitives that were not found (large walls that are clipped anew in every
    // picture while the camera turns) are carried back with it. x, y and q are scaled to about 1 here.
    struct Camera
    {
        bool found = false;
        double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
        double perQ = 1.0, zPerQ = 0.0;
        uint32_t samples = 0, agree = 0;

        bool older(double x, double y, double q, double &ox, double &oy, double &oq) const
        {
            const double p[4] = {x / 256.0 - 1.0, y / 256.0 - 1.0, 1.0, q * perQ};
            double r[3];
            for (int i = 0; i < 3; ++i)
                r[i] = m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] * p[3];
            if (!(r[2] > 0.05 && r[2] < 20.0))
                return false; // was beside or behind the camera
            ox = (r[0] / r[2] + 1.0) * 256.0;
            oy = (r[1] / r[2] + 1.0) * 256.0;
            oq = q / r[2];
            return true;
        }
    };
    struct CameraSample
    {
        double x, y, q, ox, oy, oq, dz;
    };
    // Least squares for all three rows, held very lightly to "nothing moved" where the samples leave it open.
    inline bool solveCamera(const std::vector<CameraSample> &s, const std::vector<uint32_t> &use, Camera &c)
    {
        double a[4][7] = {};
        for (const uint32_t k : use)
        {
            const double p[4] = {s[k].x / 256.0 - 1.0, s[k].y / 256.0 - 1.0, 1.0, s[k].q * c.perQ};
            const double w = s[k].q / s[k].oq;
            const double d[3] = {(s[k].ox / 256.0 - 1.0) * w - p[0], (s[k].oy / 256.0 - 1.0) * w - p[1], w - 1.0};
            for (int i = 0; i < 4; ++i)
            {
                for (int j = 0; j < 4; ++j)
                    a[i][j] += p[i] * p[j];
                for (int j = 0; j < 3; ++j)
                    a[i][4 + j] += p[i] * d[j];
            }
        }
        const double hold = 1e-9 * (a[0][0] + a[1][1] + a[2][2] + a[3][3]);
        for (int i = 0; i < 4; ++i)
            a[i][i] += hold;
        for (int i = 0; i < 4; ++i)
        {
            int best = i;
            for (int k = i + 1; k < 4; ++k)
                if (std::fabs(a[k][i]) > std::fabs(a[best][i]))
                    best = k;
            if (!(std::fabs(a[best][i]) > 1e-30))
                return false;
            std::swap(a[i], a[best]);
            for (int k = 0; k < 4; ++k)
            {
                if (k == i)
                    continue;
                const double f = a[k][i] / a[i][i];
                for (int j = i; j < 7; ++j)
                    a[k][j] -= f * a[i][j];
            }
        }
        for (int r = 0; r < 3; ++r)
            for (int i = 0; i < 4; ++i)
                c.m[r][i] = a[i][4 + r] / a[i][i] + (r == i ? 1.0 : 0.0);
        return true;
    }
    inline void agreeing(const std::vector<CameraSample> &s, const Camera &c, double pixels, std::vector<uint32_t> &out)
    {
        out.clear();
        for (uint32_t k = 0; k < s.size(); ++k)
        {
            double x, y, q;
            if (c.older(s[k].x, s[k].y, s[k].q, x, y, q) && std::fabs(x - s[k].ox) < pixels && std::fabs(y - s[k].oy) < pixels)
                out.push_back(k);
        }
    }
    inline bool ofTheWorld(const PrimInfo &p)
    {
        const GSPrimitiveBatch &b = *p.prim;
        return p.mainTarget && b.state.prim.tme && !b.state.prim.fst && b.state.prim.type != GS_PRIM_SPRITE && b.vertexCount >= 3u &&
               b.vertices[0].q > 0.0f && b.vertices[1].q > 0.0f && b.vertices[2].q > 0.0f;
    }
    // PS2X_HFPS_BEFORE=1: without the changes of 28 December 2026, to compare in one and the same program.
    inline bool asBefore()
    {
        static const bool s_before = std::getenv("PS2X_HFPS_BEFORE") != nullptr;
        return s_before;
    }
    // How much of the picture a triangle covers, in pixels, about.
    inline float covers(const PrimInfo &p, float width, float height)
    {
        const float x0 = std::clamp(std::min({p.x[0], p.x[1], p.x[2]}), 0.0f, width), x1 = std::clamp(std::max({p.x[0], p.x[1], p.x[2]}), 0.0f, width);
        const float y0 = std::clamp(std::min({p.y[0], p.y[1], p.y[2]}), 0.0f, height), y1 = std::clamp(std::max({p.y[0], p.y[1], p.y[2]}), 0.0f, height);
        const float triangle = std::fabs((p.x[1] - p.x[0]) * (p.y[2] - p.y[0]) - (p.x[2] - p.x[0]) * (p.y[1] - p.y[0])) * 0.5f, box = (x1 - x0) * (y1 - y0);
        return triangle < box ? triangle : box;
    }
    template <typename Parallel>
    Camera findCamera(const Picture &now, const std::vector<Partner> &partners, Parallel &&parallel)
    {
        Camera c;
        std::vector<uint32_t> known;
        // Every primitive of small pictures, every second to fifth of large ones.
        const uint32_t count = static_cast<uint32_t>(now.prims.size()), step = std::max<uint32_t>(1u, count / 6000u);
        std::vector<uint8_t> fits(count / step + 1u, 0u);
        constexpr uint32_t kGather = 1024u;
        parallel(static_cast<uint32_t>((fits.size() + kGather - 1u) / kGather), [&](uint32_t piece) {
            for (uint32_t i = piece * kGather; i < std::min<uint32_t>(static_cast<uint32_t>(fits.size()), (piece + 1u) * kGather); ++i)
                if (const uint32_t k = i * step; k < count)
                    fits[i] = partners[k].prim && partners[k].sameTexels && !now.prims[k].repeated && ofTheWorld(now.prims[k]) && partners[k].prim->vertices[0].q > 0.0f;
        });
        known.reserve(fits.size());
        for (uint32_t i = 0; i < fits.size(); ++i)
            if (fits[i])
                known.push_back(i * step);
        constexpr uint32_t kSamples = 400u, kPool = 1600u, kLargeSamples = 130u;
        if (known.size() < 100u)
            return c;
        const auto sample = [&](uint32_t k) {
            const GSPrimitiveBatch &a = *partners[k].prim, &b = *now.prims[k].prim;
            return CameraSample{now.prims[k].x[0], now.prims[k].y[0], b.vertices[0].q, a.vertices[0].x - a.state.context.xyoffset.ofx / 16.0f,
                                a.vertices[0].y - a.state.context.xyoffset.ofy / 16.0f, a.vertices[0].q, a.vertices[0].z - b.vertices[0].z};
        };
        // The surfaces with the most triangles, each with up to kEach corners from all over it.
        constexpr size_t kGroups = 24u, kEach = 200u;
        constexpr double kAgree = 0.12;
        // Counts per surface in a small table: the order within a surface stays that of drawing.
        struct Surface
        {
            uint64_t key;
            uint32_t count, first;
            float area;
            uint32_t place; // one of its primitives, in `known`
        };
        std::vector<Surface> groups;
        std::vector<uint32_t> table(4096u, UINT32_MAX), surfaceOf(known.size());
        for (uint32_t i = 0; i < known.size(); ++i)
        {
            const uint64_t key = now.prims[known[i]].key;
            uint32_t slot = static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 52);
            while (table[slot] != UINT32_MAX && groups[table[slot]].key != key)
                slot = (slot + 1u) & 4095u;
            if (table[slot] == UINT32_MAX)
            {
                if (groups.size() >= 3000u) // more surfaces than any picture of the game has
                    return c;
                table[slot] = static_cast<uint32_t>(groups.size());
                groups.push_back({key, 0u, 0u, 0.0f, i});
            }
            surfaceOf[i] = table[slot];
            ++groups[table[slot]].count;
        }
        for (uint32_t i = 1; i < groups.size(); ++i)
            groups[i].first = groups[i - 1u].first + groups[i - 1u].count;
        std::vector<uint32_t> bySurface(known.size()), next;
        for (const Surface &g : groups)
            next.push_back(g.first);
        for (uint32_t i = 0; i < known.size(); ++i)
            bySurface[next[surfaceOf[i]]++] = known[i];
        std::sort(groups.begin(), groups.end(), [](const Surface &a, const Surface &b) { return a.count != b.count ? a.count > b.count : a.first < b.first; });
        size_t most = 0;
        while (most < std::min(groups.size(), kGroups) && groups[most].count >= 40u)
            ++most;
        const std::vector<uint32_t> all = known;
        // Half of the samples from everywhere, half mostly from what is near: far corners hardly move, so they agree
        // with an estimate that is many pixels off right in front of the camera.
        if (known.size() > kPool)
        {
            for (uint32_t i = 0; i < kPool; ++i)
                known[i] = known[size_t(i) * known.size() / kPool];
            known.resize(kPool);
        }
        std::vector<std::pair<float, uint32_t>> byDepth; // nearest first
        for (const uint32_t k : known)
            byDepth.push_back({-now.prims[k].prim->vertices[0].q, k});
        std::sort(byDepth.begin(), byDepth.end());
        std::vector<CameraSample> s;
        double sum = 0.0;
        for (uint32_t i = 0; i < kSamples; ++i)
        {
            const double f = (i / 2u) / (kSamples / 2.0);
            const uint32_t k = byDepth[static_cast<size_t>((i & 1u ? f : f * f * f) * byDepth.size())].second;
            s.push_back(sample(k));
            sum += s.back().q;
        }
        c.perQ = s.size() / sum;
        const Camera none = c;
        // Characters move by themselves, so not everything follows the camera. But each surface of the world moves as
        // one piece, exactly as the camera says: work it out from every large surface alone and keep the answer that
        // most of the samples agree with. (Starting from a few random corners ended in answers that suited everything
        // far away and were many pixels off in front of the camera.) Corners agree within 0.05 pixels, so the vote is
        // strict, and the answer is not worked out again from all that agree: parts of characters that move almost with
        // the camera pass any limit and spoiled it.
        std::vector<uint32_t> best;
        std::vector<std::pair<Camera, std::vector<uint32_t>>> answers(most);
        const auto ask = [&](size_t from, size_t to) {
            parallel(static_cast<uint32_t>((to - from + 2u) / 3u), [&](uint32_t piece) {
            std::vector<uint32_t> agree;
            std::vector<CameraSample> own;
            for (size_t g = from + piece * 3u; g < std::min<size_t>(to, from + piece * 3u + 3u); ++g)
            {
                own.clear();
                agree.clear();
                const size_t corners = std::min<size_t>(kEach, groups[g].count);
                for (size_t i = 0; i < corners; ++i)
                {
                    own.push_back(sample(bySurface[groups[g].first + i * groups[g].count / corners]));
                    agree.push_back(static_cast<uint32_t>(i));
                }
                Camera guess = none;
                bool ok = solveCamera(own, agree, guess);
                for (const double pixels : {1.0, 0.25, 0.15})
                {
                    if (!ok)
                        break;
                    agreeing(own, guess, pixels, agree);
                    ok = agree.size() >= 30u && agree.size() * 2u >= own.size() && solveCamera(own, agree, guess);
                }
                if (ok)
                {
                    answers[g].first = guess;
                    agreeing(s, guess, kAgree, answers[g].second);
                }
            }
            });
        };
        const auto vote = [&] {
            best.clear();
            for (const auto &[guess, agree] : answers)
                if (agree.size() > best.size())
                {
                    best = agree;
                    c = guess;
                }
        };
        ask(0u, most);
        vote();
        // Fewer than usual agree. In a fight the characters have most of the triangles, and the ground and walls few but large
        // ones: so ask the surfaces that cover most of the picture too, and let the largest triangles vote as well.
        if (best.size() * 20u < s.size() * 9u && !asBefore())
        {
            constexpr size_t kLarge = 9u;
            std::vector<std::pair<float, uint32_t>> order(all.size()); // the largest first
            parallel(pieces(all.size()), [&](uint32_t piece) {
                for (size_t i = size_t(piece) * kPiece; i < std::min(all.size(), (size_t(piece) + 1u) * kPiece); ++i)
                    order[i] = {-covers(now.prims[all[i]], 512.0f, 448.0f), static_cast<uint32_t>(i)};
            });
            std::vector<float> area(groups.size(), 0.0f);
            for (size_t i = 0; i < all.size(); ++i)
                area[surfaceOf[i]] -= order[i].first;
            for (Surface &g : groups)
                g.area = area[surfaceOf[g.place]];
            std::sort(groups.begin() + static_cast<ptrdiff_t>(most), groups.end(), [](const Surface &a, const Surface &b) { return a.area != b.area ? a.area > b.area : a.first < b.first; });
            size_t kept = most;
            for (size_t g = most; g < groups.size() && kept < most + kLarge; ++g)
                if (groups[g].count >= 30u)
                    std::swap(groups[kept++], groups[g]);
            const auto last = order.begin() + static_cast<ptrdiff_t>(std::min<size_t>(kLargeSamples, order.size()));
            std::partial_sort(order.begin(), last, order.end());
            for (auto i = order.begin(); i != last; ++i)
                s.push_back(sample(all[i->second]));
            for (size_t g = 0; g < most; ++g)
                if (!answers[g].second.empty())
                    agreeing(s, answers[g].first, kAgree, answers[g].second);
            answers.resize(kept);
            ask(most, kept);
            vote();
        }
        c.samples = static_cast<uint32_t>(s.size());
        c.agree = static_cast<uint32_t>(best.size());
        c.found = best.size() >= 60u && best.size() * 6u >= s.size();
        if (!c.found)
            return c;
        double zq = 0.0, qq = 0.0; // depth is a straight line over q
        for (const uint32_t k : best)
        {
            const double d = s[k].oq - s[k].q;
            zq += s[k].dz * d;
            qq += d * d;
        }
        c.zPerQ = qq > 0.0 ? zq / qq : 0.0;
        return c;
    }
    // Moves a primitive that was not found to where the camera had it at the time in between (at: 1 = now). Blends what
    // stands before the division by depth, so a corner that was beside the camera one picture ago is no problem.
    // False: draw it where it is.
    inline bool carryBack(GSPrimitiveBatch &out, const Camera &c, double at)
    {
        const double ofx = out.state.context.xyoffset.ofx / 16.0, ofy = out.state.context.xyoffset.ofy / 16.0, back = 1.0 - at;
        for (uint32_t i = 0; i < 3u; ++i)
        {
            GSVertex &v = out.vertices[i];
            const double p[4] = {(v.x - ofx) / 256.0 - 1.0, (v.y - ofy) / 256.0 - 1.0, 1.0, v.q * c.perQ};
            double r[3];
            for (int k = 0; k < 3; ++k)
                r[k] = at * (k == 2 ? 1.0 : p[k]) + back * (c.m[k][0] * p[0] + c.m[k][1] * p[1] + c.m[k][2] * p[2] + c.m[k][3] * p[3]);
            if (!(r[2] > 0.05 && r[2] < 20.0))
                return false;
            const double x = (r[0] / r[2] + 1.0) * 256.0 + ofx, y = (r[1] / r[2] + 1.0) * 256.0 + ofy, q = v.q / r[2];
            if (!(std::fabs(x) < 16000.0 && std::fabs(y) < 16000.0))
                return false;
            v.z = std::max(0.0, v.z + (q - v.q) * c.zPerQ);
            v.s = static_cast<float>(v.s / r[2]);
            v.t = static_cast<float>(v.t / r[2]);
            v.q = static_cast<float>(q);
            v.x = static_cast<float>(x);
            v.y = static_cast<float>(y);
        }
        return true;
    }

    template <typename Parallel>
    MatchStats matchPictures(const Picture &before, const Picture &now, float width, float height, std::vector<Partner> &partners, Camera &camera, Parallel &&parallel)
    {
        partners.assign(now.prims.size(), Partner{});
        // Which runs belong together is a walk from the start; what is inside them is not. Pieces of about kPiece.
        std::vector<std::pair<uint32_t, uint32_t>> pairs;
        std::vector<uint32_t> starts;
        uint32_t held = kPiece;
        align(static_cast<uint32_t>(before.runs.size()), static_cast<uint32_t>(now.runs.size()), kRunLookahead,
              [&](uint32_t i, uint32_t j) { return before.runs[i].key == now.runs[j].key; },
              [&](uint32_t i, uint32_t j) {
                  if (held >= kPiece)
                  {
                      starts.push_back(static_cast<uint32_t>(pairs.size()));
                      held = 0u;
                  }
                  pairs.push_back({i, j});
                  held += now.runs[j].count;
              });
        starts.push_back(static_cast<uint32_t>(pairs.size()));
        parallel(static_cast<uint32_t>(starts.size() - 1u), [&](uint32_t piece) {
            for (uint32_t k = starts[piece]; k < starts[piece + 1u]; ++k)
                matchRuns(before, now, pairs[k].first, pairs[k].second, partners);
        });

        camera = findCamera(now, partners, parallel);
        MatchStats st;
        st.camera = camera.found;
        st.prims = static_cast<uint32_t>(now.prims.size());
        const uint32_t n = st.prims;
        struct Part
        {
            uint32_t matched = 0, carried = 0;
            float unmatchedArea = 0.0f, carriedArea = 0.0f;
        };
        std::vector<Part> parts(pieces(n));
        std::vector<float> moves(n / 8u + 1u, -1.0f); // of every eighth primitive; below 0: none
        parallel(pieces(n), [&](uint32_t piece) {
            Part &part = parts[piece];
            // Partners point into `before`'s primitives, so their positions are worked out again here.
            for (uint32_t k = piece * kPiece; k < std::min(n, (piece + 1u) * kPiece); ++k)
            {
                const PrimInfo &b = now.prims[k];
                const bool sprite = b.prim->state.prim.type == GS_PRIM_SPRITE;
                if (partners[k].prim)
                {
                    ++part.matched;
                    if (!sprite && (k & 7u) == 0u)
                    {
                        const GSPrimitiveBatch &a = *partners[k].prim;
                        moves[k / 8u] = std::hypot(b.x[0] - (a.vertices[0].x - a.state.context.xyoffset.ofx / 16.0f),
                                                   b.y[0] - (a.vertices[0].y - a.state.context.xyoffset.ofy / 16.0f));
                    }
                    continue;
                }
                if (sprite)
                    continue;
                const float x0 = std::clamp(std::min({b.x[0], b.x[1], b.x[2]}), 0.0f, width), x1 = std::clamp(std::max({b.x[0], b.x[1], b.x[2]}), 0.0f, width);
                const float y0 = std::clamp(std::min({b.y[0], b.y[1], b.y[2]}), 0.0f, height), y1 = std::clamp(std::max({b.y[0], b.y[1], b.y[2]}), 0.0f, height);
                const float triangle = std::fabs((b.x[1] - b.x[0]) * (b.y[2] - b.y[0]) - (b.x[2] - b.x[0]) * (b.y[1] - b.y[0])) * 0.5f;
                const float box = (x1 - x0) * (y1 - y0);
                const float area = (triangle < box ? triangle : box) / (width * height);
                GSPrimitiveBatch between;
                if (camera.found && ofTheWorld(b) && carryBack(between = *b.prim, camera, 0.5))
                {
                    ++part.carried;
                    part.carriedArea += area;
                }
                else
                    part.unmatchedArea += area;
            }
        });
        for (const Part &part : parts)
        {
            st.matched += part.matched;
            st.unmatchedArea += part.unmatchedArea;
            st.carried += part.carried;
            st.carriedArea += part.carriedArea;
        }
        moves.erase(std::remove_if(moves.begin(), moves.end(), [](float m) { return !(m >= 0.0f); }), moves.end());
        if (!moves.empty())
        {
            std::nth_element(moves.begin(), moves.begin() + moves.size() / 2u, moves.end());
            st.medianMove = moves[moves.size() / 2u];
        }
        // A cut or teleport: little is found again, or everything moved a long way. With the picture moving, large
        // surfaces that stay behind would tear away from their neighbours. With the camera known the ground and walls are carried
        // along, so what is left then are mostly layers of haze and light over them; those may cover more.
        const bool nearlyAll = !asBefore() && st.camera && (st.matched + st.carried) * 20u >= st.prims * 19u;
        st.usable = st.prims >= 64u && (st.matched + st.carried) * 4u >= st.prims * 3u && st.matched * 2u >= st.prims && (st.camera || st.medianMove < 40.0f) &&
                    (st.medianMove < 1.0f || st.unmatchedArea < (nearlyAll ? 2.0f : 0.5f));
        return st;
    }

    // `out` is a copy of the newer picture's primitive; at = 0 is the older picture, 1 the newer one.
    inline void blendPrim(GSPrimitiveBatch &out, const Partner &from, float at)
    {
        const GSPrimitiveBatch &a = *from.prim;
        const float back = 1.0f - at;
        const float ax = a.state.context.xyoffset.ofx / 16.0f, ay = a.state.context.xyoffset.ofy / 16.0f;
        const float bx = out.state.context.xyoffset.ofx / 16.0f, by = out.state.context.xyoffset.ofy / 16.0f;
        const auto byteMix = [&](uint8_t o, uint8_t n) { // std::lround of what is never below 0, without fifteen calls a triangle
            const float v = n + (float(o) - float(n)) * back;
            const int whole = static_cast<int>(v);
            return static_cast<uint8_t>(whole + (v - static_cast<float>(whole) >= 0.5f ? 1 : 0));
        };
        for (uint32_t i = 0; i < std::min<uint32_t>(out.vertexCount, 3u); ++i)
        {
            GSVertex &n = out.vertices[i];
            const GSVertex &o = a.vertices[i];
            // What moves in a straight line in the world does so on the screen only at constant depth: weigh by it.
            const bool deep = out.state.prim.tme && !out.state.prim.fst && n.q > 0.0f && o.q > 0.0f;
            const float older = deep ? back * n.q / (back * n.q + at * o.q) : back;
            n.x += ((o.x - ax) - (n.x - bx)) * older;
            n.y += ((o.y - ay) - (n.y - by)) * older;
            n.z += (o.z - n.z) * older;
            n.r = byteMix(o.r, n.r);
            n.g = byteMix(o.g, n.g);
            n.b = byteMix(o.b, n.b);
            n.a = byteMix(o.a, n.a);
            n.fog = byteMix(o.fog, n.fog);
            if (!out.state.prim.tme || out.state.prim.fst || !(n.q * o.q > 0.0f))
                continue;
            const float q = n.q + (o.q - n.q) * older;
            if (from.sameTexels) // s = u*q and t = v*q: moving all three keeps u and v
            {
                n.s += (o.s - n.s) * older;
                n.t += (o.t - n.t) * older;
            }
            else // scrolling textures: the newer picture's texels, at the depth in between
            {
                n.s *= q / n.q;
                n.t *= q / n.q;
            }
            n.q = q;
        }
    }
    inline bool samePlace(const GSPrimitiveBatch &a, const GSPrimitiveBatch &b)
    {
        return a.state.context.xyoffset.ofx == b.state.context.xyoffset.ofx && a.state.context.xyoffset.ofy == b.state.context.xyoffset.ofy &&
               std::memcmp(a.vertices.data(), b.vertices.data(), sizeof(GSVertex) * std::min<uint32_t>(b.vertexCount, 3u)) == 0;
    }
}
