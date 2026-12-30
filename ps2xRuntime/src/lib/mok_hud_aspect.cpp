// Widescreen overlay correction (see mok_hud_aspect.h).
//
// PS2X_HUD_LOG=1     every 3 s, per VU1 program: packets, primitives by type, X range in pixels.
// PS2X_HUD_PROGS=a,b hex VU1 program addresses to treat as overlay (replaces the built-in list).
// PS2X_HUD_FIX=1     squeeze the overlay to 4:3 (default off: matches PCSX2 widescreen).

#include "runtime/mok_hud_aspect.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace mokhud
{
namespace
{
    std::atomic<uint32_t> g_program{0xFFFFFFFFu};
    std::atomic<int32_t> g_offsetX{(2048 - 256) * 16};
    std::atomic<float> g_squeeze{1.0f};

    // Programs whose output is the 2D overlay (filled in from PS2X_HUD_LOG findings).
    const std::set<uint32_t> &overlayPrograms()
    {
        static const std::set<uint32_t> s = [] {
            std::set<uint32_t> r;
            if (const char *v = std::getenv("PS2X_HUD_PROGS"))
            {
                std::string t(v);
                size_t p = 0;
                while (p < t.size())
                {
                    size_t e = t.find(',', p);
                    if (e == std::string::npos)
                        e = t.size();
                    if (e > p)
                        r.insert(static_cast<uint32_t>(std::strtoul(t.substr(p, e - p).c_str(), nullptr, 16)));
                    p = e + 1;
                }
                return r;
            }
            // 0x0590: the screen-space sprite program (menu text, button prompts, HUD, hints),
            // seen with PS2X_HUD_LOG=1 on the title screen, the PC Settings page and in the tavern.
            r.insert(0x0590u);
            return r;
        }();
        return s;
    }

    // Off by default: PCSX2's widescreen patch draws the 2D overlay stretched across the full
    // width, and the port matches it 1:1. PS2X_HUD_FIX=1 squeezes the overlay back to 4:3.
    bool fixEnabled()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_HUD_FIX");
            return v && v[0] == '1';
        }();
        return on;
    }

    bool logEnabled()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_HUD_LOG");
            return v && v[0] == '1';
        }();
        return on;
    }

    struct Stats
    {
        uint64_t packets = 0;
        uint64_t prims[8] = {};
        uint64_t verts = 0;
        uint64_t fst = 0;
        int xmin = 1 << 30, xmax = -(1 << 30);
        uint64_t wideSprites = 0;
    };
    std::mutex g_statsMutex;
    std::map<uint32_t, Stats> g_stats;
    std::chrono::steady_clock::time_point g_lastDump = std::chrono::steady_clock::now();

    void dumpStats()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - g_lastDump < std::chrono::seconds(3))
            return;
        g_lastDump = now;
        for (const auto &kv : g_stats)
        {
            const Stats &s = kv.second;
            std::fprintf(stderr,
                         "[hud] prog 0x%04x packets %llu verts %llu fst %llu prims pt%llu ln%llu ls%llu tri%llu ts%llu tf%llu spr%llu "
                         "x %d..%d wide %llu%s\n",
                         kv.first, (unsigned long long)s.packets, (unsigned long long)s.verts, (unsigned long long)s.fst,
                         (unsigned long long)s.prims[0], (unsigned long long)s.prims[1], (unsigned long long)s.prims[2],
                         (unsigned long long)s.prims[3], (unsigned long long)s.prims[4], (unsigned long long)s.prims[5],
                         (unsigned long long)s.prims[6], s.xmin, s.xmax, (unsigned long long)s.wideSprites,
                         overlayPrograms().count(kv.first) ? " overlay" : "");
        }
        std::fprintf(stderr, "[hud] ----\n");
        g_stats.clear();
    }

    inline uint16_t rd16(const uint8_t *p)
    {
        uint16_t v;
        std::memcpy(&v, p, 2);
        return v;
    }
    inline void wr16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, 2); }

    // Walks a GIF packet. For each vertex X (12.4 fixed point) calls onVertex(pointer to X,
    // primitive type, FST flag).
    template <typename F, typename G>
    void walk(uint8_t *data, uint32_t size, F &&onVertex, G &&onPrim)
    {
        uint32_t pos = 0;
        while (pos + 16 <= size)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, data + pos, 8);
            std::memcpy(&hi, data + pos + 8, 8);
            pos += 16;
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFF);
            const bool eop = (lo >> 15) & 1;
            const bool pre = (lo >> 46) & 1;
            const uint32_t prim = static_cast<uint32_t>((lo >> 47) & 0x7FF);
            const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3);
            uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xF);
            if (nreg == 0)
                nreg = 16;
            if (pre && flg == 0)
                onPrim(prim);
            if (flg == 0)
            {
                for (uint32_t l = 0; l < nloop; ++l)
                    for (uint32_t r = 0; r < nreg; ++r)
                    {
                        if (pos + 16 > size)
                            return;
                        const uint32_t reg = static_cast<uint32_t>((hi >> (r * 4)) & 0xF);
                        uint8_t *q = data + pos;
                        if (reg == 0x0)
                        {
                            uint64_t v;
                            std::memcpy(&v, q, 8);
                            onPrim(static_cast<uint32_t>(v & 0x7FF));
                        }
                        else if (reg == 0x4 || reg == 0x5 || reg == 0xC || reg == 0xD)
                            onVertex(q);
                        else if (reg == 0xE)
                        {
                            uint64_t v, a;
                            std::memcpy(&v, q, 8);
                            std::memcpy(&a, q + 8, 8);
                            const uint32_t addr = static_cast<uint32_t>(a & 0xFF);
                            if (addr == 0x00)
                                onPrim(static_cast<uint32_t>(v & 0x7FF));
                            else if (addr == 0x18)
                                g_offsetX.store(static_cast<int32_t>(v & 0xFFFF));
                            else if (addr == 0x01 || addr == 0x05 || addr == 0x04 || addr == 0x0C || addr == 0x0D)
                            {
                                if (addr != 0x01)
                                    onVertex(q);
                            }
                        }
                        pos += 16;
                    }
            }
            else if (flg == 1)
            {
                const uint32_t words = nloop * nreg;
                for (uint32_t i = 0; i < words; ++i)
                {
                    if (pos + 8 > size)
                        return;
                    const uint32_t reg = static_cast<uint32_t>((hi >> ((i % nreg) * 4)) & 0xF);
                    uint8_t *q = data + pos;
                    if (reg == 0x0)
                    {
                        uint64_t v;
                        std::memcpy(&v, q, 8);
                        onPrim(static_cast<uint32_t>(v & 0x7FF));
                    }
                    else if (reg == 0x4 || reg == 0x5 || reg == 0xC || reg == 0xD)
                        onVertex(q);
                    pos += 8;
                }
                pos = (pos + 15) & ~15u;
            }
            else
            {
                pos += nloop * 16;
            }
            if (eop)
                break;
        }
    }
} // namespace

