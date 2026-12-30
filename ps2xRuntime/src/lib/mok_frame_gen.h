#pragma once
// Frame generation: where everything in a game picture was one picture before (mok_high_fps.cpp's worker makes it, the
// presenter's fg/vk_frame_gen.cpp uses it). Built on the primitive matching of mok_high_fps_match.h.
//
// The GS receives corners after projection: x and y in pixels, q = 1 / distance and z = 15360 * q. So (x/q, y/q, 1/q) is
// the point in the camera's space up to one fixed scaling, and for everything that stands still in the world the step
// from this picture to the one before is one 3x4 matrix. It is found from the matched primitives and gives motion to
// those that have no partner, mostly ground that is cut differently at the edges of the screen in every picture.

#include "mok_high_fps_match.h"
#include "vk/fg/frame_motion.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mokfg
{
    constexpr float kZPerQ = 15360.0f;

    struct Point
    {
        double x, y, w; // camera space, scaled
        double bx, by, bw;
    };
    struct CameraStep
    {
        bool valid = false;
        double m[3][4] = {};
        float inliers = 0.0f; // of the sampled primitives
        std::array<double, 3> apply(double x, double y, double w) const
        {
            std::array<double, 3> o{};
            for (int i = 0; i < 3; ++i)
                o[i] = m[i][0] * x + m[i][1] * y + m[i][2] * w + m[i][3];
            return o;
        }
    };

    // Pixels are taken from the middle of the picture, in units of 256, to keep the numbers alike.
    inline double unitX(float x) { return (x - 256.0) / 256.0; }
    inline double unitY(float y) { return (y - 224.0) / 256.0; }

    // Least squares over `use` (indices into p); false when the points do not span space.
    inline bool solveStep(const std::vector<Point> &p, const uint32_t *use, size_t n, CameraStep &out)
    {
        double a[4][7] = {};
        for (size_t k = 0; k < n; ++k)
        {
            const Point &q = p[use[k]];
            const double weight = 1.0 / (q.w * q.w); // errors count in pixels
            const double v[4] = {q.x, q.y, q.w, 1.0}, r[3] = {q.bx, q.by, q.bw};
            for (int i = 0; i < 4; ++i)
            {
                for (int j = 0; j < 4; ++j)
                    a[i][j] += weight * v[i] * v[j];
                for (int j = 0; j < 3; ++j)
                    a[i][4 + j] += weight * v[i] * r[j];
            }
        }
        double scale[4];
        for (int i = 0; i < 4; ++i)
            scale[i] = 1.0 / std::sqrt(std::max(a[i][i], 1e-30));
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 7; ++j)
                a[i][j] *= scale[i] * (j < 4 ? scale[j] : 1.0);
        for (int c = 0; c < 4; ++c)
        {
            int best = c;
            for (int r = c + 1; r < 4; ++r)
                if (std::fabs(a[r][c]) > std::fabs(a[best][c]))
                    best = r;
            if (!(std::fabs(a[best][c]) > 1e-9))
                return false;
            std::swap(a[c], a[best]);
            for (int r = 0; r < 4; ++r)
                if (r != c)
                {
                    const double f = a[r][c] / a[c][c];
                    for (int j = c; j < 7; ++j)
                        a[r][j] -= f * a[c][j];
                }
        }
        for (int o = 0; o < 3; ++o)
            for (int i = 0; i < 4; ++i)
                out.m[o][i] = a[i][4 + o] / a[i][i] * scale[i];
        return true;
    }
    inline double pixelError(const CameraStep &s, const Point &p)
    {
        const std::array<double, 3> b = s.apply(p.x, p.y, p.w);
        if (!(b[2] > 1e-6))
            return 1e9;
        return 256.0 * std::hypot(b[0] / b[2] - p.bx / p.bw, b[1] / b[2] - p.by / p.bw);
    }

    // The step most of the picture agrees on: random samples of four corners, then least squares over those that fit.
    inline CameraStep findStep(const std::vector<Point> &p)
    {
        CameraStep best;
        if (p.size() < 48u)
            return best;
        constexpr double kFits = 0.6; // pixels
        uint32_t seed = 0x2545F491u, most = 0;
        const auto random = [&] {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            return seed;
        };
        const size_t stride = std::max<size_t>(1u, p.size() / 400u);
        for (int round = 0; round < 60; ++round)
        {
            uint32_t pick[4];
            for (uint32_t &i : pick)
                i = random() % static_cast<uint32_t>(p.size());
            CameraStep s;
            if (!solveStep(p, pick, 4, s))
                continue;
            uint32_t fits = 0;
            for (size_t i = 0; i < p.size(); i += stride)
                fits += pixelError(s, p[i]) < kFits ? 1u : 0u;
            if (fits > most)
            {
                most = fits;
                best = s;
            }
        }
        std::vector<uint32_t> in;
        for (int round = 0; round < 3 && most; ++round)
        {
            in.clear();
            for (uint32_t i = 0; i < p.size(); ++i)
                if (pixelError(best, p[i]) < kFits * (round ? 1.0 : 2.0))
                    in.push_back(i);
            CameraStep s;
            if (in.size() < 24u || !solveStep(p, in.data(), in.size(), s))
                break;
            best = s;
        }
        best.inliers = float(in.size()) / float(p.size());
        best.valid = in.size() >= 24u && best.inliers >= 0.3f;
        return best;
    }

    struct BuildStats
    {
        uint32_t world = 0, byCamera = 0, unknown = 0, hud = 0, moving2d = 0;
        uint32_t refused = 0; // 1: too little found again, 2: no camera step
        float inliers = 0.0f;
    };

    inline bool triangles(const GSPrimitiveBatch &b) { return b.state.prim.type >= GS_PRIM_TRIANGLE && b.state.prim.type <= GS_PRIM_TRIFAN && b.vertexCount >= 3u; }
    inline bool flat(const GSPrimitiveBatch &b) // a 2D item: no perspective
    {
        if (b.state.prim.type == GS_PRIM_SPRITE || b.state.prim.fst)
            return true;
        return b.vertices[0].q == 1.0f && b.vertices[1].q == 1.0f && b.vertices[2].q == 1.0f;
    }

    // Haze and light shafts right in front of the camera: drawn over the whole picture, hardly seen, and the alpha test keeps
    // them out of the depth buffer. What is seen there is what stands behind them, so their motion must not count. (It did,
    // and generated pictures showed everything twice.) Half opaque and more: the layer itself is what is seen.
    inline bool faint(const GSPrimitiveBatch &b)
    {
        const uint64_t test = b.state.context.test;
        const uint32_t method = uint32_t(test >> 1) & 7u, aref = uint32_t(test >> 4) & 0xFFu, onFail = uint32_t(test >> 12) & 3u;
        if (!b.state.prim.abe || !(test & 1u) || (onFail != 1u && onFail != 3u)) // the failing pixels write colour, no depth
            return false;
        uint32_t alpha = 0;
        for (int k = 0; k < 3; ++k)
            alpha = std::max<uint32_t>(alpha, b.vertices[k].a); // 128 = opaque
        return alpha < 64u && (method == 0u || (method == 5u && alpha < aref) || (method == 6u && alpha <= aref));
    }

    // originX, originY: the display's offset in the buffer. partners: of matchPictures for `now`.
    inline BuildStats buildMotion(mokvk::FrameMotion &out, const mokhfps::Picture &now, const std::vector<mokhfps::Partner> &partners, const mokhfps::MatchStats &st,
                                  const uint32_t (&mainFbp)[2], float width, float height, float originX, float originY)
    {
        BuildStats r;
        out.usable = false;
        out.width = width;
        out.height = height;
        out.world.clear();
        out.hud.clear();
        const size_t n = now.prims.size();
        const auto isMain = [&](const GSPrimitiveBatch &b) { return b.state.context.frame.fbp == mainFbp[0] || b.state.context.frame.fbp == mainFbp[1]; };
        const auto goodQ = [](const GSPrimitiveBatch &b) { return b.vertices[0].q > 1e-5f && b.vertices[1].q > 1e-5f && b.vertices[2].q > 1e-5f; };
        const auto beforeXY = [](const GSPrimitiveBatch &a, int v, float &x, float &y) {
            x = a.vertices[v].x - a.state.context.xyoffset.ofx / 16.0f;
            y = a.vertices[v].y - a.state.context.xyoffset.ofy / 16.0f;
        };

        // A cut, a menu, a film: too little of the picture was there before.
        if (n < 64u || st.matched * 2u < st.prims || st.medianMove >= 60.0f)
        {
            r.refused = 1u;
            return r;
        }

        std::vector<Point> points;
        const size_t stride = std::max<size_t>(1u, n / 1500u);
        for (size_t i = 0; i < n; i += stride)
        {
            const GSPrimitiveBatch &b = *now.prims[i].prim;
            const mokhfps::Partner &p = partners[i];
            if (!p.prim || !p.sameTexels || !isMain(b) || !triangles(b) || flat(b) || !goodQ(b) || !goodQ(*p.prim))
                continue;
            const int v = int(i % 3u);
            float bx, by;
            beforeXY(*p.prim, v, bx, by);
            const double w = 1.0 / b.vertices[v].q, bw = 1.0 / p.prim->vertices[v].q;
            points.push_back({unitX(now.prims[i].x[v]) * w, unitY(now.prims[i].y[v]) * w, w, unitX(bx) * bw, unitY(by) * bw, bw});
        }
        const CameraStep camera = findStep(points);
        r.inliers = camera.inliers;
        if (!camera.valid && !st.usable)
        {
            r.refused = 2u;
            return r;
        }

        out.world.reserve(n * 3u);
        for (size_t i = 0; i < n; ++i)
        {
            const mokhfps::PrimInfo &info = now.prims[i];
            const GSPrimitiveBatch &b = *info.prim;
            const GSPrimitiveBatch *a = partners[i].prim;
            const bool sprite = b.state.prim.type == GS_PRIM_SPRITE;
            if (!isMain(b) || (!sprite && !triangles(b)) || (sprite && b.vertexCount < 2u))
                continue;
            const uint32_t blend = b.state.prim.abe ? static_cast<uint32_t>(b.state.context.alpha & 0xFFu) : 0x44u;
            if (!flat(b))
            {
                if (blend != 0x44u || b.state.context.zbuf.zmask || faint(b) || !goodQ(b)) // light and smoke have no place of their own
                    continue;
                mokvk::MotionVertex v[3];
                for (int k = 0; k < 3; ++k)
                {
                    const float w = 1.0f / b.vertices[k].q;
                    v[k] = {info.x[k] - originX, info.y[k] - originY, w, std::clamp(float(b.vertices[k].z) / kZPerQ, 0.0f, 1.0f), info.x[k] - originX, info.y[k] - originY, w};
                    if (a && goodQ(*a))
                    {
                        beforeXY(*a, k, v[k].bx, v[k].by);
                        v[k].bx -= originX;
                        v[k].by -= originY;
                        v[k].bw = 1.0f / a->vertices[k].q;
                    }
                    else if (camera.valid)
                    {
                        const std::array<double, 3> o = camera.apply(unitX(info.x[k]) * w, unitY(info.y[k]) * w, w);
                        if (o[2] > w * 0.05) // else behind the camera a picture ago
                        {
                            v[k].bx = float(o[0] / o[2] * 256.0 + 256.0) - originX;
                            v[k].by = float(o[1] / o[2] * 256.0 + 224.0) - originY;
                            v[k].bw = float(o[2]);
                        }
                    }
                }
                ++(a ? r.world : camera.valid ? r.byCamera : r.unknown);
                out.world.insert(out.world.end(), v, v + 3);
                continue;
            }

            // ---- 2D ----
            const float x0 = std::min({info.x[0], info.x[1], info.x[2]}) - originX, x1 = std::max({info.x[0], info.x[1], info.x[2]}) - originX;
            const float y0 = std::min({info.y[0], info.y[1], info.y[2]}) - originY, y1 = std::max({info.y[0], info.y[1], info.y[2]}) - originY;
            const float area = (std::min(x1, width) - std::max(x0, 0.0f)) * (std::min(y1, height) - std::max(y0, 0.0f));
            if (blend != 0x44u || x1 <= 0.0f || y1 <= 0.0f || x0 >= width || y0 >= height || area > 0.25f * width * height)
                continue; // glows and fades change smoothly between two pictures by themselves
            float corner[6][2], back[6][2] = {};
            const int count = sprite ? 6 : 3;
            const auto corners = [&](float (&c)[6][2], const auto &x, const auto &y) {
                for (int k = 0; k < 3; ++k)
                    c[k][0] = x[k], c[k][1] = y[k];
                if (!sprite)
                    return;
                const float q[4] = {x[0], y[0], x[1], y[1]};
                const int order[6][2] = {{0, 1}, {2, 1}, {2, 3}, {0, 1}, {2, 3}, {0, 3}};
                for (int k = 0; k < 6; ++k)
                    c[k][0] = q[order[k][0]], c[k][1] = q[order[k][1]];
            };
            corners(corner, info.x, info.y);
            float moved = 0.0f;
            if (a)
            {
                float bx[3], by[3];
                for (int k = 0; k < 3; ++k)
                {
                    const int from = std::min<int>(k, int(b.vertexCount) - 1);
                    beforeXY(*a, from, bx[k], by[k]);
                    moved = std::max(moved, std::hypot(bx[k] - info.x[k], by[k] - info.y[k]));
                }
                corners(back, bx, by);
            }
            if (a && moved > 0.1f) // fastened to something in the world: it moves with it
            {
                const float depth = std::clamp(float(b.vertices[0].z) / kZPerQ, 0.0f, 1.0f);
                for (int k = 0; k < count; ++k)
                    out.world.push_back({corner[k][0] - originX, corner[k][1] - originY, 1.0f, depth, back[k][0] - originX, back[k][1] - originY, 1.0f});
                ++r.moving2d;
                continue;
            }
            const float always = a && partners[i].sameTexels ? 0.0f : 1.0f;
            for (int k = 0; k < count; ++k)
                out.hud.push_back({corner[k][0] - originX, corner[k][1] - originY, always});
            ++r.hud;
        }
        out.usable = true;
        return r;
    }
}