void noteVu1Program(uint32_t startPC) { g_program.store(startPC, std::memory_order_relaxed); }

void noteXyOffset(uint64_t value) { g_offsetX.store(static_cast<int32_t>(value & 0xFFFF)); }

void setSqueeze(float factor) { g_squeeze.store(std::clamp(factor, 0.25f, 1.0f)); }

bool transformPath1(const uint8_t *data, uint32_t sizeBytes, std::vector<uint8_t> &out)
{
    const uint32_t prog = g_program.load(std::memory_order_relaxed);
    const float k = g_squeeze.load();
    const bool overlay = overlayPrograms().count(prog) != 0;
    // Squeezed only for an ultrawide picture (setSqueeze < 1), or 4:3 with PS2X_HUD_FIX=1.
    const bool apply = overlay && k < 0.999f;
    (void)fixEnabled;
    const bool log = logEnabled();
    if (!apply && !log)
        return false;

    out.assign(data, data + sizeBytes);
    const int32_t ofx = g_offsetX.load();
    const int32_t cx = ofx + 256 * 16;

    uint32_t primType = 0;
    bool fst = false;
    uint8_t *pending = nullptr; // first corner of a sprite
    Stats *st = nullptr;
    std::unique_lock<std::mutex> lock(g_statsMutex, std::defer_lock);
    if (log)
    {
        lock.lock();
        st = &g_stats[prog];
        ++st->packets;
    }
    auto squeezeX = [&](uint8_t *q) {
        const int32_t x = rd16(q);
        const float nx = static_cast<float>(cx) + static_cast<float>(x - cx) * k;
        wr16(q, static_cast<uint16_t>(std::clamp(static_cast<int>(std::lround(nx)), 0, 0xFFFF)));
    };
    walk(
        out.data(), sizeBytes,
        [&](uint8_t *q) {
            const int32_t x = rd16(q);
            if (st)
            {
                ++st->verts;
                if (fst)
                    ++st->fst;
                const int px = (x - ofx) / 16;
                st->xmin = std::min(st->xmin, px);
                st->xmax = std::max(st->xmax, px);
            }
            if (primType == 6)
            {
                if (!pending)
                {
                    pending = q;
                    return;
                }
                const int32_t x0 = rd16(pending);
                const bool wide = std::abs(x - x0) >= 480 * 16;
                if (st && wide)
                    ++st->wideSprites;
                if (apply && !wide)
                {
                    squeezeX(pending);
                    squeezeX(q);
                }
                pending = nullptr;
                return;
            }
            if (apply)
                squeezeX(q);
        },
        [&](uint32_t prim) {
            primType = prim & 7;
            fst = (prim >> 8) & 1;
            pending = nullptr;
            if (st)
                ++st->prims[primType];
        });
    if (log)
        dumpStats();
    return apply;
}
} // namespace mokhud
