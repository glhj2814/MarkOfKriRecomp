#if defined(_MSC_VER)
#define PS2_GS_ALWAYS_INLINE __forceinline
#define PS2_GS_NOINLINE __declspec(noinline)
#else
#define PS2_GS_ALWAYS_INLINE __attribute__((always_inline)) inline
#define PS2_GS_NOINLINE __attribute__((noinline))
#endif
#include "ps2_verbose_logs.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_raster.h"
#include "gs_vk_raster.h"
#include "runtime/gs/gs_hires.h"
#include "../mok_mem_log.h"
#include "runtime/mok_auto_steps.h"
#include "runtime/mok_high_fps.h"
#include "ThreadNaming.h"
#include <typeinfo>
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_memory.h"
#include "ps2_log.h"
#include <map>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <condition_variable>
#include <functional>
#include <thread>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <type_traits>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace GSInternal;

void ps2xHostSamplerRegisterThread(const char *name) noexcept; // Kernel/HostSampler.cpp
void ps2xHostTuneHotThread() noexcept;                          // Kernel/HostSampler.cpp (PS2X_THREAD_PRIORITY)

namespace
{
    // One axis of a sprite as the GS draws it (as PCSX2's GSRasterizer::DrawSprite): with the window offset
    // subtracted in 12.4 fixed point it covers pixels ceil(p0) .. ceil(p1) - 1, and pixel n samples the texel
    // coordinate interpolated at n itself. Dropping the fractions of the corners and of UV moved the game's
    // text (sprites scaled by the camera) about a pixel left and one to two lines up, and shortened its letters.
    // p0/p1: pixel edges. t0/t1: texel coordinates at those edges, for the callers' "(n - p0 + 0.5) / span";
    // they come in with the UV fraction dropped, exact0/exact1 are the full values.
    // An axis whose edges are both whole pixels (movies, full-screen copies) is left exactly as it was.
    // PS2X_GS_SPRITE_TRUNC=1 restores the old rounding.
    bool alignSpriteAxis(float a, float b, uint16_t offset, float exact0, float exact1, int &p0, int &p1, float &t0, float &t1)
    {
        static const bool s_old = [] { const char *e = std::getenv("PS2X_GS_SPRITE_TRUNC"); return e && e[0] == '1'; }();
        if (s_old || !(a >= 0.0f && a < 4096.0f && b >= 0.0f && b < 4096.0f))
            return false;
        int r0 = static_cast<int>(a * 16.0f) - static_cast<int>(offset);
        int r1 = static_cast<int>(b * 16.0f) - static_cast<int>(offset);
        if (((r0 | r1) & 15) == 0)
            return false;
        if (r0 > r1)
            std::swap(r0, r1); // the callers swap positions and keep the texture coordinates
        const int e0 = (r0 + 15) >> 4, e1 = (r1 + 15) >> 4; // ceil, also below zero
        if (e1 <= e0)
            return false; // covers no pixel centre: keep the one-pixel sprite drawn so far
        const float step = (exact1 - exact0) * 16.0f / static_cast<float>(r1 - r0);
        p0 = e0;
        p1 = e1;
        t0 = exact0 + (static_cast<float>(e0) - 0.5f - static_cast<float>(r0) / 16.0f) * step;
        t1 = t0 + static_cast<float>(e1 - e0) * step;
        return true;
    }

    // Both axes. u0..v1 are the caller's texel coordinates (whole texels for UV, exact for ST).
    void alignSprite(const GSDrawState &state, const GSVertex &a, const GSVertex &b, int &x0, int &y0, int &x1, int &y1, float &u0, float &v0,
                     float &u1, float &v1)
    {
        const bool uv = state.prim.fst;
        const auto &offset = state.context.xyoffset;
        alignSpriteAxis(a.x, b.x, offset.ofx, uv ? static_cast<float>(a.u) / 16.0f : u0, uv ? static_cast<float>(b.u) / 16.0f : u1, x0, x1, u0, u1);
        alignSpriteAxis(a.y, b.y, offset.ofy, uv ? static_cast<float>(a.v) / 16.0f : v0, uv ? static_cast<float>(b.v) / 16.0f : v1, y0, y1, v0, v1);
    }

    // Windows happily schedules CPU-bound threads on the two logical CPUs of one physical core, which shares
    // a pipeline and halves throughput per thread. PS2X_GS_PIN=1 gives every raster worker its own physical
    // core (preferring P-cores over E-cores) and leaves the sibling logical CPU to the EE, IOP and audio.
    void pinWorkerThreadToCore(uint32_t index)
    {
#if defined(_WIN32)
        static const bool enabled = std::getenv("PS2X_GS_PIN") != nullptr;
        if (!enabled)
            return;
        // Declared locally instead of including windows.h, which the runtime deliberately avoids.
        using SetThreadAffinityMaskFn = unsigned long long(WINAPI *)(HANDLE, unsigned long long);
        using GetLogicalProcessorInformationExFn = int(WINAPI *)(int, void *, unsigned long *);
        struct GroupAffinity
        {
            unsigned long long Mask;
            unsigned short Group;
            unsigned short Reserved[3];
        };
        struct ProcessorRelationship
        {
            unsigned char Flags;
            unsigned char EfficiencyClass;
            unsigned char Reserved[20];
            unsigned short GroupCount;
            GroupAffinity GroupMask[1];
        };
        struct LogicalProcessorInfo
        {
            unsigned int Relationship;
            unsigned int Size;
            ProcessorRelationship Processor;
        };
        constexpr int kRelationProcessorCore = 0;
        static HMODULE kernel32 = ::GetModuleHandleW(L"Kernel32.dll");
        static auto setThreadAffinityMask =
            reinterpret_cast<SetThreadAffinityMaskFn>(::GetProcAddress(kernel32, "SetThreadAffinityMask"));
        static auto getLogicalProcessorInformationEx = reinterpret_cast<GetLogicalProcessorInformationExFn>(
            ::GetProcAddress(kernel32, "GetLogicalProcessorInformationEx"));
        if (!setThreadAffinityMask || !getLogicalProcessorInformationEx)
            return;
        static const std::vector<unsigned long long> cores = [&]()
        {
            std::vector<std::pair<int, unsigned long long>> found;
            unsigned long length = 0u;
            getLogicalProcessorInformationEx(kRelationProcessorCore, nullptr, &length);
            if (length == 0u)
                return std::vector<unsigned long long>{};
            std::vector<unsigned char> buffer(static_cast<size_t>(length));
            if (!getLogicalProcessorInformationEx(kRelationProcessorCore, buffer.data(), &length))
                return std::vector<unsigned long long>{};
            size_t offset = 0u;
            while (offset + sizeof(LogicalProcessorInfo) <= static_cast<size_t>(length))
            {
                const auto *info = reinterpret_cast<const LogicalProcessorInfo *>(buffer.data() + offset);
                if (info->Size == 0u)
                    break;
                if (info->Relationship == static_cast<unsigned int>(kRelationProcessorCore))
                {
                    for (unsigned short group = 0; group < info->Processor.GroupCount; ++group)
                    {
                        const GroupAffinity &affinity = info->Processor.GroupMask[group];
                        // Only the primary processor group is addressable with SetThreadAffinityMask; this
                        // machine has all 24 logical CPUs in group 0, and the lowest logical CPU is one
                        // SMT sibling of the physical core.
                        if (group != 0u || affinity.Mask == 0u)
                            continue;
                        const unsigned long long lowest = affinity.Mask & (~affinity.Mask + 1u);
                        found.emplace_back(static_cast<int>(info->Processor.EfficiencyClass), lowest);
                    }
                }
                offset += info->Size;
            }
            std::stable_sort(found.begin(), found.end(),
                             [](const std::pair<int, unsigned long long> &a, const std::pair<int, unsigned long long> &b)
                             { return a.first > b.first; });
            std::vector<unsigned long long> masks;
            for (const std::pair<int, unsigned long long> &entry : found)
                masks.push_back(entry.second);
            return masks;
        }();
        if (cores.empty())
            return;
        setThreadAffinityMask(::GetCurrentThread(), cores[index % cores.size()]);
#else
        (void)index;
#endif
    }

    // PS2X_GS_STATS=1 prints where GS time goes every 5 s. Rasterizer bands add their counters once per
    // pass, so leaving this compiled in costs a predictable branch per primitive.
    // PS2X_GS_STRICT_TRACK=1 restores the older batching rules (tracked batches only of textured primitives).
    const bool g_strictTracking = std::getenv("PS2X_GS_STRICT_TRACK") != nullptr;

    bool gsStatsEnabled()
    {
        static const bool enabled = std::getenv("PS2X_GS_STATS") != nullptr;
        return enabled;
    }

    bool traceZUploadsEnabled()
    {
        static const bool enabled = std::getenv("PS2X_TRACE_Z_UPLOADS") != nullptr;
        return enabled;
    }

    // Title-screen depth fix, enabled by default. The guest leaves stale Z=65535 in the
    // title's depth buffer, so its GEQUAL gradient draws fail in 8-pixel columns and paint
    // a vertical comb over the logo. Zero the title depth rectangle once per presented
    // frame before its draws. Set PS2X_DISABLE_TITLE_ZRESET to opt out.
    bool titleZResetEnabled()
    {
        static const bool disabled = std::getenv("PS2X_DISABLE_TITLE_ZRESET") != nullptr;
        return !disabled;
    }

    bool traceTitleZResetEnabled()
    {
        static const bool enabled = std::getenv("PS2X_TRACE_TITLE_ZRESET") != nullptr;
        return enabled;
    }

    std::atomic<uint64_t> g_titleZResetFrame{0u};
    std::atomic<uint64_t> g_traceZUploadFrame{0u};
    std::atomic<uint64_t> g_traceZUploadDraw{0u};
    std::atomic<uint32_t> g_traceZUploadIndex{0u};

    uint32_t traceFnv1a(uint32_t hash, const uint8_t *data, size_t sizeBytes)
    {
        for (size_t i = 0; i < sizeBytes; ++i)
        {
            hash ^= data[i];
            hash *= 16777619u;
        }
        return hash;
    }

    struct TraceZUploadState
    {
        bool active = false;
        uint32_t index = 0;
        uint64_t frame = 0;
        uint32_t hash = 2166136261u;
        uint64_t bytes = 0;
        uint64_t expectedBytes = 0;
        GSTransferCommand command{};
    };

    TraceZUploadState &traceZUploadState()
    {
        thread_local TraceZUploadState state;
        return state;
    }

    void finishTraceZUpload(const char *source)
    {
        TraceZUploadState &state = traceZUploadState();
        if (!state.active)
            return;
        const GSTransferCommand &command = state.command;
        std::fprintf(stderr,
                     "[gs:z-upload] idx=%u frame=%llu dir=%u dst=(bp=%u bw=%u psm=0x%x) "
                     "pos=(%u,%u) size=%ux%u bytes=%llu expected=%llu fnv1a=%08x source=%s complete=1\n",
                     state.index, static_cast<unsigned long long>(state.frame), command.direction,
                     command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                     command.trxpos.dsax, command.trxpos.dsay,
                     command.trxreg.rrw, command.trxreg.rrh,
                     static_cast<unsigned long long>(state.bytes),
                     static_cast<unsigned long long>(state.expectedBytes), state.hash, source);
        state.active = false;
    }

    bool skipTbp0Draw(uint32_t tbp0)
    {
        static const char *list = std::getenv("PS2X_SKIP_TBP0");
        if (!list)
            return false;
        const char *p = list;
        while (*p)
        {
            char *end = nullptr;
            const unsigned long value = std::strtoul(p, &end, 0);
            if (end == p)
                break;
            if (value == tbp0)
                return true;
            p = end;
            while (*p == ',' || *p == ' ' || *p == '\t')
                ++p;
        }
        return false;
    }

    enum GSTimeCategory : uint32_t
    {
        kTimeTracked,
        kTimeUntracked,
        kTimeSerialBatch,
        kTimeAlone,
        kTimeClut,
        kTimeTransfer,
        kTimeUpload,
        kTimeCapture,
        kTimeClear,
        kTimeSubmitOther,
        kTimeOther,
        kTimeIdle,
        kTimeCount,
    };
    const char *const kTimeNames[kTimeCount] = {"tracked", "untracked", "serialBatch", "alone", "clut", "transfer",
                                                "upload", "capture", "clear", "submitOther", "other", "idle"};
    const char *const kFlushNames[] = {"full", "targetChange", "targetOverlap", "readsPendingWrites", "writesPendingReads",
                                       "trackMismatch", "drawAlone", "clut", "transfer", "textureFlush", "capture", "idle",
                                       "readback", "other"};

    struct GSStatCounters
    {
        std::atomic<uint64_t> prims[8]{};
        std::atomic<uint64_t> texturedPrims{};
        std::atomic<uint64_t> batches[3]{};      // tracked, untracked parallel, serial
        std::atomic<uint64_t> batchPrims[3]{};
        std::atomic<uint64_t> batchPixels[3]{};
        std::atomic<uint64_t> alonePrims{};
        std::atomic<uint64_t> trackStart[2]{}; // a primitive sampling its own target, or a page queued ones draw
        std::atomic<uint32_t> trackSample[7]{};
        std::atomic<uint64_t> flushes[16]{};
        std::atomic<uint64_t> undoEntries{};
        std::atomic<uint64_t> finishBandNs{};  // GS thread drawing bands of the batch it joins
        std::atomic<uint64_t> finishJoinNs{};  // GS thread waiting for the other bands to finish
        std::atomic<uint64_t> finishCount{};
        std::atomic<uint64_t> kindBandNs[2]{};  // tracked, untracked bands (all bands, while stats are on)
        std::atomic<uint64_t> kindBandPx[2]{};
        std::atomic<uint64_t> serialWhy[5]{}; // tracked stale, untracked stale (other), other, clut read, stale page sampled
        std::atomic<uint64_t> staleSeeded{0}; // untracked batches run in parallel from a seeded stale copy
        std::atomic<uint64_t> staleSplit{0};  // stale-page batches drawn serially only up to the first page switch
        std::atomic<uint64_t> stalePrefixPrims{0};
        std::atomic<uint64_t> boxPixels{};
        std::atomic<uint64_t> insidePixels{};
        std::atomic<uint64_t> writtenPixels{};
        std::atomic<uint64_t> texSamples{};
        std::atomic<uint64_t> bigBoxPixels{};
        std::atomic<uint64_t> bigInsidePixels{};
        std::atomic<uint64_t> timeNs[kTimeCount]{};
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    };

    GSStatCounters &gsStats()
    {
        static GSStatCounters counters;
        return counters;
    }

    // PS2X_GS_PRIM_HIST=1 adds a per-texture-base histogram of rasterized primitives and their
    // bounding-box pixels to the 5 s PS2X_GS_STATS block, so a slow scene shows which draws dominate.
    bool primHistEnabled()
    {
        static const bool enabled = std::getenv("PS2X_GS_PRIM_HIST") != nullptr;
        return enabled;
    }

    struct PrimHistEntry
    {
        uint64_t count = 0;
        uint64_t pixels = 0;
    };
    constexpr uint32_t kPrimHistBins = 0x4001u; // 16K texture blocks plus one "untextured" bin
    constexpr uint32_t kPrimHistNone = kPrimHistBins - 1u;

    std::array<PrimHistEntry, kPrimHistBins> &primHist()
    {
        static std::array<PrimHistEntry, kPrimHistBins> table{};
        return table;
    }

    // Classifies how much of the queued geometry the alpha test discards before texturing matters, so a
    // scene that draws thousands of invisible primitives shows up as wasted bbox pixels rather than magic.
    struct PrimAlphaStats
    {
        uint64_t prims = 0;
        uint64_t pixels = 0;
        uint64_t flatPrims = 0;
        uint64_t zeroAlphaPrims = 0;
        uint64_t zeroAlphaPixels = 0;
        uint64_t failPrims = 0;
        uint64_t failPixels = 0;
        uint64_t failAafail[4] = {};
        uint64_t failFbaAlpha = 0;
        uint64_t noopPrims = 0;
        uint64_t noopPixels = 0;
    };

    PrimAlphaStats &primAlphaStats()
    {
        static PrimAlphaStats stats;
        return stats;
    }

    uint64_t take(std::atomic<uint64_t> &counter)
    {
        return counter.exchange(0u, std::memory_order_relaxed);
    }

    // Per-band raster wall time and pixels. Summed over a window, this says whether the workers are busy
    // (a slow per-pixel path) or waiting on band imbalance and batch barriers (a scheduling problem).
    constexpr uint32_t kBandTimingSlots = 2048u;
    std::array<std::atomic<uint64_t>, kBandTimingSlots> &bandTimingNs()
    {
        static std::array<std::atomic<uint64_t>, kBandTimingSlots> slots{};
        return slots;
    }
    std::array<std::atomic<uint64_t>, kBandTimingSlots> &bandTimingWritten()
    {
        static std::array<std::atomic<uint64_t>, kBandTimingSlots> slots{};
        return slots;
    }

    // Splits one band's cost into texture sampling, span staging (interpolation, texture combine, z) and the
    // pixel write/blend pass, so a slow scene shows which stage to attack instead of only how slow it is.
    struct RasterPhaseCycles
    {
        uint64_t tex = 0;
        uint64_t stage = 0;
        uint64_t write = 0;
        uint64_t spanRead = 0;
        uint64_t spanBlend = 0;
        uint64_t spanStore = 0;
    };
    RasterPhaseCycles &rasterPhaseCycles()
    {
        thread_local RasterPhaseCycles cycles;
        return cycles;
    }
    std::atomic<uint64_t> &phaseTexCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    std::atomic<uint64_t> &phaseStageCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    std::atomic<uint64_t> &phaseWriteCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    std::atomic<uint64_t> &phaseSpanReadCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    std::atomic<uint64_t> &phaseSpanBlendCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    std::atomic<uint64_t> &phaseSpanStoreCycles()
    {
        static std::atomic<uint64_t> value{0u};
        return value;
    }
    inline uint64_t rasterCycleNow()
    {
#if defined(_MSC_VER)
        return __rdtsc();
#elif defined(__x86_64__) || defined(__i386__)
        return __builtin_ia32_rdtsc();
#else
        return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
    }

    void printGsStatsIfDue()
    {
        GSStatCounters &s = gsStats();
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - s.last).count();
        if (seconds < 5.0)
            return;
        s.last = now;
        const double perSec = 1.0 / seconds;
        std::fprintf(stderr, "[gsstats] prims/s point=%.0f line=%.0f tri=%.0f tristrip=%.0f trifan=%.0f sprite=%.0f textured=%.0f alone=%.0f\n",
                     take(s.prims[0]) * perSec, (take(s.prims[1]) + take(s.prims[2])) * perSec, take(s.prims[3]) * perSec,
                     take(s.prims[4]) * perSec, take(s.prims[5]) * perSec, take(s.prims[6]) * perSec, take(s.texturedPrims) * perSec,
                     take(s.alonePrims) * perSec);
        const char *batchNames[3] = {"tracked", "untracked", "serial"};
        for (int i = 0; i < 3; ++i)
        {
            const uint64_t batches = take(s.batches[i]);
            const uint64_t prims = take(s.batchPrims[i]);
            const uint64_t pixels = take(s.batchPixels[i]);
            std::fprintf(stderr, "[gsstats] batches %s/s=%.1f prims/batch=%.1f boxpx/batch=%.0f\n", batchNames[i], batches * perSec,
                         batches ? double(prims) / batches : 0.0, batches ? double(pixels) / batches : 0.0);
        }
        std::fprintf(stderr, "[gsstats] serial why/s trackedStale=%.1f untrackedStale=%.1f other=%.1f clutRead=%.1f stalePageSampled=%.1f (seeded parallel=%.1f)\n",
                     take(s.serialWhy[0]) * perSec, take(s.serialWhy[1]) * perSec, take(s.serialWhy[2]) * perSec,
                     take(s.serialWhy[3]) * perSec, take(s.serialWhy[4]) * perSec, take(s.staleSeeded) * perSec);
        {
            const uint64_t splits = take(s.staleSplit);
            const uint64_t prefix = take(s.stalePrefixPrims);
            std::fprintf(stderr, "[gsstats] stale split/s=%.1f serial prefix prims/split=%.1f\n", splits * perSec,
                         splits ? double(prefix) / splits : 0.0);
        }
        std::string flushes;
        for (size_t i = 0; i < sizeof(kFlushNames) / sizeof(kFlushNames[0]); ++i)
        {
            const uint64_t count = take(s.flushes[i]);
            if (count)
                flushes += " " + std::string(kFlushNames[i]) + "=" + std::to_string(static_cast<uint64_t>(count * perSec));
        }
        std::fprintf(stderr, "[gsstats] flushes/s%s\n", flushes.c_str());
        std::fprintf(stderr, "[gsstats] tracked starts/s self=%.1f cross=%.1f; last: fbp=%u fpsm=0x%x zbp=%u zpsm=0x%x tbp0=%u tpsm=0x%x prim=%u\n",
                     take(s.trackStart[0]) * perSec, take(s.trackStart[1]) * perSec, s.trackSample[0].load(), s.trackSample[1].load(),
                     s.trackSample[2].load(), s.trackSample[3].load(), s.trackSample[4].load(), s.trackSample[5].load(), s.trackSample[6].load());
        std::fprintf(stderr, "[gsstats] Mpx/s box=%.2f inside=%.2f written=%.2f texsamples=%.2f bigbox=%.2f biginside=%.2f undo=%.2f\n",
                     take(s.boxPixels) * perSec * 1e-6, take(s.insidePixels) * perSec * 1e-6, take(s.writtenPixels) * perSec * 1e-6,
                     take(s.texSamples) * perSec * 1e-6, take(s.bigBoxPixels) * perSec * 1e-6, take(s.bigInsidePixels) * perSec * 1e-6,
                     take(s.undoEntries) * perSec * 1e-6);
        {
            uint64_t totalNs = 0u;
            uint64_t totalWritten = 0u;
            uint64_t maxNs = 0u;
            uint32_t bands = 0u;
            for (uint32_t i = 0; i < kBandTimingSlots; ++i)
            {
                const uint64_t ns = take(bandTimingNs()[i]);
                if (ns == 0u)
                    continue;
                totalNs += ns;
                totalWritten += take(bandTimingWritten()[i]);
                maxNs = std::max(maxNs, ns);
                ++bands;
            }
            std::fprintf(stderr, "[gsstats] band time worker-s/s=%.2f px=%.2fM active-bands=%u max-band=%.2fms ns/px=%.1f\n",
                         static_cast<double>(totalNs) * 1e-9 * perSec, static_cast<double>(totalWritten) * perSec * 1e-6, bands,
                         static_cast<double>(maxNs) * 1e-6,
                         totalWritten ? static_cast<double>(totalNs) / static_cast<double>(totalWritten) : 0.0);
            const uint64_t texCycles = take(phaseTexCycles());
            const uint64_t stageCycles = take(phaseStageCycles());
            const uint64_t writeCycles = take(phaseWriteCycles());
            const uint64_t phaseTotal = texCycles + stageCycles + writeCycles;
            std::fprintf(stderr, "[gsstats] phase tex=%.1f%% stage=%.1f%% write=%.1f%% (of %.2fGcyc/s)\n",
                         phaseTotal ? 100.0 * static_cast<double>(texCycles) / static_cast<double>(phaseTotal) : 0.0,
                         phaseTotal ? 100.0 * static_cast<double>(stageCycles) / static_cast<double>(phaseTotal) : 0.0,
                         phaseTotal ? 100.0 * static_cast<double>(writeCycles) / static_cast<double>(phaseTotal) : 0.0,
                         static_cast<double>(phaseTotal) * perSec * 1e-9);
            const uint64_t spanRead = take(phaseSpanReadCycles());
            const uint64_t spanBlend = take(phaseSpanBlendCycles());
            const uint64_t spanStore = take(phaseSpanStoreCycles());
            const uint64_t spanTotal = spanRead + spanBlend + spanStore;
            std::fprintf(stderr, "[gsstats] span read=%.1f%% blend=%.1f%% store=%.1f%%\n",
                         spanTotal ? 100.0 * static_cast<double>(spanRead) / static_cast<double>(spanTotal) : 0.0,
                         spanTotal ? 100.0 * static_cast<double>(spanBlend) / static_cast<double>(spanTotal) : 0.0,
                         spanTotal ? 100.0 * static_cast<double>(spanStore) / static_cast<double>(spanTotal) : 0.0);
        }
        if (primHistEnabled())
        {
            std::array<PrimHistEntry, kPrimHistBins> &table = primHist();
            std::vector<std::pair<uint64_t, uint32_t>> top;
            for (uint32_t i = 0; i < kPrimHistBins; ++i)
            {
                if (table[i].count != 0u)
                    top.emplace_back(table[i].pixels, i);
            }
            std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            std::string hist;
            for (size_t i = 0; i < top.size() && i < 12u; ++i)
            {
                const PrimHistEntry &entry = table[top[i].second];
                char item[96];
                std::snprintf(item, sizeof(item), " %s%u=%llux%.2fM(%.0fpx)", top[i].second == kPrimHistNone ? "raw" : "tbp",
                              top[i].second, static_cast<unsigned long long>(entry.count), static_cast<double>(entry.pixels) * perSec * 1e-6,
                              entry.count ? static_cast<double>(entry.pixels) / static_cast<double>(entry.count) : 0.0);
                hist += item;
            }
            std::fprintf(stderr, "[gsstats] prims by texture (tbp0=count x bbox-Mpx/s (avg px/prim))%s\n", hist.c_str());
            for (PrimHistEntry &entry : table)
                entry = PrimHistEntry{};

            PrimAlphaStats &as = primAlphaStats();
            std::fprintf(stderr,
                         "[gsstats] alpha-classify prims=%.0f/s (%.2fMpx/s) flat=%.0f zeroA=%.0f/s (%.2fMpx/s) fail=%.0f/s (%.2fMpx/s) "
                         "afail[keep=%.0f fb=%.0f zb=%.0f rgb=%.0f] failFbaAlpha=%.0f noop=%.0f/s (%.2fMpx/s)\n",
                         static_cast<double>(as.prims) * perSec, static_cast<double>(as.pixels) * perSec * 1e-6,
                         static_cast<double>(as.flatPrims) * perSec, static_cast<double>(as.zeroAlphaPrims) * perSec,
                         static_cast<double>(as.zeroAlphaPixels) * perSec * 1e-6, static_cast<double>(as.failPrims) * perSec,
                         static_cast<double>(as.failPixels) * perSec * 1e-6, static_cast<double>(as.failAafail[0]) * perSec,
                         static_cast<double>(as.failAafail[1]) * perSec, static_cast<double>(as.failAafail[2]) * perSec,
                         static_cast<double>(as.failAafail[3]) * perSec, static_cast<double>(as.failFbaAlpha) * perSec,
                         static_cast<double>(as.noopPrims) * perSec, static_cast<double>(as.noopPixels) * perSec * 1e-6);
            as = PrimAlphaStats{};
        }
        std::string times;
        for (uint32_t i = 0; i < kTimeCount; ++i)
        {
            char item[64];
            std::snprintf(item, sizeof(item), " %s=%.1f%%", kTimeNames[i], take(s.timeNs[i]) * 1e-9 * perSec * 100.0);
            times += item;
        }
        std::fprintf(stderr, "[gsstats] gs-thread time%s\n", times.c_str());
        {
            const double tNs = static_cast<double>(take(s.kindBandNs[0])), tPx = static_cast<double>(take(s.kindBandPx[0]));
            const double uNs = static_cast<double>(take(s.kindBandNs[1])), uPx = static_cast<double>(take(s.kindBandPx[1]));
            std::fprintf(stderr, "[gsstats] ns/px tracked=%.1f (%.1fM px/s) untracked=%.1f (%.1fM px/s)\n", tPx ? tNs / tPx : 0.0,
                         tPx * perSec * 1e-6, uPx ? uNs / uPx : 0.0, uPx * perSec * 1e-6);
        }
        const uint64_t finishes = take(s.finishCount);
        const double bandNs = static_cast<double>(take(s.finishBandNs));
        const double joinNs = static_cast<double>(take(s.finishJoinNs));
        std::fprintf(stderr, "[gsstats] join/s=%.1f gs-band=%.1f%% join-wait=%.1f%% (avg wait %.1f us)\n", finishes * perSec,
                     bandNs * 1e-9 * perSec * 100.0, joinNs * 1e-9 * perSec * 100.0,
                     finishes ? joinNs / 1000.0 / static_cast<double>(finishes) : 0.0);
    }

    // Adds wall time to one category while in scope, excluding nested timers so categories sum to the total.
    thread_local uint64_t t_nestedNs = 0u;
    class GSStatTimer
    {
    public:
        explicit GSStatTimer(uint32_t category)
            : m_category(category), m_enabled(gsStatsEnabled())
        {
            if (!m_enabled)
                return;
            m_outerNested = t_nestedNs;
            t_nestedNs = 0u;
            m_start = std::chrono::steady_clock::now();
        }
        ~GSStatTimer()
        {
            if (!m_enabled)
                return;
            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - m_start).count());
            gsStats().timeNs[m_category].fetch_add(elapsed - std::min(elapsed, t_nestedNs), std::memory_order_relaxed);
            t_nestedNs = m_outerNested + elapsed;
        }

    private:
        uint32_t m_category;
        bool m_enabled;
        uint64_t m_outerNested = 0u;
        std::chrono::steady_clock::time_point m_start;
    };

    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }


    // Conservative VRAM page sets, used to decide when the texture page cache must snapshot a page.
    constexpr uint32_t kVramPageCount = GSMem::MEMORY_SIZE / GSMem::TexturePageCache::kPageSize;

    struct PageSpan
    {
        uint32_t first = 0;
        uint32_t count = 0;
    };

    void psmPageShift(uint32_t psm, uint32_t &widthShift, uint32_t &heightShift)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            widthShift = 6u;
            heightShift = 6u;
            break;
        case GS_PSM_T8:
            widthShift = 7u;
            heightShift = 6u;
            break;
        case GS_PSM_T4:
            widthShift = 7u;
            heightShift = 7u;
            break;
        default:
            widthShift = 6u;
            heightShift = 5u;
            break;
        }
    }

    // Pages a buffer can touch for pixels in [x, maxX] x [y, maxY]. A base block that is not page aligned
    // spills its swizzled blocks into the following page, so that page is included too.
    PageSpan pageSpan(uint32_t baseBlock, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t maxX, uint32_t maxY)
    {
        uint32_t widthShift = 6u;
        uint32_t heightShift = 5u;
        psmPageShift(psm, widthShift, heightShift);
        const uint64_t stride = (bw * 64u) >> widthShift;
        const uint64_t first = baseBlock / 32u + (y >> heightShift) * stride + (x >> widthShift);
        const uint64_t last = baseBlock / 32u + (maxY >> heightShift) * stride + (maxX >> widthShift) + ((baseBlock % 32u) != 0u ? 1u : 0u);
        PageSpan span{};
        span.first = static_cast<uint32_t>(first % kVramPageCount);
        span.count = static_cast<uint32_t>(std::min<uint64_t>(last - first + 1u, kVramPageCount));
        return span;
    }

    // Why pages went back to the CPU's (native) copy: 0 CPU-drawn primitive (its box), 1 CPU-drawn primitive
    // (whole target), 2 upload from the EE, 3 copy inside GS memory, 4 other (clears, single pixels).
    std::atomic<uint64_t> g_cpuWriteWhy[5] = {};

    // The CPU write that last gave each page the native copy (diagnostics; GS thread, under m_mutex).
    struct NativeWriteTag
    {
        uint32_t why = ~0u; // g_cpuWriteWhy index
        uint32_t bp = 0u, bw = 0u, psm = 0u;
        uint32_t x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
    };
    thread_local NativeWriteTag g_nativeTag[512]; // one per renderer: each has its own thread
    struct TexLogEntry
    {
        uint32_t count = 0u, a = 0u;
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f, width = 0.0f, texels = 0.0f;
        double z = 0.0;
    };
    std::map<std::array<uint32_t, 8>, TexLogEntry> g_texLog; // GS thread only
    int g_texLogFrame = -1;

    // Names the read-backs of one operation in the statistics.
    struct ReadbackTag
    {
        GSGpuRaster &gpu;
        ReadbackTag(GSGpuRaster &g, uint32_t why, uint32_t base, uint32_t psm, uint32_t w, uint32_t h) : gpu(g) { gpu.SetReadbackTag(why, base, psm, w, h); }
        ~ReadbackTag() { gpu.SetReadbackTag(0u, 0u, 0u, 0u, 0u); }
        ReadbackTag(const ReadbackTag &) = delete;
        ReadbackTag &operator=(const ReadbackTag &) = delete;
    };

    // Palette loads whose source the GPU drew, waiting to be used (under the owner's m_mutex). Each keeps only
    // the entries no later load has replaced, so no two of them share any and they can finish in any order.
    struct DeferredClut
    {
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        uint32_t entries = 0u; // groups of 16 entries it still has to fill, of the 32 in palette memory
        uint32_t slot = 0u;    // GSGpuRaster::DeferRead's
    };
    struct DeferredCluts
    {
        const void *owner = nullptr;
        uint32_t count = 0u;
        std::array<DeferredClut, GSGpuRaster::kDeferSlots> list{};
    };
    DeferredCluts g_deferredCluts[2]; // [1]: the second renderer (runtime/mok_high_fps.h)

    bool isIndexedClutPsm(uint32_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T4 || psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    // As LoadClutUnlocked fills them.
    uint32_t clutEntryMask(const GSTex0Reg &tex0)
    {
        const bool fourBit = tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH;
        const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const uint32_t base = static_cast<uint32_t>(tex0.csa) & (sixteenBit ? 0x1Fu : 0x0Fu);
        const uint32_t groups = fourBit ? 1u : 16u;
        const bool suffix = tex0.csm == 0u && !sixteenBit && !fourBit;
        uint32_t mask = 0u;
        for (uint32_t i = suffix ? base : 0u; i < groups; ++i)
        {
            const uint32_t at = suffix ? i : base + i;
            mask |= sixteenBit ? 1u << (at & 31u) : 0x10001u << (at & 15u);
        }
        return mask;
    }

    thread_local uint32_t g_nativeWhy = 4u; // reason of the next GpuCpuWrite (set with noteNativeWrite)
    void noteNativeWrite(uint32_t why)
    {
        g_cpuWriteWhy[why].fetch_add(1u, std::memory_order_relaxed);
        g_nativeWhy = why;
    }
    std::atomic<uint64_t> g_captureReads[2] = {}; // frame captures reading back: the displayed buffer only, everything

    template <typename Fn>
    void forRectPageRows(uint32_t baseBlock, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, Fn &&fn)
    {
        uint32_t widthShift = 6u, heightShift = 5u;
        psmPageShift(psm, widthShift, heightShift);
        if (x1 < x0 || y1 < y0)
            return;
        const uint32_t firstRow = y0 >> heightShift, lastRow = y1 >> heightShift;
        if (lastRow - firstRow > 64u) // huge or bogus: one span
        {
            fn(pageSpan(baseBlock, bw, psm, x0, y0, x1, y1));
            return;
        }
        for (uint32_t row = firstRow; row <= lastRow; ++row)
        {
            const uint32_t ya = std::max(y0, row << heightShift);
            const uint32_t yb = std::min(y1, ((row + 1u) << heightShift) - 1u);
            fn(pageSpan(baseBlock, bw, psm, x0, ya, x1, yb));
        }
    }

    bool spanHasPage(const PageSpan &span, uint32_t page)
    {
        return ((page + kVramPageCount - span.first) % kVramPageCount) < span.count;
    }

    bool spansOverlap(const PageSpan &a, const PageSpan &b)
    {
        if (a.count == 0u || b.count == 0u)
            return false;
        return a.count + b.count > kVramPageCount || spanHasPage(a, b.first) || spanHasPage(b, a.first);
    }


    // Palette versions are unique across backends: expanded palettes are cached per thread, and a new
    // backend can reuse a destroyed one's address.
    uint64_t nextClutGeneration()
    {
        static std::atomic<uint64_t> generation{0};
        return generation.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    PS2_GS_ALWAYS_INLINE bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    // Runs for every pixel; as a call it showed up on its own in raster profiles.
    PS2_GS_ALWAYS_INLINE PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    PS2_GS_ALWAYS_INLINE TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }

    // lerpChannel for all four channels at once. Only for weights in [0, 1], where every intermediate stays
    // within the channels' range and the vector rounding (fused multiply-adds, then round half away from
    // zero) gives what the scalar code computes.
    PS2_GS_ALWAYS_INLINE uint32_t lerpTexels(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
    {
#if defined(__ARM_NEON)
        auto channels = [](uint32_t texel)
        {
            const uint8x8_t bytes = vreinterpret_u8_u32(vdup_n_u32(texel));
            return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(bytes))));
        };
        const float32x4_t f00 = channels(c00);
        const float32x4_t f10 = channels(c10);
        const float32x4_t f01 = channels(c01);
        const float32x4_t f11 = channels(c11);
        const float32x4_t top = vfmaq_n_f32(f00, vsubq_f32(f10, f00), fx);
        const float32x4_t bottom = vfmaq_n_f32(f01, vsubq_f32(f11, f01), fx);
        const uint32x4_t rounded = vreinterpretq_u32_s32(vcvtaq_s32_f32(vfmaq_n_f32(top, vsubq_f32(bottom, top), fy)));
        const uint8x8_t packed = vmovn_u16(vcombine_u16(vmovn_u32(rounded), vdup_n_u16(0)));
        return vget_lane_u32(vreinterpret_u32_u8(packed), 0);
#elif defined(_M_X64) || defined(__SSE2__)
        // Same float operations in the same order as lerpChannel (separate multiply and add, so
        // the result is bit-identical), then lround's half-away-from-zero for the non-negative
        // range: truncate, and add one when the exact fraction is at least 0.5. Movie frames are
        // bilinear sprites, and four scalar lround calls per pixel were ~20% of the GS thread.
        const __m128i zero = _mm_setzero_si128();
        auto channels = [&](uint32_t texel)
        {
            const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(texel));
            return _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(bytes, zero), zero));
        };
        const __m128 f00 = channels(c00);
        const __m128 f10 = channels(c10);
        const __m128 f01 = channels(c01);
        const __m128 f11 = channels(c11);
        const __m128 vfx = _mm_set1_ps(fx);
        const __m128 vfy = _mm_set1_ps(fy);
        const __m128 top = _mm_add_ps(f00, _mm_mul_ps(_mm_sub_ps(f10, f00), vfx));
        const __m128 bottom = _mm_add_ps(f01, _mm_mul_ps(_mm_sub_ps(f11, f01), vfx));
        const __m128 value = _mm_add_ps(top, _mm_mul_ps(_mm_sub_ps(bottom, top), vfy));
        const __m128i truncated = _mm_cvttps_epi32(value);
        const __m128 fraction = _mm_sub_ps(value, _mm_cvtepi32_ps(truncated));
        const __m128i roundUp = _mm_castps_si128(_mm_cmpge_ps(fraction, _mm_set1_ps(0.5f)));
        __m128i rounded = _mm_sub_epi32(truncated, roundUp); // roundUp lanes are -1
        rounded = _mm_max_epi16(_mm_min_epi16(rounded, _mm_set1_epi32(255)), zero);
        const __m128i packed = _mm_packus_epi16(_mm_packs_epi32(rounded, zero), zero);
        return static_cast<uint32_t>(_mm_cvtsi128_si32(packed));
#else
        uint32_t out = 0u;
        for (uint32_t shift = 0; shift < 32u; shift += 8u)
            out |= static_cast<uint32_t>(lerpChannel(static_cast<uint8_t>(c00 >> shift), static_cast<uint8_t>(c10 >> shift),
                                                     static_cast<uint8_t>(c01 >> shift), static_cast<uint8_t>(c11 >> shift), fx, fy))
                   << shift;
        return out;
#endif
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    // Both circuits read the same buffer one line apart and are blended: the libgraph-style anti-flicker
    // filter (Mark of Kri's engPutAARegisters, DBY = field / field + 1 in menus and cutscenes). It is one
    // picture, shown here as one circuit without the field line offset, so the source stays the same from
    // field to field (like PCSX2's "PCRTC anti-blur"). PS2X_PCRTC_ANTIBLUR=0 shows the real blend.
    bool antiFlickerPair(uint64_t pmode64, uint64_t dispfb1, uint64_t dispfb2, uint64_t display1, uint64_t display2,
                         GSDisplayReadOrigin &origin)
    {
        static const bool enabled = [] { const char *e = std::getenv("PS2X_PCRTC_ANTIBLUR"); return !(e && e[0] == '0'); }();
        if (!enabled)
            return false;
        const GSPmodeState pm = decodePmode(pmode64);
        if (!pm.enableCrt1 || !pm.enableCrt2 || pm.slbg)
            return false;
        const GSFrameReg f1 = decodeDisplayFrame(dispfb1), f2 = decodeDisplayFrame(dispfb2);
        const GSDisplayReadOrigin o1 = decodeDisplayReadOrigin(dispfb1), o2 = decodeDisplayReadOrigin(dispfb2);
        uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
        decodeDisplaySize(display1, w1, h1);
        decodeDisplaySize(display2, w2, h2);
        const uint32_t dy = o1.y > o2.y ? o1.y - o2.y : o2.y - o1.y;
        const uint32_t dh = h1 > h2 ? h1 - h2 : h2 - h1;
        if (f1.fbp != f2.fbp || f1.fbw != f2.fbw || f1.psm != f2.psm || o1.x != o2.x || dy > 1u || w1 != w2 || dh > 1u || w1 == 0u)
            return false;
        origin.x = o2.x;
        origin.y = std::min(o1.y, o2.y) & ~1u; // 0 in both fields (DBY 0/1 and 1/2)
        return true;
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}



class GSCpuBackend::RasterWorkers
{
public:
    explicit RasterWorkers(uint32_t participants)
        : m_participants(participants)
    {
        for (uint32_t index = 1; index < participants; ++index)
            m_threads.emplace_back([this, index]() { loop(index); });
    }

    ~RasterWorkers()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
            m_published.store(UINT64_MAX, std::memory_order_release);
        }
        m_start.notify_all();
        for (std::thread &thread : m_threads)
            thread.join();
    }

    uint32_t participants() const { return m_participants; }

    // Starts job on the worker threads only; the caller joins it with finish(), which also runs it on the
    // calling thread so the caller helps with whatever is left instead of waiting.
    void start(const std::function<void(uint32_t)> *job)
    {
        publish(job);
    }

    void finish()
    {
        if (!gsStatsEnabled())
        {
            (*m_job.load(std::memory_order_relaxed))(0u);
            join();
            return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        (*m_job.load(std::memory_order_relaxed))(0u);
        const auto t1 = std::chrono::steady_clock::now();
        join();
        const auto t2 = std::chrono::steady_clock::now();
        GSStatCounters &stats = gsStats();
        stats.finishBandNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()), std::memory_order_relaxed);
        stats.finishJoinNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count()), std::memory_order_relaxed);
        stats.finishCount.fetch_add(1u, std::memory_order_relaxed);
    }

    // Runs band(i) for i in [0, bands), each once, with every participant taking the next band as it
    // finishes one, so a band that was estimated low does not leave the others waiting.
    void runBands(uint32_t bands, const std::function<void(uint32_t)> &band)
    {
        std::atomic<uint32_t> next{0u};
        const std::function<void(uint32_t)> job = [&](uint32_t)
        {
            for (uint32_t i = next.fetch_add(1u, std::memory_order_relaxed); i < bands; i = next.fetch_add(1u, std::memory_order_relaxed))
                band(i);
        };
        run(job);
    }

    // Runs job(i) for every participant; the caller is participant 0.
    void run(const std::function<void(uint32_t)> &job)
    {
        publish(&job);
        job(0u);
        join();
    }

private:
    // Batches arrive a few hundred times a second with gaps of tens to hundreds of microseconds; waking
    // seven sleeping threads through a condition variable each time left the workers idle for much of
    // every batch. Workers and the joining thread spin this long before they sleep.
    // PS2X_GS_NOSPIN=1 sleeps at once, as the pool did before.
    const std::chrono::microseconds kSpin{std::getenv("PS2X_GS_NOSPIN") ? 0 : 300};

    void publish(const std::function<void(uint32_t)> *job)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_job.store(job, std::memory_order_relaxed);
            m_remaining.store(m_participants - 1u, std::memory_order_relaxed);
            ++m_generation;
            m_published.store(m_generation, std::memory_order_release);
        }
        m_start.notify_all();
    }

    void join()
    {
        if (m_remaining.load(std::memory_order_acquire) != 0u)
        {
            const auto until = std::chrono::steady_clock::now() + kSpin;
            for (uint32_t spins = 1u; m_remaining.load(std::memory_order_acquire) != 0u; ++spins)
            {
                spinPause();
                if ((spins & 63u) == 0u && std::chrono::steady_clock::now() > until)
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_done.wait(lock, [this]() { return m_remaining.load(std::memory_order_acquire) == 0u; });
                    break;
                }
            }
        }
        m_job.store(nullptr, std::memory_order_relaxed);
    }

    static void spinPause()
    {
#if defined(_M_X64) || defined(__SSE2__)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
    }

    void loop(uint32_t index)
    {
        pinWorkerThreadToCore(index);
        ps2xHostTuneHotThread();
        if (index == 1u)
            ps2xHostSamplerRegisterThread("gsw"); // one raster worker, for PS2X_HOST_SAMPLE
        uint64_t seen = 0;
        for (;;)
        {
            uint64_t generation = m_published.load(std::memory_order_acquire);
            if (generation == seen)
            {
                const auto until = std::chrono::steady_clock::now() + kSpin;
                for (uint32_t spins = 1u; (generation = m_published.load(std::memory_order_acquire)) == seen; ++spins)
                {
                    spinPause();
                    if ((spins & 63u) == 0u && std::chrono::steady_clock::now() > until)
                        break;
                }
            }
            if (generation == seen)
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_start.wait(lock, [&]() { return m_stop || m_generation != seen; });
                if (m_stop)
                    return;
                generation = m_generation;
            }
            if (generation == UINT64_MAX) // published by the destructor
                return;
            seen = generation;
            const std::function<void(uint32_t)> *job = m_job.load(std::memory_order_relaxed);
            (*job)(index);
            if (m_remaining.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
            {
                // The joiner may be asleep: take the lock so the notification cannot slip in between its
                // check and its wait.
                std::lock_guard<std::mutex> lock(m_mutex);
                m_done.notify_one();
            }
        }
    }

    uint32_t m_participants = 1;
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_start;
    std::condition_variable m_done;
    std::atomic<const std::function<void(uint32_t)> *> m_job{nullptr};
    std::atomic<uint64_t> m_published{0u};
    std::atomic<uint32_t> m_remaining{0u};
    uint64_t m_generation = 0;
    bool m_stop = false;
};

namespace
{
    uint32_t defaultRasterParticipants()
    {
        static const uint32_t participants = []()
        {
            if (const char *value = std::getenv("PS2X_GS_THREADS"))
                return static_cast<uint32_t>(std::clamp(std::atoi(value), 1, 16));
            // The EE game thread and the host window each need a core; 3D scenes are fill-rate bound and
            // keep scaling with every raster thread up to that (20 -> 27 vblanks/s on 8 cores going 4 -> 6).
            // Capped at 6: past that the GS thread's own serial work bounds the renderer (training-yard replay
            // 7.8 s at 6 threads, 8.3 s at 8), and the extra workers take cores the EE, audio and host threads
            // need (live yard median 59.4 -> 60 vblanks/s going 8 -> 6 on a 12900K).
            const uint32_t cores = std::max(1u, std::thread::hardware_concurrency());
            return std::clamp(cores > 2u ? cores - 2u : 1u, 1u, 6u);
        }();
        return participants;
    }

    constexpr size_t kMaxPendingPrimitives = 8192u;
    // Row ranges per participant: pixel estimates are only bounding boxes, and a participant can run on a
    // slow core or be preempted, so ranges down to single 8-row groups taken on demand keep every participant
    // busy until the batch ends (4 per participant left workers 16% idle in 3D scenes).
    uint32_t bandsPerWorker()
    {
        static const uint32_t value = []()
        {
            if (const char *env = std::getenv("PS2X_GS_BANDS"))
                return static_cast<uint32_t>(std::clamp(std::atoi(env), 1, 64));
            return 32u;
        }();
        return value;
    }
    constexpr uint64_t kMaxPendingPixels = 1u << 22u;
    // Below this, waking the workers costs more than drawing the batch on the calling thread.
    constexpr uint64_t kMinParallelPixels = 16384u;

    // T8H/T4HL/T4HH texels are the top byte of 32-bit words, which RGB24/Z24 writes never change, so such a
    // texture can share pages with a 24-bit colour or depth buffer without depending on what is drawn.
    bool readsTopByteOnly(uint32_t psm)
    {
        return psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool keepsTopByte(uint32_t psm)
    {
        return psm == GS_PSM_CT24 || psm == GS_PSM_Z24;
    }

    // The pages of a span as a mask. Queueing tests and marks several spans of a whole frame per primitive,
    // which bit by bit cost the GS thread more than 5% of its time in 3D scenes.
    GSPageBits spanMask(const PageSpan &span)
    {
        GSPageBits mask;
        mask.setRange(span.first % 512u, span.count);
        return mask;
    }

    void markPages(GSPageBits &pages, const PageSpan &span)
    {
        pages.setRange(span.first % 512u, span.count);
    }

    bool anyPage(const GSPageBits &pages, const PageSpan &span)
    {
        return span.count != 0u && pages.intersects(spanMask(span));
    }

    struct PixelBounds
    {
        int x0 = 0;
        int y0 = 0;
        int x1 = -1;
        int y1 = -1;

        bool empty() const { return x1 < x0 || y1 < y0; }
        uint64_t area() const { return empty() ? 0u : static_cast<uint64_t>(x1 - x0 + 1) * static_cast<uint64_t>(y1 - y0 + 1); }
    };

    // Pixels a primitive can draw: its vertex box (rounded outwards, as every rasterizer stays inside it)
    // within the scissor.
    PixelBounds primitiveBounds(const GSPrimitiveBatch &batch)
    {
        const auto &ctx = batch.state.context;
        float minX = batch.vertices[0].x, maxX = minX, minY = batch.vertices[0].y, maxY = minY;
        for (uint32_t i = 1; i < std::min<uint32_t>(batch.vertexCount, 3u); ++i)
        {
            minX = std::min(minX, batch.vertices[i].x);
            maxX = std::max(maxX, batch.vertices[i].x);
            minY = std::min(minY, batch.vertices[i].y);
            maxY = std::max(maxY, batch.vertices[i].y);
        }
        auto toPixel = [](double value, int offset, int lo, int hi)
        {
            const double pixel = value - static_cast<double>(offset);
            if (!(pixel >= static_cast<double>(lo)))
                return lo;
            if (pixel > static_cast<double>(hi))
                return hi;
            return static_cast<int>(pixel);
        };
        const int ofx = static_cast<int>(ctx.xyoffset.ofx >> 4);
        const int ofy = static_cast<int>(ctx.xyoffset.ofy >> 4);
        const int sx0 = static_cast<int>(ctx.scissor.x0), sx1 = static_cast<int>(ctx.scissor.x1);
        const int sy0 = static_cast<int>(ctx.scissor.y0), sy1 = static_cast<int>(ctx.scissor.y1);
        PixelBounds bounds;
        if (std::isnan(minX) || std::isnan(maxX) || std::isnan(minY) || std::isnan(maxY))
            return {sx0, sy0, sx1, sy1};
        if (maxX - ofx < sx0 || minX - ofx > sx1 + 1 || maxY - ofy < sy0 || minY - ofy > sy1 + 1)
            return bounds;
        bounds.x0 = toPixel(std::floor(static_cast<double>(minX)), ofx, sx0, sx1);
        bounds.x1 = toPixel(std::ceil(static_cast<double>(maxX)), ofx, sx0, sx1);
        bounds.y0 = toPixel(std::floor(static_cast<double>(minY)), ofy, sy0, sy1);
        bounds.y1 = toPixel(std::ceil(static_cast<double>(maxY)), ofy, sy0, sy1);
        return bounds;
    }

    // Each row also costs some setup besides its pixels.
    constexpr uint64_t kRowCost = 8u;

    void addRowWeights(std::array<uint64_t, 256> &weights, const PixelBounds &bounds)
    {
        if (bounds.empty())
            return;
        const uint64_t width = static_cast<uint64_t>(bounds.x1 - bounds.x0 + 1) + kRowCost;
        for (int group = bounds.y0 >> 3; group <= (bounds.y1 >> 3) && group < 256; ++group)
        {
            const int rows = std::min(bounds.y1, group * 8 + 7) - std::max(bounds.y0, group * 8) + 1;
            weights[static_cast<size_t>(group)] += width * static_cast<uint64_t>(rows);
        }
    }
}

void GSCpuBackend::BalanceRows(const RowWeights &weights, uint32_t participants, std::vector<RowRange> &ranges)
{
    // Contiguous ranges keep each band's writes together; cuts fall between 8-row groups, which no
    // swizzled block straddles.
    ranges.assign(participants, RowRange{});
    uint64_t total = 0u;
    for (uint64_t weight : weights)
        total += weight;
    uint64_t sum = 0u;
    uint32_t band = 0u;
    int begin = std::numeric_limits<int>::min();
    for (uint32_t group = 0; group < kRowGroups && band + 1u < participants; ++group)
    {
        sum += weights[group];
        while (band + 1u < participants && sum * participants >= total * (band + 1u))
        {
            const int end = static_cast<int>((group + 1u) * 8u);
            ranges[band] = {begin, end};
            begin = end;
            ++band;
        }
    }
    ranges[band] = {begin, std::numeric_limits<int>::max()};
}

void GSCpuBackend::OrderBands(const RowWeights &weights, const std::vector<RowRange> &ranges, std::vector<uint32_t> &order)
{
    // Heaviest first: a heavy band taken last keeps every other participant waiting for it at the end of
    // the batch.
    std::vector<uint64_t> load(ranges.size(), 0u);
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        const int64_t begin = std::max<int64_t>(ranges[i].begin, 0);
        const int64_t end = std::min<int64_t>(ranges[i].end, static_cast<int64_t>(kRowGroups) * 8);
        for (int64_t group = begin / 8; group < (end + 7) / 8; ++group)
            load[i] += weights[static_cast<size_t>(group)];
    }
    order.resize(ranges.size());
    for (uint32_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return load[a] > load[b]; });
}

GSCpuBackend::~GSCpuBackend()
{
    SetAsync(false);
    // Workers must not outlive the batch they draw, nor the batch the backend that owns it.
    std::lock_guard<std::mutex> lock(m_mutex);
    WaitInFlightUnlocked();
}

void GSCpuBackend::SetRasterThreads(uint32_t participants)
{
    WaitForQueue();
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Other);
    m_rasterParticipants = participants;
}

uint32_t GSCpuBackend::RasterParticipants() const
{
    return m_rasterParticipants != 0u ? m_rasterParticipants : defaultRasterParticipants();
}

void GSCpuBackend::QueuePrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    uint32_t minX = 0u, minY = 0u;
    uint32_t maxX = ctx.scissor.x1;
    uint32_t maxY = ctx.scissor.y1;
    // Sprites and triangles touch only pixels inside their vertices' bounding box (widened by a
    // pixel for rounding), so their target pages are those of that box within the scissor rather
    // than of the whole scissor.
    if (batch.vertexCount >= 2u &&
        (state.prim.type == GS_PRIM_SPRITE || state.prim.type == GS_PRIM_TRIANGLE ||
         state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN))
    {
        const uint32_t count = state.prim.type == GS_PRIM_SPRITE ? 2u : std::min<uint32_t>(batch.vertexCount, 3u);
        const float ofxF = static_cast<float>(ctx.xyoffset.ofx >> 4);
        const float ofyF = static_cast<float>(ctx.xyoffset.ofy >> 4);
        float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
        for (uint32_t i = 0; i < count; ++i)
        {
            bx0 = std::min(bx0, batch.vertices[i].x - ofxF);
            bx1 = std::max(bx1, batch.vertices[i].x - ofxF);
            by0 = std::min(by0, batch.vertices[i].y - ofyF);
            by1 = std::max(by1, batch.vertices[i].y - ofyF);
        }
        if (std::isfinite(bx0) && std::isfinite(bx1) && std::isfinite(by0) && std::isfinite(by1))
        {
            const float lx = std::max(std::floor(bx0) - 1.0f, static_cast<float>(ctx.scissor.x0));
            const float ly = std::max(std::floor(by0) - 1.0f, static_cast<float>(ctx.scissor.y0));
            const float hx = std::min(std::ceil(bx1) + 1.0f, static_cast<float>(ctx.scissor.x1));
            const float hy = std::min(std::ceil(by1) + 1.0f, static_cast<float>(ctx.scissor.y1));
            if (lx <= hx && ly <= hy && lx >= 0.0f && ly >= 0.0f)
            {
                minX = static_cast<uint32_t>(lx);
                minY = static_cast<uint32_t>(ly);
                maxX = static_cast<uint32_t>(hx);
                maxY = static_cast<uint32_t>(hy);
            }
        }
    }
    const uint32_t fbw = std::max<u32>(ctx.frame.fbw, 1u);
    // Batching (span keys, pending-page masks) keeps the whole-scissor spans; the tight spans
    // below only decide whether one primitive reads what it writes.
    const PageSpan frame = pageSpan(GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw, ctx.frame.psm, 0u, 0u, ctx.scissor.x1, ctx.scissor.y1);
    const PageSpan depth = pageSpan(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, ctx.zbuf.psm, 0u, 0u, ctx.scissor.x1, ctx.scissor.y1);
    const PageSpan frameOwn = pageSpan(GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw, ctx.frame.psm, minX, minY, maxX, maxY);
    // With ZMSK set and a depth test that never consults the buffer (ZTE=0, NEVER or ALWAYS), the
    // primitive neither reads nor writes depth, so the depth buffer's pages are not its business.
    const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool depthUntouched = ctx.zbuf.zmask && (((ctx.test >> 16) & 1u) == 0u || ztst <= 1u);
    const PageSpan depthOwn = depthUntouched ? PageSpan{}
                                          : pageSpan(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, ctx.zbuf.psm, minX, minY, maxX, maxY);
    PageSpan texture{};
    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const uint32_t extentU = (ctx.clamp & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t extentV = ((ctx.clamp >> 2) & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureHeight, 1u);
        texture = pageSpan(tex.tbp0, tex.tbw, tex.psm, 0u, 0u, extentU - 1u, extentV - 1u);

        // A sprite samples only the texel rectangle between its two UV corners (DrawSprite
        // interpolates linearly between them; bilinear reads one more texel on each side). When
        // that rectangle lies inside the texture, wrapping and clamping never leave it, so the
        // pages it can read are those of the rectangle alone. Movie frames are 512x512 textures
        // whose declared extent reaches the depth buffer while the sampled strip does not; the
        // whole-texture span made every movie sprite draw alone on the GS thread.
        const uint8_t wrapModeU = static_cast<uint8_t>(ctx.clamp & 0x3u);
        const uint8_t wrapModeV = static_cast<uint8_t>((ctx.clamp >> 2) & 0x3u);
        if (state.prim.type == GS_PRIM_SPRITE && wrapModeU < 2u && wrapModeV < 2u)
        {
            const GSVertex &a = batch.vertices[0];
            const GSVertex &b = batch.vertices[1];
            float ua, va, ub, vb;
            if (state.prim.fst)
            {
                ua = static_cast<float>(a.u >> 4);
                va = static_cast<float>(a.v >> 4);
                ub = static_cast<float>(b.u >> 4);
                vb = static_cast<float>(b.v >> 4);
            }
            else
            {
                const float qa = fabsQ(a.q);
                const float qb = fabsQ(b.q);
                ua = (a.s / qa) * static_cast<float>(state.textureWidth);
                va = (a.t / qa) * static_cast<float>(state.textureHeight);
                ub = (b.s / qb) * static_cast<float>(state.textureWidth);
                vb = (b.t / qb) * static_cast<float>(state.textureHeight);
            }
            // The texels the sprite weights, from DrawSprite's own arithmetic: coordinates are
            // linear in the pixel, so the extremes come from the first and last pixel centres. A
            // bilinear tap whose weight is exactly zero leaves the result unchanged (lerpTexels
            // computes top + (bottom - top) * 0), so it reads nothing that matters. Movie sprites
            // end exactly on texel row 448, the first row that shares pages with the depth buffer
            // they write: padding by a row made every one of them draw alone on the GS thread.
            const int ofx = ctx.xyoffset.ofx >> 4;
            const int ofy = ctx.xyoffset.ofy >> 4;
            int sx0 = static_cast<int>(a.x) - ofx, sx1 = static_cast<int>(b.x) - ofx;
            int sy0 = static_cast<int>(a.y) - ofy, sy1 = static_cast<int>(b.y) - ofy;
            alignSprite(state, a, b, sx0, sy0, sx1, sy1, ua, va, ub, vb);
            // DrawSprite swaps the corners' positions but keeps v0/v1 texture coordinates.
            const int spanX = std::max(1, std::abs(sx1 - sx0));
            const int spanY = std::max(1, std::abs(sy1 - sy0));
            const int texWi = std::max<int>(static_cast<int>(state.textureWidth), 1);
            const int texHi = std::max<int>(static_cast<int>(state.textureHeight), 1);
            auto axisRange = [&](float f0, float f1, int span, int size, uint32_t &lo, uint32_t &hi) -> bool
            {
                const float spanF = static_cast<float>(span);
                int minRow = INT32_MAX, maxRow = INT32_MIN;
                for (int i : {0, span - 1})
                {
                    const float t = (static_cast<float>(i) + 0.5f) / spanF;
                    const float texF = f0 + (f1 - f0) * t;
                    const float coord = state.prim.fst ? texF : (texF / static_cast<float>(size)) * (1.0f / fabsQ(1.0f)) * static_cast<float>(size);
                    if (!std::isfinite(coord))
                        return false;
                    if (!state.linearFilter)
                    {
                        const int c = static_cast<int>(coord);
                        if (coord < 0.0f) return false;
                        minRow = std::min(minRow, c);
                        maxRow = std::max(maxRow, c);
                        continue;
                    }
                    const float sample = coord - 0.5f;
                    const int c0 = static_cast<int>(std::floor(sample));
                    const float frac = sample - static_cast<float>(c0);
                    minRow = std::min(minRow, frac < 1.0f ? c0 : c0 + 1);
                    maxRow = std::max(maxRow, frac > 0.0f ? c0 + 1 : c0);
                }
                if (minRow < 0 || maxRow >= size)
                    return false; // the taps wrap: keep the whole texture
                lo = static_cast<uint32_t>(minRow);
                hi = static_cast<uint32_t>(maxRow);
                return true;
            };
            uint32_t x0, x1, y0, y1;
            if (axisRange(ua, ub, spanX, texWi, x0, x1) && axisRange(va, vb, spanY, texHi, y0, y1) &&
                x1 < extentU && y1 < extentV)
            {
                texture = pageSpan(tex.tbp0, tex.tbw, tex.psm, x0, y0, x1, y1);
            }
        }
    }
    // Triangles: every sampled coordinate lies in the hull of the vertices' coordinates (affine
    // or perspective-correct with q of one sign), so the taps lie in its bounding box widened by
    // one bilinear tap. Movie frames are 512x512 textures drawn as triangle strips whose rows
    // below 448 share pages with the depth buffer; the whole-texture span drew every movie
    // triangle alone on the GS thread.
    if (state.prim.tme && batch.vertexCount == 3u &&
        (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN))
    {
        const uint8_t wrapModeU = static_cast<uint8_t>(ctx.clamp & 0x3u);
        const uint8_t wrapModeV = static_cast<uint8_t>((ctx.clamp >> 2) & 0x3u);
        const int texWi = std::max<int>(static_cast<int>(state.textureWidth), 1);
        const int texHi = std::max<int>(static_cast<int>(state.textureHeight), 1);
        if (wrapModeU < 2u && wrapModeV < 2u)
        {
            float uMin = 1e30f, uMax = -1e30f, vMin = 1e30f, vMax = -1e30f;
            bool ok = true;
            bool qPositive = false, qNegative = false;
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const GSVertex &vx = batch.vertices[i];
                float u, v;
                if (state.prim.fst)
                {
                    u = static_cast<float>(vx.u) / 16.0f;
                    v = static_cast<float>(vx.v) / 16.0f;
                }
                else
                {
                    if (!(std::fabs(vx.q) > 1.0e-8f))
                    {
                        ok = false;
                        break;
                    }
                    (vx.q > 0.0f ? qPositive : qNegative) = true;
                    u = (vx.s / vx.q) * static_cast<float>(texWi);
                    v = (vx.t / vx.q) * static_cast<float>(texHi);
                }
                if (!std::isfinite(u) || !std::isfinite(v))
                {
                    ok = false;
                    break;
                }
                uMin = std::min(uMin, u); uMax = std::max(uMax, u);
                vMin = std::min(vMin, v); vMax = std::max(vMax, v);
                if (state.prim.fst)
                {
                    // Integer-texel paths truncate the 12.4 coordinate.
                    uMin = std::min(uMin, static_cast<float>(vx.u >> 4));
                    vMin = std::min(vMin, static_cast<float>(vx.v >> 4));
                }
            }
            if (ok && !(qPositive && qNegative))
            {
                // A small margin covers interpolation rounding; nearest sampling reads within it too.
                // Bilinear taps reach floor(c - 0.5) and one past it; nearest reads floor(c). An axis
                // whose taps could wrap keeps its whole extent.
                const float eps = 1.0f / 64.0f;
                auto axis = [&](float lo, float hi, int size, uint32_t &first, uint32_t &last)
                {
                    int a0, a1;
                    if (state.linearFilter)
                    {
                        a0 = static_cast<int>(std::floor(lo - 0.5f - eps));
                        a1 = static_cast<int>(std::floor(hi - 0.5f + eps)) + 1;
                    }
                    else
                    {
                        // static_cast<int> truncates toward zero, so (-1, 0) still reads texel 0.
                        a0 = lo - eps > -1.0f ? std::max(0, static_cast<int>(std::floor(lo - eps))) : -1;
                        a1 = static_cast<int>(std::floor(hi + eps));
                    }
                    if (a0 < 0 || a1 >= size)
                    {
                        first = 0u;
                        last = static_cast<uint32_t>(size - 1);
                    }
                    else
                    {
                        first = static_cast<uint32_t>(a0);
                        last = static_cast<uint32_t>(a1);
                    }
                };
                uint32_t x0, x1, y0, y1;
                axis(uMin, uMax, texWi, x0, x1);
                axis(vMin, vMax, texHi, y0, y1);
                texture = pageSpan(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, x0, y0, x1, y1);
            }
        }
    }
    // T8H/T4HL/T4HH sample only the top byte of 32-bit words, which RGB24/Z24 writes leave alone, so
    // such reads do not depend on the order of those writes.
    const bool topReader = texture.count != 0u && readsTopByteOnly(ctx.tex0.psm);
    const PageSpan frameTop = keepsTopByte(ctx.frame.psm) ? PageSpan{} : frame;
    const PageSpan depthTop = keepsTopByte(ctx.zbuf.psm) ? PageSpan{} : depth;
    const PageSpan frameOwnTop = keepsTopByte(ctx.frame.psm) ? PageSpan{} : frameOwn;
    const PageSpan depthOwnTop = keepsTopByte(ctx.zbuf.psm) ? PageSpan{} : depthOwn;
    auto readsChanged = [&](const PageSpan &written, const PageSpan &writtenTop)
    {
        return topReader ? spansOverlap(texture, writtenTop) : spansOverlap(texture, written);
    };

    // A pixel's colour and depth must not share memory, and the primitive must not sample anything its
    // own writes change; otherwise it is drawn alone, in order.
    if (spansOverlap(frameOwn, depthOwn) || (texture.count != 0u && (readsChanged(frameOwn, frameOwnTop) || readsChanged(depthOwn, depthOwnTop))))
    {
        if (gsStatsEnabled())
        {
            static std::atomic<uint32_t> s_aloneLogs{0u};
            const uint32_t aloneIndex = s_aloneLogs.fetch_add(1u, std::memory_order_relaxed);
            if (aloneIndex < 8u || (aloneIndex % 500u) == 0u)
            {
                std::fprintf(stderr,
                             "[gs:alone] #%u prim=%u fd=%d tf=%d td=%d fbp=%u fpsm=0x%x zbp=%u zpsm=0x%x zmsk=%u test=0x%llx tbp0=%u tpsm=0x%x tw=%d th=%d clamp=0x%llx\n",
                             aloneIndex, static_cast<unsigned>(state.prim.type), spansOverlap(frameOwn, depthOwn) ? 1 : 0,
                             texture.count != 0u && readsChanged(frameOwn, frameOwnTop) ? 1 : 0,
                             texture.count != 0u && readsChanged(depthOwn, depthOwnTop) ? 1 : 0,
                             static_cast<unsigned>(ctx.frame.fbp), static_cast<unsigned>(ctx.frame.psm),
                             static_cast<unsigned>(ctx.zbuf.zbp), static_cast<unsigned>(ctx.zbuf.psm),
                             static_cast<unsigned>(ctx.zbuf.zmask ? 1u : 0u), static_cast<unsigned long long>(ctx.test),
                             static_cast<unsigned>(ctx.tex0.tbp0), static_cast<unsigned>(ctx.tex0.psm),
                             state.textureWidth, state.textureHeight, static_cast<unsigned long long>(ctx.clamp));
                for (uint32_t i = 0; i < batch.vertexCount; ++i)
                {
                    const GSVertex &a = batch.vertices[i];
                    std::fprintf(stderr, "[gs:alone-v] ofs=(%d,%d) fst=%d lin=%d xy=(%g,%g) uv=(%u,%u) stq=(%g,%g,%g) texspan=%u+%u\n",
                                 ctx.xyoffset.ofx >> 4, ctx.xyoffset.ofy >> 4, state.prim.fst ? 1 : 0, state.linearFilter ? 1 : 0, static_cast<double>(a.x), static_cast<double>(a.y),
                                 static_cast<unsigned>(a.u), static_cast<unsigned>(a.v), a.s, a.t, a.q, texture.first, texture.count);
                }
            }
        }
        FlushPendingUnlocked(FlushReason::DrawAlone);
        GSStatTimer timer(kTimeAlone);
        if (gsStatsEnabled())
            gsStats().alonePrims.fetch_add(1u, std::memory_order_relaxed);
        DrawPrimitive(batch);
        return;
    }
    const bool selfAlias = texture.count != 0u && (spansOverlap(texture, frameOwn) || spansOverlap(texture, depthOwn));
    // Tracked batches log overwritten words through direct target addressing, and rely on every
    // primitive reading a texel before writing a pixel and on all of them writing the same pages.
    const bool samplesEveryPixel = state.prim.type == GS_PRIM_SPRITE || state.prim.type == GS_PRIM_TRIANGLE ||
                                   state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN;
    // An untextured primitive reads no texels, so it never moves the texture cache; its writes are undo-logged
    // like any other. Mark of Kri keeps its 8-bit textures in the top byte of the RGB24 frame and interleaves
    // untextured strips with them: requiring TME split every tracked batch there (300 flushes/s, the yard's
    // frame-rate dips).
    const bool trackable = (state.prim.tme || !g_strictTracking) && samplesEveryPixel && GSMem::TargetPixelOffset(ctx.frame.psm) &&
                           GSMem::TargetPixelOffset(ctx.zbuf.psm);
    if (selfAlias && !trackable)
    {
        if (gsStatsEnabled())
        {
            static std::atomic<uint32_t> s_selfLogs{0u};
            const uint32_t idx = s_selfLogs.fetch_add(1u, std::memory_order_relaxed);
            if (idx < 4u || (idx % 500u) == 0u)
                std::fprintf(stderr, "[gs:alone-self] #%u prim=%u tme=%d fpsm=0x%x zpsm=0x%x tbp0=%u tex=%u+%u frame=%u+%u depth=%u+%u\n", idx,
                             static_cast<unsigned>(state.prim.type), state.prim.tme ? 1 : 0, static_cast<unsigned>(ctx.frame.psm),
                             static_cast<unsigned>(ctx.zbuf.psm), static_cast<unsigned>(ctx.tex0.tbp0), texture.first, texture.count,
                             frame.first, frame.count, depth.first, depth.count);
        }
        FlushPendingUnlocked(FlushReason::DrawAlone);
        GSStatTimer timer(kTimeAlone);
        if (gsStatsEnabled())
            gsStats().alonePrims.fetch_add(1u, std::memory_order_relaxed);
        DrawPrimitive(batch);
        return;
    }

    // Every queued primitive must address colour and depth the same way, so a pixel's bytes stay on the
    // row range that owns the pixel.
    const uint64_t targetKey = (static_cast<uint64_t>(ctx.frame.fbp) << 0u) ^ (static_cast<uint64_t>(fbw) << 12u) ^
                               (static_cast<uint64_t>(ctx.frame.psm) << 20u) ^ (static_cast<uint64_t>(ctx.zbuf.zbp) << 28u) ^
                               (static_cast<uint64_t>(ctx.zbuf.psm) << 40u) ^ (1ull << 63u);
    const uint64_t spanKey = (static_cast<uint64_t>(frame.first) << 0u) | (static_cast<uint64_t>(frame.count) << 16u) |
                             (static_cast<uint64_t>(depth.first) << 32u) | (static_cast<uint64_t>(depth.count) << 48u);
    auto aliasesPending = [&]()
    {
        return selfAlias || anyPage(m_pendingWritePages, texture) || anyPage(m_pendingTexturePages, frame) ||
               anyPage(m_pendingTexturePages, depth);
    };
    if (!m_pending.empty())
    {
        const bool readsPendingWrites = topReader ? anyPage(m_pendingTopWritePages, texture) : anyPage(m_pendingWritePages, texture);
        const bool writesPendingReads = anyPage(m_pendingFullTexturePages, frame) || anyPage(m_pendingFullTexturePages, depth) ||
                                        anyPage(m_pendingTexturePages, frameTop) || anyPage(m_pendingTexturePages, depthTop);
        const bool tracked = m_pendingTracked || aliasesPending();
        // An untracked batch that already let a palette load read VRAM cannot become tracked (see LoadClutNow).
        const bool canTrack = m_pendingTrackable && trackable && spanKey == m_pendingSpanKey &&
                              (m_pendingTracked || m_pendingClutReadIndex == 0u);
        FlushReason reason = FlushReason::Count;
        if (targetKey != m_pendingTargetKey)
            reason = FlushReason::TargetChange;
        else if (anyPage(m_pendingDepthPages, frame) || anyPage(m_pendingFramePages, depth))
            reason = FlushReason::TargetOverlap;
        else if (readsPendingWrites)
            reason = FlushReason::ReadsPendingWrites;
        else if (writesPendingReads)
            reason = FlushReason::WritesPendingReads;
        else if (tracked && !canTrack)
        {
            reason = FlushReason::TrackMismatch;
            if (gsStatsEnabled())
            {
                static std::atomic<uint32_t> s_mismatchLogs{0u};
                const uint32_t idx = s_mismatchLogs.fetch_add(1u, std::memory_order_relaxed);
                if (idx < 16u || (idx % 400u) == 0u)
                    std::fprintf(stderr,
                                 "[gs:mismatch] #%u pendTracked=%d pendTrackable=%d trackable=%d spanEq=%d clutRead=%u prim=%u tme=%d fbp=%u fpsm=0x%x zbp=%u zpsm=0x%x tbp0=%u tpsm=0x%x selfAlias=%d topReader=%d pending=%zu\n",
                                 idx, m_pendingTracked ? 1 : 0, m_pendingTrackable ? 1 : 0, trackable ? 1 : 0,
                                 spanKey == m_pendingSpanKey ? 1 : 0, static_cast<unsigned>(m_pendingClutReadIndex),
                                 static_cast<unsigned>(state.prim.type), state.prim.tme ? 1 : 0,
                                 static_cast<unsigned>(ctx.frame.fbp), static_cast<unsigned>(ctx.frame.psm),
                                 static_cast<unsigned>(ctx.zbuf.zbp), static_cast<unsigned>(ctx.zbuf.psm),
                                 static_cast<unsigned>(ctx.tex0.tbp0), static_cast<unsigned>(ctx.tex0.psm),
                                 selfAlias ? 1 : 0, topReader ? 1 : 0, m_pending.size());
            }
        }
        if (reason != FlushReason::Count)
            FlushPendingAsyncUnlocked(reason);
    }
    if (m_pending.empty())
    {
        m_pendingSpanKey = spanKey;
        m_pendingTrackable = trackable;
    }
    m_pendingTrackable = m_pendingTrackable && trackable && spanKey == m_pendingSpanKey;
    if (!m_pendingTracked && aliasesPending())
    {
        m_pendingTracked = true;
        if (gsStatsEnabled())
        {
            GSStatCounters &stats = gsStats();
            stats.trackStart[selfAlias ? 0 : 1].fetch_add(1u, std::memory_order_relaxed);
            stats.trackSample[0] = ctx.frame.fbp;
            stats.trackSample[1] = ctx.frame.psm;
            stats.trackSample[2] = ctx.zbuf.zbp;
            stats.trackSample[3] = ctx.zbuf.psm;
            stats.trackSample[4] = ctx.tex0.tbp0;
            stats.trackSample[5] = ctx.tex0.psm;
            stats.trackSample[6] = state.prim.type;
        }
    }

    m_pendingTargetKey = targetKey;
    markPages(m_pendingWritePages, frame);
    markPages(m_pendingWritePages, depth);
    markPages(m_pendingFramePages, frame);
    markPages(m_pendingDepthPages, depth);
    markPages(m_pendingTopWritePages, frameTop);
    markPages(m_pendingTopWritePages, depthTop);
    markPages(m_pendingTexturePages, texture);
    if (!topReader)
        markPages(m_pendingFullTexturePages, texture);
    int32_t clutIndex = -1;
    if (state.prim.tme && (isFourBitIndexedPsm(ctx.tex0.psm) || isEightBitIndexedPsm(ctx.tex0.psm)))
    {
        const uint64_t clutKey = (static_cast<uint64_t>(ctx.tex0.cpsm) << 0u) | (static_cast<uint64_t>(ctx.tex0.csm) << 8u) |
                                 (static_cast<uint64_t>(ctx.tex0.csa) << 16u) | (static_cast<uint64_t>(ctx.tex0.psm) << 24u) |
                                 (static_cast<uint64_t>(state.texa.ta0) << 32u) | (static_cast<uint64_t>(state.texa.ta1) << 40u) |
                                 (static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 48u);
        if (m_pendingCluts.empty() || m_pendingClutGeneration != m_clutGeneration || m_pendingClutKey != clutKey)
        {
            m_pendingCluts.emplace_back();
            ExpandClut(state, m_pendingCluts.back().data());
            m_pendingClutGeneration = m_clutGeneration;
            m_pendingClutKey = clutKey;
        }
        clutIndex = static_cast<int32_t>(m_pendingCluts.size() - 1u);
    }
    m_pendingClutIndex.push_back(clutIndex);
    m_pending.push_back(batch);
    const PixelBounds bounds = primitiveBounds(batch);
    if (primHistEnabled())
    {
        const uint32_t bin = state.prim.tme ? (ctx.tex0.tbp0 & 0x3FFFu) : kPrimHistNone;
        PrimHistEntry &entry = primHist()[bin];
        entry.count += 1u;
        entry.pixels += static_cast<uint64_t>(bounds.area());

        PrimAlphaStats &as = primAlphaStats();
        const uint64_t area = static_cast<uint64_t>(bounds.area());
        as.prims += 1u;
        as.pixels += area;
        uint8_t flatAlpha = 0u;
        bool flat = false;
        if (batch.vertexCount >= 1u && state.prim.fst)
        {
            flatAlpha = batch.vertices[0].a;
            flat = true;
        }
        else if (batch.vertexCount >= 3u && batch.vertices[0].a == batch.vertices[1].a &&
                 batch.vertices[1].a == batch.vertices[2].a)
        {
            flatAlpha = batch.vertices[0].a;
            flat = true;
        }
        if (flat)
        {
            ++as.flatPrims;
            if (flatAlpha == 0u)
            {
                ++as.zeroAlphaPrims;
                as.zeroAlphaPixels += area;
            }
            if (!passesAlphaTest(ctx.test, flatAlpha))
            {
                ++as.failPrims;
                as.failPixels += area;
                const uint32_t afail = static_cast<uint32_t>((ctx.test >> 12) & 0x3u);
                ++as.failAafail[afail];
                const bool fbaSetsAlpha = (ctx.fba & 1u) != 0u && ctx.frame.psm != GS_PSM_CT24;
                if (fbaSetsAlpha)
                    ++as.failFbaAlpha;
                // KEEP writes nothing. FB_ONLY with an alpha of zero and colour blend C=As writes the
                // destination colour back unchanged, so only a destination-alpha bit could differ.
                const uint32_t csel = static_cast<uint32_t>((ctx.alpha >> 4) & 0x3u);
                const bool rgbNoop = state.prim.abe && csel == 2u && flatAlpha == 0u;
                if (afail == 0u || (afail == 1u && rgbNoop && !fbaSetsAlpha))
                {
                    ++as.noopPrims;
                    as.noopPixels += area;
                }
            }
        }
    }
    // A row of slack on each side: bands only use this to skip primitives that cannot reach them.
    m_pendingRows.push_back(bounds.empty() ? RowRange{0, -1} : RowRange{bounds.y0 - 1, bounds.y1 + 1});
    m_pendingTexSpans.push_back(static_cast<uint64_t>(texture.first) | (static_cast<uint64_t>(texture.count) << 32u));
    addRowWeights(m_pendingRowWeights, bounds);
    m_pendingPixels += bounds.area();
    if (m_pending.size() >= kMaxPendingPrimitives || m_pendingPixels >= kMaxPendingPixels)
        FlushPendingAsyncUnlocked(FlushReason::Full);
}

void GSCpuBackend::ClearPendingUnlocked()
{
    m_pending.clear();
    m_pendingCluts.clear();
    m_pendingClutIndex.clear();
    m_pendingRows.clear();
    m_pendingTexSpans.clear();
    m_pendingClutGeneration = UINT64_MAX;
    m_pendingClutReadIndex = 0u;
    m_pendingWritePages.reset();
    m_pendingTexturePages.reset();
    m_pendingFramePages.reset();
    m_pendingDepthPages.reset();
    m_pendingFullTexturePages.reset();
    m_pendingTopWritePages.reset();
    m_pendingTracked = false;
    m_pendingTrackable = true;
    m_pendingPixels = 0u;
    m_pendingRowWeights.fill(0u);
}

void GSCpuBackend::AddRasterStats(const RasterStats &stats)
{
    GSStatCounters &s = gsStats();
    s.boxPixels.fetch_add(stats.boxPixels, std::memory_order_relaxed);
    s.insidePixels.fetch_add(stats.insidePixels, std::memory_order_relaxed);
    s.writtenPixels.fetch_add(stats.writtenPixels, std::memory_order_relaxed);
    s.texSamples.fetch_add(stats.texSamples, std::memory_order_relaxed);
    s.bigBoxPixels.fetch_add(stats.bigBoxPixels, std::memory_order_relaxed);
    s.bigInsidePixels.fetch_add(stats.bigInsidePixels, std::memory_order_relaxed);
}

void GSCpuBackend::FlushPendingUnlocked(FlushReason reason)
{
    FlushPendingAsyncUnlocked(reason);
    WaitInFlightUnlocked();
}

void GSCpuBackend::WaitInFlightUnlocked()
{
    if (!m_inflight.active)
        return;
    InFlight &f = m_inflight;
    if (!f.inlineBand)
    {
        GSStatTimer timer(f.tracked ? kTimeTracked : kTimeUntracked);
        m_workers->finish();
    }
    f.active = false;
    for (uint32_t i = 0; i < f.bandStats.size(); ++i)
    {
        AddRasterStats(f.bandStats[i]);
        if (f.tracked)
            gsStats().undoEntries.fetch_add(m_undoLogs[i].entries.size(), std::memory_order_relaxed);
    }
    if (f.tracked)
        FinishTracked();
    else
        FinishUntracked();
}

void GSCpuBackend::FlushPendingAsyncUnlocked(FlushReason reason)
{
    // One batch in flight at a time: the next one may sample what this one draws.
    WaitInFlightUnlocked();
    if (m_pending.empty())
        return;
    const bool statsEnabled = gsStatsEnabled();
    if (statsEnabled)
        gsStats().flushes[static_cast<size_t>(reason)].fetch_add(1u, std::memory_order_relaxed);

    // On the GS thread every batch goes to the workers, small ones in a few bands (see LaunchInFlight): the GS
    // thread is the critical path, and drawing a small batch itself kept it from queueing the next one while
    // the workers sat idle (training yard replay 8.9 -> 8.2 s). Callers drawing synchronously keep small
    // batches inline, finished when the call returns. PS2X_GS_MIN_PARALLEL overrides the threshold.
    static const uint64_t asyncMinParallelPixels = []()
    {
        const char *env = std::getenv("PS2X_GS_MIN_PARALLEL");
        return env ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    bool parallel = m_pendingPixels >= (m_async ? asyncMinParallelPixels : kMinParallelPixels) && RasterParticipants() > 1u;
    // A tracked batch too small to wake the workers is still drawn as a band, on this thread: drawn serially
    // it would get palette loads queued in between wrong (see LoadClutNow).
    bool inlineBand = false;
    uint32_t livePage = 0u;
    m_inflight.staleSeedPage = UINT32_MAX;
    if (m_pendingTracked && m_texturePageCache.MatchesVram(m_vram))
    {
        // Bands read pages in place; the serial cache state is rebuilt afterwards from VRAM.
        inlineBand = !parallel;
        parallel = true;
    }
    else if (m_pendingTracked)
    {
        parallel = false;
    }
    else
    {
        // Workers read pages in place, which matches a copied page only if VRAM still holds the same bytes.
        bool inPlace = true;
        int staleWhy = 1;
        uint32_t staleSeedPage = UINT32_MAX;
        if (!m_texturePageCache.LivePage(livePage) && m_texturePageCache.CachedPage(livePage))
        {
            if (m_texturePageCache.MatchesVram(m_vram))
                m_texturePageCache.MakeLive();
            // A stale copy only answers reads of its own page. If no queued primitive samples that page and
            // no palette load read through the cache meanwhile, the serial draw replaces the copy at its first
            // read (bands reading in place see the same texels) or keeps it when nothing reads, and
            // FinishUntracked leaves the cache exactly so.
            else if (g_strictTracking || m_pendingClutReadIndex != 0u)
            {
                inPlace = false;
                staleWhy = 3;
            }
            else if (m_pendingTexturePages.test((livePage / GSMem::TexturePageCache::kPageSize) % 512u))
            {
                // Sampled: still in place when every read of the page comes before the serial cache could
                // first switch pages, so each one returns the copy; the bands then start from that copy.
                if (StaleReadsLeadUnlocked((livePage / GSMem::TexturePageCache::kPageSize) % 512u))
                    staleSeedPage = livePage;
                else
                {
                    inPlace = false;
                    staleWhy = 4;
                    if (statsEnabled)
                    {
                        // Which primitives sample what, around the stale page P: "P" only P, "p" P among
                        // others, "o" other pages only, "-" nothing.
                        static std::atomic<uint32_t> s_staleLogs{0u};
                        const uint32_t idx = s_staleLogs.fetch_add(1u, std::memory_order_relaxed);
                        if (idx < 6u || (idx % 200u) == 0u)
                        {
                            const uint32_t P = (livePage / GSMem::TexturePageCache::kPageSize) % 512u;
                            std::string shape;
                            for (size_t i = 0; i < m_pendingTexSpans.size() && shape.size() < 160u; ++i)
                            {
                                const uint32_t first = static_cast<uint32_t>(m_pendingTexSpans[i]) % 512u;
                                const uint32_t cnt = static_cast<uint32_t>(m_pendingTexSpans[i] >> 32u);
                                const bool has = cnt >= 512u || ((P + 512u - first) % 512u) < cnt;
                                shape += cnt == 0u ? '-' : !has ? 'o' : (cnt == 1u ? 'P' : 'p');
                            }
                            const GSPrimitiveBatch &b0 = m_pending.front();
                            std::fprintf(stderr, "[gs:stale] #%u P=%u prims=%zu tbp0=%u tpsm=0x%x fbp=%u shape=%s\n", idx, P,
                                         m_pending.size(), static_cast<unsigned>(b0.state.context.tex0.tbp0),
                                         static_cast<unsigned>(b0.state.context.tex0.psm), static_cast<unsigned>(b0.state.context.frame.fbp),
                                         shape.c_str());
                        }
                    }
                }
            }
        }
        // A batch too small to wake the workers is drawn as one band on this thread: the same chunked
        // band rasterizer and cache bookkeeping as a parallel batch, instead of the per-pixel serial path
        // (small batches were ~25% of the GS thread in the training yard).
        if (!inPlace && staleWhy == 4 && !g_strictTracking)
        {
            // Only reads before the serial cache first leaves the stale copy see it. Draw primitives in order
            // until it has (usually within the first one or two), then the rest read in place like any
            // untracked batch: the batch writes no page it samples, and a page loaded again is read live.
            size_t drawn = 0;
            while (drawn < m_pending.size())
            {
                const int32_t clutIndex = m_pendingClutIndex[drawn];
                DrawPrimitive(m_pending[drawn], clutIndex >= 0 ? m_pendingCluts[static_cast<size_t>(clutIndex)].data() : nullptr);
                ++drawn;
                uint32_t cached = 0u;
                if (!m_texturePageCache.CachedPage(cached) || cached != livePage || m_texturePageCache.LivePage(cached) ||
                    m_texturePageCache.MatchesVram(m_vram))
                    break;
            }
            if (statsEnabled)
                gsStats().stalePrefixPrims.fetch_add(drawn, std::memory_order_relaxed);
            if (drawn >= m_pending.size())
            {
                ClearPendingUnlocked();
                return;
            }
            // The remaining primitives keep their palettes (indices into m_pendingCluts) and rows; the page
            // sets and row weights still include the drawn ones, which only makes them conservative.
            const auto cut = static_cast<std::ptrdiff_t>(drawn);
            m_pending.erase(m_pending.begin(), m_pending.begin() + cut);
            m_pendingClutIndex.erase(m_pendingClutIndex.begin(), m_pendingClutIndex.begin() + cut);
            m_pendingRows.erase(m_pendingRows.begin(), m_pendingRows.begin() + cut);
            m_pendingTexSpans.erase(m_pendingTexSpans.begin(), m_pendingTexSpans.begin() + cut);
            if (m_texturePageCache.MatchesVram(m_vram))
                m_texturePageCache.MakeLive();
            inPlace = true;
            if (statsEnabled)
                gsStats().staleSplit.fetch_add(1u, std::memory_order_relaxed);
        }
        if (inPlace)
        {
            inlineBand = !parallel;
            parallel = true;
            m_inflight.staleSeedPage = staleSeedPage;
            if (statsEnabled && staleSeedPage != UINT32_MAX)
                gsStats().staleSeeded.fetch_add(1u, std::memory_order_relaxed);
        }
        else
        {
            parallel = false;
            if (statsEnabled)
                gsStats().serialWhy[staleWhy].fetch_add(1u, std::memory_order_relaxed);
        }
    }

    const int kind = parallel ? (m_pendingTracked ? 0 : 1) : 2;
    if (statsEnabled)
    {
        GSStatCounters &stats = gsStats();
        if (!parallel && (RasterParticipants() <= 1u || m_pendingTracked))
            stats.serialWhy[RasterParticipants() <= 1u ? 2 : 0].fetch_add(1u, std::memory_order_relaxed);
        stats.batches[kind].fetch_add(1u, std::memory_order_relaxed);
        stats.batchPrims[kind].fetch_add(m_pending.size(), std::memory_order_relaxed);
        stats.batchPixels[kind].fetch_add(m_pendingPixels, std::memory_order_relaxed);
    }
    GSStatTimer timer(kind == 0 ? kTimeTracked : kind == 1 ? kTimeUntracked : kTimeSerialBatch);
    if (parallel)
    {
        LaunchInFlight(m_pendingTracked, inlineBand);
    }
    else
    {
        for (size_t i = 0; i < m_pending.size(); ++i)
        {
            const int32_t clutIndex = m_pendingClutIndex[i];
            DrawPrimitive(m_pending[i], clutIndex >= 0 ? m_pendingCluts[static_cast<size_t>(clutIndex)].data() : nullptr);
        }
    }
    ClearPendingUnlocked();
}

void GSCpuBackend::LaunchInFlight(bool tracked, bool inlineBand)
{
    InFlight &f = m_inflight;
    // The page cached before the batch keeps whatever a sequential draw would leave in it: a page about to
    // be drawn over is snapshotted first, exactly as PrepareTexturePageCache does for the first writer.
    uint32_t livePage = 0u;
    if (m_texturePageCache.LivePage(livePage) &&
        m_pendingWritePages.test((livePage / GSMem::TexturePageCache::kPageSize) % 512u))
        m_texturePageCache.Snapshot(m_vram);
    f.cachedBefore = UINT32_MAX;
    m_texturePageCache.CachedPage(f.cachedBefore);

    if (!inlineBand && (!m_workers || m_workers->participants() != RasterParticipants()))
        m_workers = std::make_unique<RasterWorkers>(RasterParticipants());
    // Fewer bands for small batches: each band costs a cache reset and per-primitive row checks.
    // PS2X_GS_BAND_PIXELS sets the bounding-box pixels per band below the full count (0 = always full).
    static const uint64_t bandPixels = []()
    {
        const char *env = std::getenv("PS2X_GS_BAND_PIXELS");
        return env ? std::strtoull(env, nullptr, 10) : 4096ull;
    }();
    uint32_t bands = inlineBand ? 1u : m_workers->participants() * bandsPerWorker();
    if (!inlineBand && bandPixels != 0u)
        bands = static_cast<uint32_t>(std::clamp<uint64_t>(m_pendingPixels / bandPixels, m_workers->participants(), bands));
    BalanceRows(m_pendingRowWeights, bands, f.bands);
    OrderBands(m_pendingRowWeights, f.bands, f.order);
    f.tracked = tracked;
    f.kept = m_pendingTexturePages & m_pendingWritePages;
    // Grown only: one-band batches alternate with full ones, and each cache holds an 8 KB page.
    if (m_bandCaches.size() < bands)
        m_bandCaches.resize(bands);
    for (uint32_t i = 0; i < bands; ++i)
    {
        m_bandCaches[i].ResetForBand(tracked);
        if (f.staleSeedPage != UINT32_MAX)
            m_bandCaches[i].SetCopy(m_texturePageCache.CopyBytes(), f.staleSeedPage);
    }
    if (tracked)
    {
        if (m_undoLogs.size() < bands)
            m_undoLogs.resize(bands);
        for (UndoLog &log : m_undoLogs)
            log.entries.clear();
    }
    else
    {
        f.traces.assign(bands, RasterTrace{});
    }
    f.bandStats.assign(gsStatsEnabled() ? bands : 0u, RasterStats{});
    // The batch leaves the pending state, which the caller refills while the workers draw this one.
    f.prims.swap(m_pending);
    f.cluts.swap(m_pendingCluts);
    f.clutIndex.swap(m_pendingClutIndex);
    f.primRows.swap(m_pendingRows);
    f.clutReadIndex = m_pendingClutReadIndex;
    f.next.store(0u, std::memory_order_relaxed);
    f.job = [this, bands](uint32_t)
    {
        for (uint32_t i = m_inflight.next.fetch_add(1u, std::memory_order_relaxed); i < bands;
             i = m_inflight.next.fetch_add(1u, std::memory_order_relaxed))
            RasterizeInFlightBand(m_inflight.order[i]);
    };
    f.active = true;
    f.inlineBand = inlineBand;
    if (inlineBand)
        RasterizeInFlightBand(0u);
    else
        m_workers->start(&f.job);
}

void GSCpuBackend::RasterizeInFlightBand(uint32_t index)
{
    const InFlight &f = m_inflight;
    RasterContext raster{};
    raster.rowBegin = f.bands[index].begin;
    raster.rowEnd = f.bands[index].end;
    raster.cache = &m_bandCaches[index];
    raster.batched = true;
    if (f.tracked)
    {
        raster.trackReads = true;
        raster.undo = &m_undoLogs[index].entries;
        raster.undoPages = &f.kept;
    }
    else
    {
        static const bool traceLastPixel = std::getenv("PS2X_GS_NOTRACE") == nullptr;
        if (traceLastPixel)
            raster.trace = const_cast<RasterTrace *>(&f.traces[index]);
    }
    raster.stats = f.bandStats.empty() ? nullptr : const_cast<RasterStats *>(&f.bandStats[index]);
    const bool statsOn = gsStatsEnabled();
    const bool timeBand = statsOn && index < kBandTimingSlots;
    const auto bandStart = statsOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    for (size_t i = 0; i < f.prims.size(); ++i)
    {
        // Most primitives miss a given band; skipping them here avoids each one's setup per band.
        if (f.primRows[i].end < raster.rowBegin || f.primRows[i].begin >= raster.rowEnd)
            continue;
        raster.primitive = static_cast<uint32_t>(i);
        const int32_t clutIndex = f.clutIndex[i];
        raster.clut = clutIndex >= 0 ? f.cluts[static_cast<size_t>(clutIndex)].data() : nullptr;
        DrawPrimitiveRows(f.prims[i], raster);
    }
    if (statsOn && !f.bandStats.empty())
    {
        const uint64_t ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - bandStart).count());
        gsStats().kindBandNs[f.tracked ? 0 : 1].fetch_add(ns, std::memory_order_relaxed);
        gsStats().kindBandPx[f.tracked ? 0 : 1].fetch_add(f.bandStats[index].writtenPixels, std::memory_order_relaxed);
    }
    if (timeBand)
    {
        const uint64_t ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - bandStart).count());
        bandTimingNs()[index].fetch_add(ns, std::memory_order_relaxed);
        bandTimingWritten()[index].fetch_add(f.bandStats[index].writtenPixels, std::memory_order_relaxed);
        RasterPhaseCycles &cycles = rasterPhaseCycles();
        phaseTexCycles().fetch_add(cycles.tex, std::memory_order_relaxed);
        phaseStageCycles().fetch_add(cycles.stage, std::memory_order_relaxed);
        phaseWriteCycles().fetch_add(cycles.write, std::memory_order_relaxed);
        phaseSpanReadCycles().fetch_add(cycles.spanRead, std::memory_order_relaxed);
        phaseSpanBlendCycles().fetch_add(cycles.spanBlend, std::memory_order_relaxed);
        phaseSpanStoreCycles().fetch_add(cycles.spanStore, std::memory_order_relaxed);
        cycles = RasterPhaseCycles{};
    }
}

void GSCpuBackend::FinishTracked()
{
    // Every primitive samples only top bytes of the pages the batch draws into with RGB24/Z24, so every
    // pixel comes out the same drawn in any order. What a serial draw also leaves behind is the texture
    // cache: it copies a drawn-over page when loading it, so the page it ends on can hold words as they
    // were mid-batch.
    const InFlight &f = m_inflight;
    const std::vector<GSMem::TexturePageCache> &caches = m_bandCaches;
    const uint32_t bands = static_cast<uint32_t>(f.bands.size());
    const GSPageBits &kept = f.kept;
    const uint32_t cachedBefore = f.cachedBefore;

    // The page of the last texel read in serial order is where the cache ends.
    GSMem::TexturePageCache::ReadPosition lastRead{};
    uint32_t lastPage = UINT32_MAX;
    for (uint32_t i = 0; i < bands; ++i)
    {
        if (caches[i].Track().last.after(lastRead))
        {
            lastRead = caches[i].Track().last;
            lastPage = caches[i].Track().lastPage;
        }
    }
    // A palette load from VRAM between queued primitives also read through the cache (a page the batch
    // does not write); it ran before the batch was drawn and left the cache where it ends if nothing
    // after it samples.
    GSMem::TexturePageCache::ReadPosition clutRead{};
    if (f.clutReadIndex > 0u)
        clutRead = {static_cast<uint32_t>(f.clutReadIndex), std::numeric_limits<int>::min(), std::numeric_limits<int>::min(), 0u, true};
    if (!lastRead.after(clutRead))
        return;
    if (!kept.test(lastPage / GSMem::TexturePageCache::kPageSize))
    {
        // Not drawn over: the serial cache reads it in place.
        m_texturePageCache.SetLivePage(lastPage);
        return;
    }

    // The serial cache copied lastPage when it read it right after its latest read of any other page.
    GSMem::TexturePageCache::ReadPosition switchRead{};
    bool switchInsidePixel = false;
    for (uint32_t i = 0; i < bands; ++i)
    {
        const auto &track = caches[i].Track();
        if (!track.last.valid)
            continue;
        // A band ending on another page read that page last; one ending on lastPage read others before.
        const GSMem::TexturePageCache::ReadPosition candidate = track.lastPage != lastPage ? track.last : track.other;
        if (candidate.after(switchRead))
        {
            switchRead = candidate;
            switchInsidePixel = track.lastPage == lastPage && track.switchedInsidePixel;
        }
    }
    if (clutRead.after(switchRead))
    {
        switchRead = clutRead;
        switchInsidePixel = false;
    }
    // With no switch in the batch, a cache already holding the page keeps its copy (snapshotted above if
    // it was read in place); otherwise the page was copied on the batch's first read, before any write.
    if (!switchRead.valid && cachedBefore == lastPage)
        return;

    // Take what VRAM holds now and undo, newest first, every write to the page made after the copy. Each
    // word belongs to one pixel, which one band drew in serial order.
    auto drawnBeforeCopy = [&](const UndoEntry &entry)
    {
        if (!switchRead.valid)
            return false;
        if (entry.primitive != switchRead.primitive)
            return entry.primitive < switchRead.primitive;
        if (entry.y != switchRead.y)
            return entry.y < switchRead.y;
        return switchInsidePixel ? entry.x < switchRead.x : entry.x <= switchRead.x;
    };
    m_pageRebuildScratch.resize(GSMem::TexturePageCache::kPageSize);
    std::memcpy(m_pageRebuildScratch.data(), m_vram + lastPage, GSMem::TexturePageCache::kPageSize);
    for (const UndoLog &undoLog : m_undoLogs)
        for (auto entry = undoLog.entries.rbegin(); entry != undoLog.entries.rend(); ++entry)
            if (entry->offset - lastPage < GSMem::TexturePageCache::kPageSize && !drawnBeforeCopy(*entry))
                std::memcpy(m_pageRebuildScratch.data() + (entry->offset - lastPage), &entry->old, sizeof(entry->old));
    m_texturePageCache.SetCopy(m_pageRebuildScratch.data(), lastPage);
}

void GSCpuBackend::FinishUntracked()
{
    // Sequentially, the cache would end on the page of the last texel read: the last sampled pixel in
    // primitive then raster order, which lies on exactly one band.
    const InFlight &f = m_inflight;
    const std::vector<RasterTrace> &traces = f.traces;
    int best = -1;
    for (uint32_t i = 0; i < traces.size(); ++i)
    {
        const RasterTrace &trace = traces[i];
        if (!trace.sampled)
            continue;
        if (best < 0)
        {
            best = static_cast<int>(i);
            continue;
        }
        const RasterTrace &current = traces[static_cast<size_t>(best)];
        if (trace.primitive > current.primitive ||
            (trace.primitive == current.primitive && (trace.y > current.y || (trace.y == current.y && trace.x > current.x))))
            best = static_cast<int>(i);
    }
    uint32_t lastPage = 0u;
    if (best >= 0 && traces[static_cast<size_t>(best)].primitive >= f.clutReadIndex &&
        m_bandCaches[static_cast<size_t>(best)].CachedPage(lastPage))
    {
        // Ending on the seeded stale page means no read switched pages: the serial copy stays as it was.
        if (lastPage == f.staleSeedPage)
            return;
        m_texturePageCache.SetLivePage(lastPage);
    }
}

bool GSCpuBackend::StaleReadsLeadUnlocked(uint32_t page) const
{
    // Serially the stale copy answers reads of its page until the first read of another page. That order is
    // kept when the primitives sampling the page all come first and sample nothing else, and none after the
    // first other-page sampler samples it: bands seeded with the copy then read it exactly where the serial
    // draw does, and everything else in place (an untracked batch writes no page it samples).
    bool leading = true;
    for (const uint64_t span : m_pendingTexSpans)
    {
        const uint32_t first = static_cast<uint32_t>(span) % kVramPageCount;
        const uint32_t count = static_cast<uint32_t>(span >> 32u);
        if (count == 0u)
            continue;
        const bool hasPage = count >= kVramPageCount || ((page + kVramPageCount - first) % kVramPageCount) < count;
        if (leading)
        {
            if (count == 1u && first == page)
                continue;
            if (hasPage)
                return false;
            leading = false;
        }
        else if (hasPage)
            return false;
    }
    return true;
}

// ---- GS thread -------------------------------------------------------------------------------------

namespace
{
    bool g_dozing[2] = {}; // under m_queueMutex: the GS thread waits, but not for long. [1]: the second renderer
    constexpr size_t kDozePrims = 256u;
    thread_local bool t_gpuHeld = false; // FlushNow left primitives for later: the GPU was busy

    // Bounds the backlog: the producer waits rather than queueing several frames of geometry. A game frame in
    // the training yard is ~13k commands; at 2048 the EE stopped for every short GS stall (12-17% of the EE
    // thread in sword practice) although the GS caught up moments later. PS2X_GS_QUEUE overrides it.
    size_t maxQueuedCommands()
    {
        static const size_t value = []()
        {
            const char *env = std::getenv("PS2X_GS_QUEUE");
            return env ? std::max<size_t>(64u, std::strtoull(env, nullptr, 10)) : size_t{12288u};
        }();
        return value;
    }
}

void GSCpuBackend::SetAsync(bool enabled)
{
    if (enabled == m_async)
        return;
    if (enabled)
    {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_queueStop = false;
        }
        {
            const char *gpu = std::getenv("PS2X_GS_GPU");
            m_gpuWanted = gpu && gpu[0] != '\0' ? gpu[0] == '1' : m_gpuDefault;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_gpuWanted && m_vram && !m_gpu)
                GpuCreateUnlocked();
        }
        m_async = true;
        m_gsThread = std::thread([this]() {
            ps2xHostSamplerRegisterThread("gs"); // PS2X_HOST_SAMPLE profiler (Kernel/HostSampler.cpp)
            ps2xHostTuneHotThread();
            RunQueue();
        });
        return;
    }
    WaitForQueue();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queueStop = true;
    }
    m_queueReady.notify_all();
    m_gsThread.join();
    m_async = false;
    {
        // Local memory is the CPU copy alone from here on.
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_gpu)
        {
            ResolveDeferredClut();
            m_gpu->CpuReadAll();
            m_gpu.reset();
        }
    }
}

void GSCpuBackend::SetDisplayRegisters(const GSRegisters *regs)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_displayRegs = regs;
    m_lastQueuedVSync = regs ? regs->vsyncTick.load(std::memory_order_acquire) : 0u;
}

namespace
{
    // PS2X_GS_RECORD state (see ReplayRecording in the header).
    constexpr uint32_t kRecMagic = 0x50525347u; // "GSRP"
    constexpr uint32_t kRecVersion = 1u;
    enum RecKind : uint32_t
    {
        kRecSubmit = 1u,
        kRecLoadClut,
        kRecBeginTransfer,
        kRecUpload,
        kRecTextureFlush,
        kRecClear,
        kRecWriteVram,
        kRecCapture,
        kRecSync = 32u,
        kRecConsume,
        kRecReadVram,
        kRecSnapshotVram,
        kRecTransferSnapshot,
        kRecEnd = 0xFFFFu,
    };
    static_assert(std::is_trivially_copyable_v<GSPrimitiveBatch>);
    static_assert(std::is_trivially_copyable_v<GSContext>);
    static_assert(std::is_trivially_copyable_v<GSTransferCommand>);
    static_assert(std::is_trivially_copyable_v<GSTransferSnapshot>);
    static_assert(std::is_trivially_copyable_v<GSPresentationRequest>);
    static_assert(std::is_trivially_copyable_v<GSMem::TexturePageCache>);

    struct GsRecorder
    {
        std::mutex mutex;
        std::string path;
        FILE *file = nullptr;
        uint64_t startTick = 0;
        uint64_t frames = 300;
        uint64_t endTick = 0;
        uint64_t commands = 0;
        // PS2X_GS_RECORD_TRIGGER=<file>: start at the first vblank (checked every 30) after the file exists.
        std::string trigger;
        uint64_t lastTriggerCheck = UINT64_MAX;
        std::atomic<int> phase{0}; // 0 off, 1 armed, 2 recording, 3 done
    };
    GsRecorder g_gsRecorder;
    const bool g_gsRecorderArmed = []()
    {
        const char *path = std::getenv("PS2X_GS_RECORD");
        if (!path || !path[0])
            return false;
        g_gsRecorder.path = path;
        if (const char *after = std::getenv("PS2X_GS_RECORD_AFTER"))
            g_gsRecorder.startTick = std::strtoull(after, nullptr, 10);
        if (const char *trigger = std::getenv("PS2X_GS_RECORD_TRIGGER"))
            g_gsRecorder.trigger = trigger;
        if (const char *frames = std::getenv("PS2X_GS_RECORD_FRAMES"))
            g_gsRecorder.frames = std::max<uint64_t>(1u, std::strtoull(frames, nullptr, 10));
        g_gsRecorder.phase.store(1, std::memory_order_release);
        return true;
    }();

    // PS2X_GS_RECORD_KEY=<prefix>: every press of the capture key records the next second (60 vblanks).
    std::atomic<bool> g_gsRecordRequested{false};
    uint32_t g_gsRecordCount = 0u; // GS producer thread only

    void recWrite(FILE *file, uint32_t kind, const void *payload, uint32_t size)
    {
        std::fwrite(&kind, sizeof(kind), 1, file);
        std::fwrite(&size, sizeof(size), 1, file);
        if (size != 0u)
            std::fwrite(payload, 1, size, file);
    }

    template <typename T>
    void recPut(FILE *file, const T &value)
    {
        std::fwrite(&value, sizeof(T), 1, file);
    }

    uint64_t fnv1a64(const uint8_t *data, size_t size)
    {
        uint64_t hash = 1469598103934665603ull;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= data[i];
            hash *= 1099511628211ull;
        }
        return hash;
    }
}

uint64_t GSCpuBackend::HashVramSettled()
{
    WaitForQueue();
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Idle);
    GpuCpuReadAll();
    static const bool s_hashPlanes = std::getenv("PS2X_HIRES_HASH") != nullptr;
    if (s_hashPlanes && m_gpu && m_gpu->Scale() > 1u)
        std::fprintf(stderr, "[gs:hires] planes hash %016llx\n", static_cast<unsigned long long>(m_gpu->HashPlanes()));
    return m_vram ? fnv1a64(m_vram, m_vramSize) : 0u;
}

void gsRequestRecording() { g_gsRecordRequested.store(true); } // window thread (capture key)

void GSCpuBackend::RecordCheckpoint()
{
    GsRecorder &r = g_gsRecorder;
    if (g_gsRecordRequested.load(std::memory_order_relaxed) && r.phase.load(std::memory_order_acquire) != 2 &&
        g_gsRecordRequested.exchange(false))
    {
        static const char *const prefix = std::getenv("PS2X_GS_RECORD_KEY");
        if (prefix && g_gsRecordCount < 20u) // about 120 MB each
        {
            std::lock_guard<std::mutex> recLock(r.mutex);
            r.path = std::string(prefix) + "_" + std::to_string(++g_gsRecordCount) + ".gsrp";
            r.frames = 60u;
            r.startTick = 0u;
            r.commands = 0u;
            r.trigger.clear();
            r.phase.store(1, std::memory_order_release);
        }
    }
    const int phase = r.phase.load(std::memory_order_acquire);
    if ((phase != 1 && phase != 2) || !m_displayRegs || !m_vram)
        return;
    const uint64_t tick = m_displayRegs->vsyncTick.load(std::memory_order_acquire);
    if (phase == 2)
    {
        if (tick >= r.endTick)
            FinishRecording();
        return;
    }
    if (tick < r.startTick)
        return;
    if (!r.trigger.empty())
    {
        if (tick % 30u != 0u || tick == r.lastTriggerCheck)
            return;
        r.lastTriggerCheck = tick;
        if (FILE *probe = std::fopen(r.trigger.c_str(), "rb"))
            std::fclose(probe);
        else
            return;
    }
    // Start from a settled backend: everything queued has run and nothing is pending or in flight.
    WaitForQueue();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        FlushPendingUnlocked(FlushReason::Idle);
        ResolveDeferredClut();
    }
    std::lock_guard<std::mutex> recLock(r.mutex);
    r.file = std::fopen(r.path.c_str(), "wb");
    if (!r.file)
    {
        std::fprintf(stderr, "[gs-record] cannot open %s\n", r.path.c_str());
        r.phase.store(3, std::memory_order_release);
        return;
    }
    FILE *f = r.file;
    recPut(f, kRecMagic);
    recPut(f, kRecVersion);
    const uint32_t sizes[8] = {sizeof(GSPrimitiveBatch), sizeof(GSTex0Reg), sizeof(GSTexClutReg), sizeof(GSTransferCommand),
                               sizeof(GSContext), sizeof(GSPresentationRequest), sizeof(GSMem::TexturePageCache), sizeof(GSTransferSnapshot)};
    std::fwrite(sizes, sizeof(sizes), 1, f);
    recPut(f, m_vramSize);
    recPut(f, tick);
    std::fwrite(m_vram, 1, m_vramSize, f);
    recPut(f, m_clut);
    recPut(f, m_clutCbp);
    recPut(f, m_clutGeneration);
    std::fwrite(&m_texturePageCache, sizeof(m_texturePageCache), 1, f);
    recPut(f, m_transfer);
    recPut(f, m_transferState);
    recPut(f, m_uploadCarry);
    recPut(f, m_uploadCarryBytes);
    const uint64_t l2hSize = m_localToHostBuffer.size();
    const uint64_t l2hPos = m_localToHostReadPos;
    recPut(f, l2hSize);
    if (l2hSize != 0u)
        std::fwrite(m_localToHostBuffer.data(), 1, static_cast<size_t>(l2hSize), f);
    recPut(f, l2hPos);
    r.endTick = tick + r.frames;
    r.commands = 0u;
    r.phase.store(2, std::memory_order_release);
    std::fprintf(stderr, "[gs-record] recording %s from vblank %llu for %llu vblanks\n", r.path.c_str(),
                 static_cast<unsigned long long>(tick), static_cast<unsigned long long>(r.frames));
}

void GSCpuBackend::RecordCommandLocked(const Command &command)
{
    GsRecorder &r = g_gsRecorder;
    std::lock_guard<std::mutex> recLock(r.mutex);
    if (r.phase.load(std::memory_order_relaxed) != 2 || !r.file)
        return;
    FILE *f = r.file;
    ++r.commands;
    switch (command.kind)
    {
    case Command::Kind::Submit:
        recWrite(f, kRecSubmit, &command.batch, sizeof(command.batch));
        break;
    case Command::Kind::SubmitMany:
        // Recorded as the single primitives it stands for, so recordings do not depend on the grouping.
        for (size_t at = 0; at < command.data.size(); at += sizeof(GSPrimitiveBatch))
            recWrite(f, kRecSubmit, command.data.data() + at, sizeof(GSPrimitiveBatch));
        r.commands += command.data.size() / sizeof(GSPrimitiveBatch) - 1u;
        break;
    case Command::Kind::LoadClut:
    {
        uint8_t payload[sizeof(GSTex0Reg) + sizeof(GSTexClutReg)];
        std::memcpy(payload, &command.tex0, sizeof(GSTex0Reg));
        std::memcpy(payload + sizeof(GSTex0Reg), &command.texclut, sizeof(GSTexClutReg));
        recWrite(f, kRecLoadClut, payload, sizeof(payload));
        break;
    }
    case Command::Kind::BeginTransfer:
        recWrite(f, kRecBeginTransfer, &command.transfer, sizeof(command.transfer));
        break;
    case Command::Kind::UploadImage:
        recWrite(f, kRecUpload, command.data.data(), static_cast<uint32_t>(command.data.size()));
        break;
    case Command::Kind::TextureFlush:
        recWrite(f, kRecTextureFlush, nullptr, 0u);
        break;
    case Command::Kind::ClearFramebuffer:
    {
        uint8_t payload[sizeof(GSContext) + sizeof(uint32_t)];
        std::memcpy(payload, &command.context, sizeof(GSContext));
        std::memcpy(payload + sizeof(GSContext), &command.args[0], sizeof(uint32_t));
        recWrite(f, kRecClear, payload, sizeof(payload));
        break;
    }
    case Command::Kind::WriteVram:
        recWrite(f, kRecWriteVram, command.args, sizeof(command.args));
        break;
    case Command::Kind::CaptureFrame:
        recWrite(f, kRecCapture, &command.display, sizeof(command.display));
        break;
    }
}

void GSCpuBackend::RecordSync(uint32_t kind, const void *payload, uint32_t size) const
{
    GsRecorder &r = g_gsRecorder;
    if (r.phase.load(std::memory_order_acquire) != 2)
        return;
    std::lock_guard<std::mutex> recLock(r.mutex);
    if (r.phase.load(std::memory_order_relaxed) != 2 || !r.file)
        return;
    ++r.commands;
    recWrite(r.file, kind, payload, size);
}

void GSCpuBackend::FinishRecording()
{
    GsRecorder &r = g_gsRecorder;
    {
        std::lock_guard<std::mutex> recLock(r.mutex);
        if (r.phase.load(std::memory_order_relaxed) != 2)
            return;
        r.phase.store(3, std::memory_order_release);
    }
    const uint64_t hash = HashVramSettled();
    std::lock_guard<std::mutex> recLock(r.mutex);
    const uint64_t trailer[2] = {hash, r.commands};
    recWrite(r.file, kRecEnd, trailer, sizeof(trailer));
    std::fclose(r.file);
    r.file = nullptr;
    std::fprintf(stderr, "[gs-record] wrote %s: %llu commands, vram_hash=%016llx\n", r.path.c_str(),
                 static_cast<unsigned long long>(r.commands), static_cast<unsigned long long>(hash));
}

namespace
{
    bool hiResDisplaySource(const GSPresentationRequest &request, uint32_t &baseBlock, uint32_t &fbw, uint32_t &psm,
                            uint32_t &ox, uint32_t &oy, uint32_t &width, uint32_t &height, uint32_t &sourceFbp);
}

GSCpuBackend::ReplayResult GSCpuBackend::ReplayRecording(const char *path, uint32_t rasterThreads)
{
    ReplayResult result;
    // Streamed: recordings of a few hundred vblanks run to gigabytes.
    std::vector<char> fileBuffer(1u << 22);
    std::ifstream in;
    in.rdbuf()->pubsetbuf(fileBuffer.data(), static_cast<std::streamsize>(fileBuffer.size()));
    in.open(path, std::ios::binary);
    if (!in)
    {
        result.error = "cannot open";
        return result;
    }
    auto take = [&](void *dst, size_t size)
    {
        if (size == 0u)
            return true;
        in.read(static_cast<char *>(dst), static_cast<std::streamsize>(size));
        return static_cast<size_t>(in.gcount()) == size;
    };
    uint32_t magic = 0u, version = 0u, sizes[8] = {}, vramSize = 0u;
    uint64_t startTick = 0u;
    const uint32_t expected[8] = {sizeof(GSPrimitiveBatch), sizeof(GSTex0Reg), sizeof(GSTexClutReg), sizeof(GSTransferCommand),
                                  sizeof(GSContext), sizeof(GSPresentationRequest), sizeof(GSMem::TexturePageCache), sizeof(GSTransferSnapshot)};
    if (!take(&magic, 4) || !take(&version, 4) || magic != kRecMagic || version != kRecVersion || !take(sizes, sizeof(sizes)) ||
        std::memcmp(sizes, expected, sizeof(sizes)) != 0 || !take(&vramSize, 4) || !take(&startTick, 8))
    {
        result.error = "bad header (other build layout?)";
        return result;
    }
    std::vector<uint8_t> vram(vramSize);
    auto backend = std::make_unique<GSCpuBackend>();
    if (rasterThreads != 0u)
        backend->SetRasterThreads(rasterThreads);
    if (!take(vram.data(), vramSize))
    {
        result.error = "truncated vram";
        return result;
    }
    backend->Initialize(vram.data(), vramSize);
    GSCpuBackend &b = *backend;
    uint64_t l2hSize = 0u, l2hPos = 0u;
    bool ok = take(&b.m_clut, sizeof(b.m_clut)) && take(&b.m_clutCbp, sizeof(b.m_clutCbp)) &&
              take(&b.m_clutGeneration, sizeof(b.m_clutGeneration)) &&
              take(&b.m_texturePageCache, sizeof(b.m_texturePageCache)) && take(&b.m_transfer, sizeof(b.m_transfer)) &&
              take(&b.m_transferState, sizeof(b.m_transferState)) && take(&b.m_uploadCarry, sizeof(b.m_uploadCarry)) &&
              take(&b.m_uploadCarryBytes, sizeof(b.m_uploadCarryBytes)) && take(&l2hSize, 8);
    if (ok)
    {
        b.m_localToHostBuffer.resize(static_cast<size_t>(l2hSize));
        ok = take(b.m_localToHostBuffer.data(), static_cast<size_t>(l2hSize)) && take(&l2hPos, 8);
        b.m_localToHostReadPos = static_cast<size_t>(l2hPos);
    }
    if (!ok)
    {
        result.error = "truncated state";
        return result;
    }
    // Palettes expanded under an earlier generation must not be reused for the restored CLUT.
    b.m_clutGeneration = nextClutGeneration();
    b.SetAsync(true);

    std::vector<uint8_t> scratch;
    std::vector<uint8_t> payloadBuffer;
    const auto t0 = std::chrono::steady_clock::now();
    // PS2X_GS_REPLAY_SINGLE=1 queues primitives one at a time; otherwise grouped, as GIF packets are.
    static const bool s_single = [] { const char *e = std::getenv("PS2X_GS_REPLAY_SINGLE"); return e && e[0] == '1'; }();
    auto grouped = s_single ? nullptr : std::make_unique<SubmitScope>();
    bool ended = false;
    while (!ended)
    {
        uint32_t kind = 0u, size = 0u;
        if (!take(&kind, 4) || !take(&size, 4))
        {
            result.error = "truncated stream";
            break;
        }
        payloadBuffer.resize(std::max<size_t>(size, 16u));
        if (!take(payloadBuffer.data(), size))
        {
            result.error = "truncated stream";
            break;
        }
        const uint8_t *payload = payloadBuffer.data();
        ++result.commands;
        Command command;
        bool enqueue = true;
        switch (kind)
        {
        case kRecSubmit:
            command.kind = Command::Kind::Submit;
            std::memcpy(&command.batch, payload, sizeof(command.batch));
            if (!s_single)
            {
                b.Submit(command.batch);
                enqueue = false;
            }
            break;
        case kRecLoadClut:
            command.kind = Command::Kind::LoadClut;
            std::memcpy(&command.tex0, payload, sizeof(GSTex0Reg));
            std::memcpy(&command.texclut, payload + sizeof(GSTex0Reg), sizeof(GSTexClutReg));
            break;
        case kRecBeginTransfer:
            command.kind = Command::Kind::BeginTransfer;
            std::memcpy(&command.transfer, payload, sizeof(command.transfer));
            break;
        case kRecUpload:
            command.kind = Command::Kind::UploadImage;
            command.data.assign(payload, payload + size);
            break;
        case kRecTextureFlush:
            command.kind = Command::Kind::TextureFlush;
            break;
        case kRecClear:
            command.kind = Command::Kind::ClearFramebuffer;
            std::memcpy(&command.context, payload, sizeof(GSContext));
            std::memcpy(&command.args[0], payload + sizeof(GSContext), sizeof(uint32_t));
            break;
        case kRecWriteVram:
            command.kind = Command::Kind::WriteVram;
            std::memcpy(command.args, payload, sizeof(command.args));
            break;
        case kRecCapture:
            command.kind = Command::Kind::CaptureFrame;
            std::memcpy(&command.display, payload, sizeof(command.display));
            ++result.frames;
            break;
        case kRecSync:
            enqueue = false;
            b.Sync(static_cast<GSSyncReason>(payload[0]));
            break;
        case kRecConsume:
        {
            enqueue = false;
            uint32_t maxBytes = 0u;
            std::memcpy(&maxBytes, payload, 4);
            scratch.resize(maxBytes);
            (void)b.ConsumeLocalToHostBytes(scratch.data(), maxBytes);
            break;
        }
        case kRecReadVram:
        {
            enqueue = false;
            uint32_t a[5] = {};
            std::memcpy(a, payload, sizeof(a));
            (void)b.ReadVram(a[0], a[1], a[2], a[3], a[4]);
            break;
        }
        case kRecSnapshotVram:
            enqueue = false;
            b.SnapshotVram(scratch);
            break;
        case kRecTransferSnapshot:
            enqueue = false;
            (void)b.GetTransferSnapshot();
            break;
        case kRecEnd:
            enqueue = false;
            ended = true;
            --result.commands;
            std::memcpy(&result.recordedHash, payload, 8);
            break;
        default:
            enqueue = false;
            result.error = "unknown record kind";
            ended = true;
            break;
        }
        const bool wasCapture = enqueue && kind == kRecCapture;
        const GSPresentationRequest shownDisplay = command.display;
        if (enqueue)
            b.Enqueue(std::move(command));
        // PS2X_GS_REPLAY_DUMP=<prefix> with PS2X_GS_REPLAY_DUMP_EVERY=N: the displayed buffer of every Nth
        // vblank as <prefix>_<n>.ppm, at the internal resolution (PS2X_HIRES_SCALE), else as in GS memory.
        static const char *const s_dump = std::getenv("PS2X_GS_REPLAY_DUMP");
        static const int s_dumpEvery = [] { const char *e = std::getenv("PS2X_GS_REPLAY_DUMP_EVERY"); return e ? std::max(1, std::atoi(e)) : 30; }();
        if (s_dump && wasCapture && result.frames % static_cast<uint64_t>(s_dumpEvery) == 0u)
        {
            b.SnapshotVram(scratch); // waits for everything queued
            std::lock_guard<std::mutex> lock(b.m_mutex);
            uint32_t bp = 0u, bw = 0u, psm = 0u, ox = 0u, oy = 0u, w = 0u, h = 0u, src = 0u;
            std::vector<uint8_t> pixels;
            if (std::getenv("PS2X_GS_REPLAY_DUMP_NATIVE")) // the PS2's own pixels, from GS memory
            {
                std::vector<uint8_t> memory = scratch;
                static GSCpuBackend native;
                native.Initialize(memory.data(), static_cast<uint32_t>(memory.size()));
                const PresentationFrame shown = native.PresentFromLocalMemory(shownDisplay);
                std::ofstream out(std::string(s_dump) + "_native_" + std::to_string(result.frames) + ".ppm", std::ios::binary);
                out << "P6\n" << shown.width << " " << shown.height << "\n255\n";
                for (uint32_t y = 0; y < shown.height; ++y)
                    for (uint32_t x = 0; x < shown.width; ++x)
                        out.write(reinterpret_cast<const char *>(shown.pixels.data()) + (static_cast<size_t>(y) * kHostFrameWidth + x) * 4u, 3);
            }
            if (b.m_gpu && b.m_gpu->Scale() > 1u && hiResDisplaySource(shownDisplay, bp, bw, psm, ox, oy, w, h, src) &&
                b.m_gpu->Resolve(psm, bp, bw, ox, oy, w, h, pixels))
            {
                const uint32_t S = b.m_gpu->Scale();
                std::ofstream out(std::string(s_dump) + "_" + std::to_string(result.frames) + ".ppm", std::ios::binary);
                out << "P6\n" << w * S << " " << h * S << "\n255\n";
                std::vector<char> rgb(static_cast<size_t>(w) * S * h * S * 3u);
                for (size_t i = 0; i < rgb.size() / 3u && i * 4u + 2u < pixels.size(); ++i)
                    for (size_t c = 0; c < 3u; ++c)
                        rgb[i * 3u + c] = static_cast<char>(pixels[i * 4u + c]);
                out.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
            }
        }
    }
    grouped.reset();
    result.vramHash = b.HashVramSettled();
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    b.SetAsync(false);
    result.ok = result.error.empty();
    return result;
}

namespace
{
    struct StagedSubmits
    {
        uint32_t depth = 0u;
        GSCpuBackend *owner = nullptr;
        std::vector<GSPrimitiveBatch> prims;
    };
    thread_local StagedSubmits t_stagedSubmits;

    // Payload memory of commands already carried out, for the next ones: there are thousands a second.
    struct PayloadPool
    {
        static constexpr size_t kMaxEach = 256u << 10, kMaxBytes = 8u << 20, kMaxCount = 1024u;
        std::mutex mutex;
        std::vector<std::vector<uint8_t>> spare;
        size_t bytes = 0u;
        std::vector<uint8_t> take(size_t size)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (size > kMaxEach || spare.empty())
                return {};
            std::vector<uint8_t> v = std::move(spare.back());
            spare.pop_back();
            bytes -= v.capacity();
            return v;
        }
        template <typename Commands>
        void give(Commands &commands)
        {
            std::unique_lock<std::mutex> lock(mutex, std::defer_lock);
            for (auto &command : commands)
            {
                const size_t size = command.data.capacity();
                if (size == 0u || size > kMaxEach)
                    continue;
                if (!lock.owns_lock())
                    lock.lock();
                if (bytes + size > kMaxBytes || spare.size() >= kMaxCount)
                    break;
                bytes += size;
                spare.push_back(std::move(command.data));
            }
        }
    };
    PayloadPool g_payloads;
}

GSCpuBackend::SubmitScope::SubmitScope()
{
    ++t_stagedSubmits.depth;
}

GSCpuBackend::SubmitScope::~SubmitScope()
{
    if (--t_stagedSubmits.depth == 0u && !t_stagedSubmits.prims.empty())
        t_stagedSubmits.owner->FlushStagedSubmits();
}

void GSCpuBackend::FlushStagedSubmits()
{
    std::vector<GSPrimitiveBatch> &prims = t_stagedSubmits.prims;
    if (prims.empty() || t_stagedSubmits.owner != this)
        return;
    Command command;
    if (prims.size() == 1u)
    {
        command.kind = Command::Kind::Submit;
        command.batch = prims.front();
    }
    else
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(prims.data());
        command.kind = Command::Kind::SubmitMany;
        command.data = g_payloads.take(prims.size() * sizeof(GSPrimitiveBatch));
        command.data.assign(bytes, bytes + prims.size() * sizeof(GSPrimitiveBatch));
    }
    prims.clear(); // before Enqueue, which flushes what is staged
    Enqueue(std::move(command));
}

void GSCpuBackend::Enqueue(Command &&command)
{
    FlushStagedSubmits();
    // Other payloads (texture uploads) count one command per 2 KB, so the backlog also has a limit in bytes: about
    // 24 MB with the default queue. Without it, loading could queue any amount while the GS thread was busy.
    const size_t extraPrims = command.kind == Command::Kind::SubmitMany ? command.data.size() / sizeof(GSPrimitiveBatch) - 1u : command.data.size() / 2048u;
    const size_t dataBytes = command.data.size();
    if (g_gsRecorder.phase.load(std::memory_order_relaxed) != 0 || g_gsRecordRequested.load(std::memory_order_relaxed))
        RecordCheckpoint();
    const bool recording = g_gsRecorder.phase.load(std::memory_order_acquire) == 2;
    bool wake = true;
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        if (m_queue.size() + m_queueExtraPrims >= maxQueuedCommands())
        {
            m_queueReady.notify_one(); // it may be dozing
            m_queueProgress.wait(lock, [this]() { return m_queue.size() + m_queueExtraPrims < maxQueuedCommands(); });
        }
        bool vblank = command.kind == Command::Kind::CaptureFrame;
        // Nothing was queued since the vblank, so this stream position is the vblank itself.
        if (m_displayRegs)
        {
            const uint64_t tick = m_displayRegs->vsyncTick.load(std::memory_order_acquire);
            if (tick != m_lastQueuedVSync)
            {
                m_lastQueuedVSync = tick;
                Command capture{};
                capture.kind = Command::Kind::CaptureFrame;
                capture.display.pmode = m_displayRegs->pmode;
                capture.display.smode2 = m_displayRegs->smode2;
                capture.display.dispfb1 = m_displayRegs->dispfb1;
                capture.display.display1 = m_displayRegs->display1;
                capture.display.dispfb2 = m_displayRegs->dispfb2;
                capture.display.display2 = m_displayRegs->display2;
                capture.display.bgcolor = m_displayRegs->bgcolor;
                capture.display.vsyncTick = tick;
                if (recording)
                    RecordCommandLocked(capture);
                m_queue.push_back(std::move(capture));
                ++m_queueSubmitted;
                vblank = true;
            }
        }
        if (recording)
            RecordCommandLocked(command);
        m_queue.push_back(std::move(command));
        m_queueExtraPrims += extraPrims;
        // Payload bytes since the GS thread last took the queue (the queue got shorter); one producer thread per renderer.
        thread_local uint64_t s_dataBytes = 0u;
        thread_local size_t s_lastSize = 0u;
        s_dataBytes = m_queue.size() <= s_lastSize ? dataBytes : s_dataBytes + dataBytes;
        s_lastSize = m_queue.size();
        mokpc::memPeak(mokpc::g_mem.gsDataMax, s_dataBytes);
        mokpc::memPeak(mokpc::g_mem.gsQueueMax, static_cast<uint32_t>(m_queue.size()));
        ++m_queueSubmitted;
        // A dozing GS thread looks at the queue within a millisecond: only a vblank, or enough work to start on, wakes it.
        // Waking it cost this thread more than everything else a packet needed.
        wake = vblank || !g_dozing[m_secondary ? 1 : 0] || m_queue.size() + m_queueExtraPrims >= kDozePrims;
    }
    if (wake)
        m_queueReady.notify_one();
}

void GSCpuBackend::WaitForQueue() const
{
    if (!m_async)
        return;
    const_cast<GSCpuBackend *>(this)->FlushStagedSubmits();
    std::unique_lock<std::mutex> lock(m_queueMutex);
    const uint64_t target = m_queueSubmitted;
    m_queueReady.notify_one(); // it may be dozing
    m_queueProgress.wait(lock, [this, target]() { return m_queueCompleted.load(std::memory_order_acquire) >= target; });
}

void GSCpuBackend::RunQueue()
{
    ThreadNaming::SetCurrentThreadName("GSThread");
    // Kept across rounds and swapped with m_queue, so neither side allocates per command once both have grown.
    std::vector<Command> work;
    uint32_t longDozes = 0u;
    for (;;)
    {
        g_payloads.give(work);
        work.clear();
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            GSStatTimer idleTimer(kTimeIdle);
            const auto ready = [this]() { return m_queueStop || !m_queue.empty(); };
            // Between packets it dozes: for a millisecond small commands do not wake it (Enqueue), then it looks by itself.
            // Primitives the GPU was too busy for are looked at again until they are drawn. After that it sleeps.
            bool &dozing = g_dozing[m_secondary ? 1 : 0];
            dozing = longDozes < 8u;
            const auto dozed = std::chrono::steady_clock::now();
            const bool more = m_queueReady.wait_for(lock, std::chrono::milliseconds(1), ready);
            dozing = false;
            if (!more && std::chrono::steady_clock::now() - dozed > std::chrono::milliseconds(8))
                ++longDozes; // Windows' timer ticks every 15.6 ms here: too coarse, so every command wakes this thread again
            if (!more && t_gpuHeld)
            {
                lock.unlock();
                FlushNow();
                continue;
            }
            m_queueReady.wait(lock, ready);
            if (m_queue.empty())
                return;
            work.swap(m_queue);
            m_queueExtraPrims = 0u;
        }
        m_queueProgress.notify_all();
        for (Command &command : work)
        {
            // High frame rates: the game's stream, a vblank before its capture and everything else once it is drawn.
            const bool tap = m_displayRegs && mokhfps::tapping();
            const bool capture = command.kind == Command::Kind::CaptureFrame;
            try
            {
                if (tap && capture)
                    TapHighFps(command);
                Execute(command);
                if (tap && !capture)
                    TapHighFps(command);
            }
            catch (const std::exception &error)
            {
                // Nothing on this thread may unwind past the queue, or readers would wait forever.
                std::cerr << "[GS] command " << static_cast<int>(command.kind) << " failed on the GS thread: " << error.what() << std::endl;
            }
            // Readers wait on completed commands, so batches still queued would hold them up needlessly. They are
            // woken below, after the queue lock is taken once more (see m_queueCompleted).
            m_queueCompleted.fetch_add(1u, std::memory_order_release);
        }
        bool idle = false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            idle = m_queue.empty();
        }
        m_queueProgress.notify_all();
        // Nothing else to do: rasterize what is batched now instead of when someone next reads. A batch
        // still too small for the workers first waits briefly for more commands: the EE usually sends the
        // rest of the scene within microseconds, and drawing every fragment (2700 idle flushes/s in the
        // training yard) split batches that would otherwise have gone to the workers whole.
        if (idle)
        {
            bool small = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                small = !m_pending.empty() && m_pendingPixels < kMinParallelPixels;
            }
            bool moreWork = false;
            if (small)
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                moreWork = m_queueReady.wait_for(lock, std::chrono::microseconds(500),
                                                 [this]() { return m_queueStop || !m_queue.empty(); });
            }
            if (!moreWork)
                FlushNow();
        }
        if (gsStatsEnabled())
        {
            printGsStatsIfDue();
            static auto gpuLast = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            const double seconds = std::chrono::duration<double>(now - gpuLast).count();
            if (seconds >= 5.0)
            {
                gpuLast = now;
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_gpu)
                {
                    m_gpu->PrintStats(1.0 / seconds);
                    std::fprintf(stderr, "[gs:gpu] cpu-drawn prims/s line=%.1f feedback=%.1f format=%.1f overlap=%.1f\n",
                                 m_gpuCpuPrims[0] / seconds, m_gpuCpuPrims[1] / seconds, m_gpuCpuPrims[2] / seconds,
                                 m_gpuCpuPrims[3] / seconds);
                    uint64_t why[5];
                    for (int i = 0; i < 5; ++i)
                        why[i] = g_cpuWriteWhy[i].exchange(0u);
                    const uint64_t cr0 = g_captureReads[0].exchange(0u), cr1 = g_captureReads[1].exchange(0u);
                    std::fprintf(stderr, "[gs:gpu] frame captures/s reading back: displayed buffer only %.1f, everything %.1f\n", cr0 / seconds, cr1 / seconds);
                    std::fprintf(stderr, "[gs:gpu] native-copy writes/s: cpu prim box %.1f, cpu prim whole target %.1f, EE upload %.1f, GS copy %.1f, other %.1f\n",
                                 why[0] / seconds, why[1] / seconds, why[2] / seconds, why[3] / seconds, why[4] / seconds);
                    for (uint64_t &count : m_gpuCpuPrims)
                        count = 0u;
                }
            }
        }
    }
}

void GSCpuBackend::Execute(Command &command)
{
    uint32_t category = kTimeOther;
    switch (command.kind)
    {
    case Command::Kind::Submit:
    case Command::Kind::SubmitMany:
        category = kTimeSubmitOther;
        break;
    case Command::Kind::LoadClut:
        category = kTimeClut;
        break;
    case Command::Kind::BeginTransfer:
        category = kTimeTransfer;
        break;
    case Command::Kind::UploadImage:
        category = kTimeUpload;
        break;
    case Command::Kind::CaptureFrame:
        category = kTimeCapture;
        break;
    case Command::Kind::ClearFramebuffer:
        category = kTimeClear;
        break;
    default:
        break;
    }
    GSStatTimer timer(category);
    switch (command.kind)
    {
    case Command::Kind::Submit:
        SubmitNow(command.batch);
        break;
    case Command::Kind::SubmitMany:
    {
        // The bytes are GSPrimitiveBatch copies in a heap block, so they can be used where they are.
        static_assert(alignof(GSPrimitiveBatch) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
        const auto *batches = reinterpret_cast<const GSPrimitiveBatch *>(command.data.data());
        const size_t count = command.data.size() / sizeof(GSPrimitiveBatch);
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_gpu && m_vram)
        {
            const bool stats = gsStatsEnabled();
            for (size_t i = 0; i < count; ++i)
            {
                if (batches[i].vertexCount == 0u)
                    continue;
                if (stats)
                {
                    gsStats().prims[batches[i].state.prim.type & 7u].fetch_add(1u, std::memory_order_relaxed);
                    if (batches[i].state.prim.tme)
                        gsStats().texturedPrims.fetch_add(1u, std::memory_order_relaxed);
                }
                GpuSubmitUnlocked(batches[i]);
            }
            break;
        }
        lock.unlock();
        for (size_t i = 0; i < count; ++i)
            SubmitNow(batches[i]);
    }
        break;
    case Command::Kind::LoadClut:
        LoadClutNow(command.tex0, command.texclut);
        break;
    case Command::Kind::BeginTransfer:
        BeginTransferNow(command.transfer);
        break;
    case Command::Kind::UploadImage:
        UploadImageNow(command.data.data(), static_cast<uint32_t>(command.data.size()));
        break;
    case Command::Kind::TextureFlush:
        TextureFlushNow();
        break;
    case Command::Kind::ClearFramebuffer:
        (void)ClearFramebufferNow(command.context, command.args[0]);
        break;
    case Command::Kind::WriteVram:
        WriteVramNow(command.args[0], command.args[1], command.args[2], command.args[3], command.args[4], command.args[5]);
        break;
    case Command::Kind::CaptureFrame:
        CaptureFrameNow(command.display);
        break;
    }
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    WaitForQueue();
    InitializeNow(vram, vramSize);
}

void GSCpuBackend::Reset()
{
    WaitForQueue();
    ResetNow();
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (!m_async)
    {
        SubmitNow(batch);
        return;
    }
    if (batch.vertexCount == 0u)
        return;
    if (t_stagedSubmits.depth != 0u)
    {
        if (t_stagedSubmits.owner != this && !t_stagedSubmits.prims.empty())
            t_stagedSubmits.owner->FlushStagedSubmits();
        t_stagedSubmits.owner = this;
        t_stagedSubmits.prims.push_back(batch);
        if (t_stagedSubmits.prims.size() >= kMaxStagedSubmits)
            FlushStagedSubmits();
        return;
    }
    Command command;
    command.kind = Command::Kind::Submit;
    command.batch = batch;
    Enqueue(std::move(command));
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!m_async)
    {
        LoadClutNow(tex0, texclut);
        return;
    }
    Command command;
    command.kind = Command::Kind::LoadClut;
    command.tex0 = tex0;
    command.texclut = texclut;
    Enqueue(std::move(command));
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &transfer)
{
    if (!m_async)
    {
        BeginTransferNow(transfer);
        return;
    }
    Command command;
    command.kind = Command::Kind::BeginTransfer;
    command.transfer = transfer;
    Enqueue(std::move(command));
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!m_async)
    {
        UploadImageNow(data, sizeBytes);
        return;
    }
    if (!data || sizeBytes == 0u)
        return;
    Command command;
    command.kind = Command::Kind::UploadImage;
    command.data = g_payloads.take(sizeBytes);
    command.data.assign(data, data + sizeBytes);
    Enqueue(std::move(command));
}

void GSCpuBackend::Flush()
{
    // Queued commands are already on their way and the GS thread rasterizes batches when it runs dry;
    // waiting is left to Sync and to the readers.
    if (!m_async)
        FlushNow();
}

void GSCpuBackend::TextureFlush()
{
    if (!m_async)
    {
        TextureFlushNow();
        return;
    }
    Command command;
    command.kind = Command::Kind::TextureFlush;
    Enqueue(std::move(command));
}

void GSCpuBackend::Sync(GSSyncReason reason)
{
    // Presentation shows whatever has been drawn; holding the host thread until the guest's backlog
    // drains would only stall the window.
    if (m_async && reason == GSSyncReason::Presentation)
        return;
    const uint8_t reasonByte = static_cast<uint8_t>(reason);
    RecordSync(kRecSync, &reasonByte, 1u);
    WaitForQueue();
    SyncNow(reason);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    if (!m_async)
        return ClearFramebufferNow(context, rgba);
    // The result depends only on the target format, so the clear itself can run later.
    const uint8_t psm = context.frame.psm;
    const bool clears = m_vram && context.frame.fbw != 0u &&
                        (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S);
    Command command;
    command.kind = Command::Kind::ClearFramebuffer;
    command.context = context;
    command.args[0] = rgba;
    Enqueue(std::move(command));
    return clears;
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    RecordSync(kRecConsume, &maxBytes, 4u);
    WaitForQueue();
    return ConsumeLocalToHostBytesNow(dst, maxBytes);
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    const uint32_t args[5] = {psm, base, bw, x, y};
    RecordSync(kRecReadVram, args, sizeof(args));
    WaitForQueue();
    return ReadVramNow(psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_async)
    {
        WriteVramNow(psm, base, bw, x, y, value);
        return;
    }
    Command command;
    command.kind = Command::Kind::WriteVram;
    command.args[0] = psm;
    command.args[1] = base;
    command.args[2] = bw;
    command.args[3] = x;
    command.args[4] = y;
    command.args[5] = value;
    Enqueue(std::move(command));
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    RecordSync(kRecSnapshotVram, nullptr, 0u);
    WaitForQueue();
    SnapshotVramNow(out);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    RecordSync(kRecTransferSnapshot, nullptr, 0u);
    WaitForQueue();
    return GetTransferSnapshotNow();
}

void GSCpuBackend::InitializeNow(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    // A new VRAM binding makes queued primitives meaningless; nothing may still refer to the old memory.
    WaitInFlightUnlocked();
    ClearPendingUnlocked();
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
    m_gpu.reset();
    if (m_gpuWanted && m_vram)
        GpuCreateUnlocked();
}

void GSCpuBackend::ResetNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Other);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    if (g_deferredCluts[m_secondary ? 1 : 0].owner == this)
        g_deferredCluts[m_secondary ? 1 : 0].owner = nullptr;
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_clutGeneration = nextClutGeneration();
    m_texturePageCache.Invalidate();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    m_uploadCarryBytes = 0u;
}

void GSCpuBackend::SubmitNow(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    if (gsStatsEnabled())
    {
        gsStats().prims[batch.state.prim.type & 7u].fetch_add(1u, std::memory_order_relaxed);
        if (batch.state.prim.tme)
            gsStats().texturedPrims.fetch_add(1u, std::memory_order_relaxed);
    }
    if (m_gpu)
        GpuSubmitUnlocked(batch);
    else if (RasterParticipants() > 1u)
        QueuePrimitive(batch);
    else
        DrawPrimitive(batch);
}

void GSCpuBackend::LoadClutNow(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // The load reads VRAM through the texture cache, which a batch in flight still draws and settles.
    WaitInFlightUnlocked();
    if (!m_pending.empty())
    {
        // Queued primitives captured their palettes, so the load can run now unless it reads memory they
        // will draw, or a stale cached page would make it read differently than after drawing them.
        const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
        const uint32_t maxX = tex0.csm == 0u ? 15u : (static_cast<uint32_t>(texclut.cou) << 4u) + 255u;
        const uint32_t maxY = tex0.csm == 0u ? 15u : texclut.cov;
        if (anyPage(m_pendingWritePages, pageSpan(tex0.cbp, sourceWidth, tex0.cpsm, 0u, 0u, maxX, maxY)) ||
            !m_texturePageCache.MatchesVram(m_vram))
            FlushPendingUnlocked(FlushReason::Clut);
    }
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    // LoadClutUnlocked reads VRAM (moving the texture page cache) only for 16- and 32-bit palettes. A tracked
    // batch accounts for that read when it is drawn by bands (in parallel, or as one band on this thread when
    // small), which it will be while the cache stays a faithful copy; otherwise it is drawn before the load.
    // Drawing small tracked batches before every load ended them after about 4 primitives in 3D scenes.
    const bool readsVram = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S || tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (readsVram && m_pendingTracked && !m_texturePageCache.MatchesVram(m_vram))
        FlushPendingUnlocked(FlushReason::Clut);
    // An untracked batch cannot turn tracked after this load (it would not have been flushed above), and the
    // next primitive sampling what the batch draws would then split it. Where the load would not have flushed
    // a tracked batch either, make it tracked now: the batch is drawn the same way, with the load accounted for.
    else if (!g_strictTracking && readsVram && !m_pending.empty() && !m_pendingTracked && m_pendingTrackable && m_pendingClutReadIndex == 0u &&
             m_texturePageCache.MatchesVram(m_vram))
        m_pendingTracked = true;
    if (m_gpu && readsVram)
    {
        const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
        const uint32_t maxX = tex0.csm == 0u ? 15u : (static_cast<uint32_t>(texclut.cou) << 4u) + 255u;
        const uint32_t maxY = tex0.csm == 0u ? 15u : texclut.cov;
        const ReadbackTag readbackTag(*m_gpu, 1u, tex0.cbp, tex0.cpsm, maxX + 1u, maxY + 1u);
        // A palette the GPU drew: copy it now, and wait for the copy only if something uses it. The game loads
        // one from the frame buffer's first page for textures without a palette, hundreds of times a second.
        // PS2X_GS_CLUT_WAIT=1 waits every time, as before.
        static const bool s_clutWait = [] { const char *e = std::getenv("PS2X_GS_CLUT_WAIT"); return e && e[0] == '1'; }();
        const uint32_t entries = clutEntryMask(tex0);
        // The new palette replaces these entries of the waiting ones; what is left of them keeps waiting. Finishing
        // them here waited for the GPU up to 60 times a second in fights, for entries nothing used.
        if (g_deferredCluts[m_secondary ? 1 : 0].owner != this)
            g_deferredCluts[m_secondary ? 1 : 0].count = 0u;
        g_deferredCluts[m_secondary ? 1 : 0].owner = this;
        uint32_t kept = 0u, busy = 0u;
        for (uint32_t i = 0; i < g_deferredCluts[m_secondary ? 1 : 0].count; ++i)
        {
            DeferredClut waiting = g_deferredCluts[m_secondary ? 1 : 0].list[i];
            waiting.entries &= ~entries;
            if (waiting.entries == 0u)
                continue;
            busy |= 1u << waiting.slot;
            g_deferredCluts[m_secondary ? 1 : 0].list[kept++] = waiting;
        }
        g_deferredCluts[m_secondary ? 1 : 0].count = kept;
        if (kept == g_deferredCluts[m_secondary ? 1 : 0].list.size())
        {
            ResolveDeferredClut();
            busy = 0u;
        }
        // A CSM1 palette is at most 4 blocks in a row. pageSpan takes a whole extra page for a base inside a page,
        // which made palettes wait for whatever the GPU had drawn on the page after theirs.
        PageSpan span = pageSpan(tex0.cbp, sourceWidth, tex0.cpsm, 0u, 0u, maxX, maxY);
        if (tex0.csm == 0u)
        {
            span.first = (tex0.cbp / 32u) % kVramPageCount;
            span.count = (tex0.cbp % 32u) + 3u >= 32u ? 2u : 1u;
        }
        uint32_t slot = 0u;
        if (!s_clutWait && m_vramSize == 512u * 8192u && m_gpu->DeferRead(span.first, span.count, busy, slot))
        {
            g_deferredCluts[m_secondary ? 1 : 0].list[g_deferredCluts[m_secondary ? 1 : 0].count++] = {tex0, texclut, entries, slot};
            return;
        }
        if (tex0.csm == 0u)
            m_gpu->CpuRead(span.first, span.count);
        else
            GpuCpuRead(tex0.cbp, sourceWidth, tex0.cpsm, 0u, 0u, maxX, maxY);
        m_texturePageCache.Invalidate();
    }
    LoadClutUnlocked(tex0, texclut);
    if (readsVram)
        m_pendingClutReadIndex = m_pending.size();
}

void GSCpuBackend::ResolveDeferredClut(uint32_t entries)
{
    if (g_deferredCluts[m_secondary ? 1 : 0].owner != this)
        return;
    static thread_local std::vector<uint8_t> image(512u * 8192u);
    uint32_t kept = 0u;
    for (uint32_t i = 0; i < g_deferredCluts[m_secondary ? 1 : 0].count; ++i)
    {
        const DeferredClut waiting = g_deferredCluts[m_secondary ? 1 : 0].list[i];
        if ((waiting.entries & entries) == 0u)
        {
            g_deferredCluts[m_secondary ? 1 : 0].list[kept++] = waiting;
            continue;
        }
        if (!m_gpu)
            continue;
        const ReadbackTag readbackTag(*m_gpu, 1u, waiting.tex0.cbp, waiting.tex0.cpsm, 16u, 16u);
        if (!m_gpu->TakeDeferred(waiting.slot, image.data()))
            continue;
        const auto before = m_clut;
        uint8_t *const vram = m_vram;
        m_vram = image.data();
        m_texturePageCache.Invalidate();
        LoadClutUnlocked(waiting.tex0, waiting.texclut);
        m_vram = vram;
        m_texturePageCache.Invalidate();
        // Entries loaded since then stay as they are.
        for (uint32_t group = 0; group < 32u; ++group)
            if ((waiting.entries & (1u << group)) == 0u)
                std::copy_n(before.begin() + group * 16u, 16u, m_clut.begin() + group * 16u);
        if (waiting.entries != 0xFFFFFFFFu)
            m_clutGeneration = nextClutGeneration(); // a mixture: not what LoadClutUnlocked gave its number to
    }
    g_deferredCluts[m_secondary ? 1 : 0].count = kept;
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    // The game loads the same palettes over and over: only a load that changes an entry starts a new generation,
    // so what was expanded from the palette stays good.
    bool changed = false;
    const auto store = [&](uint32_t at, uint16_t value) {
        changed |= m_clut[at] != value;
        m_clut[at] = value;
    };
    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    if (m_gpu && m_vram && tex0.csm == 0u && thirtyTwoBit)
    {
        // The usual palette, 32-bit colours in a 16x16 block: the loop below, looking the page up only when it changes.
        const uint32_t mask = tex0.cpsm == GS_PSM_CT24 ? 0x00FFFFFFu : 0xFFFFFFFFu;
        constexpr uint32_t kPageMask = GSMem::TexturePageCache::kPageSize - 1u;
        const uint8_t *page = nullptr;
        uint32_t pageBase = UINT32_MAX;
        if (tex0.cbp % 32u <= 28u && firstEntry < entryCount)
        {
            // All of it inside one page: the entries' places relative to the palette's base are always the same.
            static const std::array<uint16_t, 256> s_places = []() {
                std::array<uint16_t, 256> places{};
                for (uint32_t entry = 0u; entry < 256u; ++entry)
                {
                    const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
                    places[entry] = static_cast<uint16_t>(GSMem::TargetOffset<GSMem::C32>(0u, 1u, sourceIndex & 0x0Fu, sourceIndex >> 4u));
                }
                return places;
            }();
            const uint32_t base = GSMem::TargetOffset<GSMem::C32>(tex0.cbp, 1u, 0u, 0u);
            const uint8_t *const palette = m_texturePageCache.Resolve(m_vram, base & ~kPageMask) + (base & kPageMask);
            const uint32_t shift = loadCsm1Suffix ? 0u : destinationBase;
            // A palette that fills the whole buffer, as it was loaded before: its 1 KB is compared in one go. A generation stands for
            // one content of the buffer wherever it is met, so it can be given again.
            struct Known
            {
                std::array<uint8_t, 1024> source;
                std::array<uint16_t, 512> clut;
                uint64_t generation = 0u;
                uint32_t mask = 0u;
            };
            static thread_local std::vector<Known> s_known(64u);
            const bool whole = firstEntry == 0u && entryCount == 256u;
            Known &known = s_known[(tex0.cbp >> 2 ^ tex0.cbp >> 8) & 63u];
            if (whole && known.generation != 0u && known.mask == mask && std::memcmp(known.source.data(), palette, 1024u) == 0)
            {
                if (m_clutGeneration != known.generation)
                {
                    m_clut = known.clut;
                    m_clutGeneration = known.generation;
                }
                return;
            }
            uint32_t different = 0u;
            for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
            {
                uint32_t raw = 0u;
                std::memcpy(&raw, palette + s_places[entry], sizeof(raw));
                raw &= mask;
                uint16_t *const to = m_clut.data() + ((shift + entry) & 0xFFu);
                different |= raw ^ (static_cast<uint32_t>(to[0]) | (static_cast<uint32_t>(to[256]) << 16u));
                to[0] = static_cast<uint16_t>(raw);
                to[256] = static_cast<uint16_t>(raw >> 16u);
            }
            if (different != 0u)
                m_clutGeneration = nextClutGeneration();
            if (whole)
            {
                std::memcpy(known.source.data(), palette, 1024u);
                known.clut = m_clut;
                known.generation = m_clutGeneration;
                known.mask = mask;
            }
            return;
        }
        for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            const uint32_t at = GSMem::TargetOffset<GSMem::C32>(tex0.cbp, 1u, sourceIndex & 0x0Fu, sourceIndex >> 4u);
            if ((at & ~kPageMask) != pageBase)
            {
                pageBase = at & ~kPageMask;
                page = m_texturePageCache.Resolve(m_vram, pageBase);
            }
            uint32_t raw = 0u;
            std::memcpy(&raw, page + (at & kPageMask), sizeof(raw));
            raw &= mask;
            const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & 0x0FFu;
            store(destination, static_cast<uint16_t>(raw & 0xFFFFu));
            store(destination + 256u, static_cast<uint16_t>(raw >> 16u));
        }
        if (changed)
            m_clutGeneration = nextClutGeneration();
        return;
    }

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            store(destination, static_cast<uint16_t>(raw));
        }
        else
        {
            store(destination, static_cast<uint16_t>(raw & 0xFFFFu));
            store(destination + 256u, static_cast<uint16_t>(raw >> 16u));
        }
    }
    if (changed)
        m_clutGeneration = nextClutGeneration();
}

void GSCpuBackend::FlushNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Idle);
    // Start the GPU on what is queued once there is enough of it; captures and readbacks draw the rest.
    t_gpuHeld = m_gpu && m_gpu->PendingPrimitives() >= 256u && !gsvk::DrawIfGpuIdle(*m_gpu);
}

void GSCpuBackend::TextureFlushNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::TextureFlush);
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::SyncNow(GSSyncReason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Readback);
    if (m_gpu)
        m_gpu->Flush();
}

uint32_t GSCpuBackend::ReadVramNow(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Readback);
    const_cast<GSCpuBackend *>(this)->GpuCpuRead(base, bw, psm, x, y, x, y);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVramNow(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Readback);
    g_nativeWhy = 4u;
    GpuCpuWrite(base, bw, psm, x, y, x, y);
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    uint32_t livePage = 0u;
    if (m_texturePageCache.LivePage(livePage) &&
        spanHasPage(pageSpan(base, bw, psm, x, y, x, y), livePage / GSMem::TexturePageCache::kPageSize))
        m_texturePageCache.Snapshot(m_vram);
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVramNow(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Readback);
    const_cast<GSCpuBackend *>(this)->GpuCpuReadAll();
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

namespace
{
    // ---- Higher internal resolution (gs_hires.h) ----
    // PS2X_HIRES_SCALE / PS2X_HIRES_ANISO: start-up values (GS replays and tests have no settings page).
    uint32_t hiEnvValue(const char *name, uint32_t fallback, uint32_t hi)
    {
        const char *v = std::getenv(name);
        return v && v[0] ? std::clamp<uint32_t>(static_cast<uint32_t>(std::atoi(v)), 1u, hi) : fallback;
    }
    std::atomic<uint32_t> g_hiWanted{hiEnvValue("PS2X_HIRES_SCALE", 1u, 4u)};
    std::atomic<uint32_t> g_hiAniso{hiEnvValue("PS2X_HIRES_ANISO", 1u, 16u)};
    std::atomic<uint32_t> g_hiActive{1u};
    std::atomic<bool> g_hiAvailable{false};
    std::atomic<bool> g_hiLowEnd{true};
    std::atomic<uint32_t> g_hiHighest{4u};
    std::atomic<bool> g_hiAutoWanted{true}; // the player's setting
    bool hiAutoOn() // PS2X_AUTO_RES, when set, wins
    {
        static const int s_env = [] { const char *e = std::getenv("PS2X_AUTO_RES"); return e && e[0] ? (e[0] != '0' ? 1 : 0) : -1; }();
        return s_env >= 0 ? s_env != 0 : g_hiAutoWanted.load();
    }
    // Automatic resolution (GS thread): the frame rate comes first. When the GPU falls behind, the internal resolution
    // goes down a step (4x, 3x, 2x); it goes back up once the measured work leaves room for it, later each time
    // that turns out too much. PS2X_AUTO_RES=0 keeps the resolution set.
    struct HiAuto
    {
        uint32_t cap = 4u, set = 0u, captures = 0u, bad = 0u, testSteps = 0u;
        mokauto::StepUp up;
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();

        void frame(GSGpuRaster &gpu, uint32_t wanted)
        {
            if (!hiAutoOn()) // the resolution set, at once; switched on again it starts afresh
            {
                mokhfps::setCanLowerResolution(false);
                if (set != 0u)
                    *this = HiAuto{};
                cap = gshires::kMaxScale; // no limit; switched on, it starts at 4x and goes up from there
                return;
            }
            if (wanted != set) // the player chose another resolution
            {
                *this = HiAuto{};
                set = wanted;
                mokhfps::setCanLowerResolution(false);
                (void)gpu.TakeLoad();
                return;
            }
            if (wanted <= 2u || ++captures < 15u)
                return;
            // Half a second by the clock: captures follow the game's own frame rate.
            const auto nowTime = std::chrono::steady_clock::now();
            const double elapsedMs = std::chrono::duration<double, std::milli>(nowTime - windowStart).count();
            if (elapsedMs < 500.0)
                return;
            captures = 0u;
            windowStart = nowTime;
            const double kWindow = elapsedMs * 0.06; // vblanks in the window
            const GSGpuRaster::Load load = gpu.TakeLoad();
            const uint32_t now = gpu.Scale();
            if (now != std::min(wanted, cap) || now < 2u)
                return;
            // PS2X_AUTO_RES_TEST=1: a step every four seconds, down to 2x and up again, whatever the load.
            static const bool s_test = std::getenv("PS2X_AUTO_RES_TEST") != nullptr;
            if (s_test)
            {
                if (++testSteps % 8u == 0u)
                {
                    cap = now > 2u ? now - 1u : wanted;
                    std::fprintf(stderr, "[gs:auto] test %ux -> %ux: GPU ms per vblank native %.1f high-res %.1f\n", now, cap, load.nativeMs / kWindow, load.sharpMs / kWindow);
                }
                return;
            }
            const double nativeMs = load.nativeMs / kWindow, sharpMs = load.sharpMs / kWindow;
            // Behind: the GS thread waited for the GPU, or the GPU has no time left (it would be next to hold
            // the game back even where something else does so now).
            // Not with extra pictures: the GPU works on those at the same time, which stretches the times measured here to
            // near the limit however much room there is. Then only what comes late counts (below).
            const double pictures = std::max(1.0, mokhfps::currentRate() / 60.0); // drawn per vblank
            const bool shared = pictures > 1.0;
            if (shared && elapsedMs < 1000.0 && load.waitMs > 40.0)
                mokhfps::gpuBehind();
            bad = !shared && elapsedMs < 1000.0 && (load.waitMs > 40.0 || nativeMs + sharpMs > 13.5) ? bad + 1u : 0u;
            // Extra pictures (runtime/mok_high_fps.h) that come late ask for it too.
            mokhfps::setCanLowerResolution(now > 2u);
            const bool lateExtras = mokhfps::takeLowerResolution();
            if (lateExtras && now > 2u)
                bad = 2u;
            if (bad >= 2u && now > 2u)
            {
                cap = now - 1u;
                up.wentDown();
                bad = 0u;
                std::fprintf(stderr, "[gs:auto] %ux -> %ux: waited %.0f ms in the last half second, GPU ms per vblank native %.1f high-res %.1f\n", now, cap, load.waitMs, nativeMs,
                             sharpMs);
                return;
            }
            const double step = double(now + 1u) / double(now);
            // Measured in levels, the cost grows about in line with the scale, not with its square: much of it is per
            // triangle. A step that turns out too much is taken back, and tried again later each time.
            const bool room = now < wanted && load.waitMs < 2.0 && (shared ? mokhfps::holdsEasily() && mokhfps::roomForScale(now + 1u) : nativeMs + sharpMs * step < 11.0);
            if (up.update(std::min(elapsedMs, 2000.0) / 1000.0, room, shared))
            {
                cap = now + 1u;
                if (shared)
                    mokhfps::scaleGoesUp(cap);
                std::fprintf(stderr, "[gs:auto] %ux -> %ux: GPU ms per vblank native %.1f high-res %.1f\n", now, cap, nativeMs, sharpMs);
            }
        }
    } g_hiAuto;
    uint32_t g_hiFailedScale = 0u; // GS thread: a scale that could not be set (not retried until it changes)

    struct HiResFrame
    {
        uint64_t tick = ~0ull;
        uint32_t sourceFbp = 0u, width = 0u, height = 0u, scale = 1u;
        std::vector<uint8_t> pixels;
    };
    std::mutex g_hiMutex;
    HiResFrame g_hiCaptured; // resolved at the vblank capture (GS thread)
    HiResFrame g_hiLatched;  // matched to the frame the presenter latched
    bool g_hiLatchedValid = false;

    // ---- Zero-copy path: resolved pictures stay on the GPU in a ring of shared textures ----
    // Each picture is keyed by what it shows (buffer, rectangle, scale and the newest write generation of
    // its pages), not by the vblank it was made at, so every frame showing unchanged content finds it.
    struct HiKey
    {
        uint32_t src = 0u, psm = 0u, bp = 0u, bw = 0u, x = 0u, y = 0u, w = 0u, h = 0u, scale = 0u;
        uint64_t gen = 0u;
        bool valid = false;
        bool operator==(const HiKey &o) const
        {
            return valid && o.valid && src == o.src && psm == o.psm && bp == o.bp && bw == o.bw && x == o.x && y == o.y && w == o.w &&
                   h == o.h && scale == o.scale && gen == o.gen;
        }
    };
    struct HiSlot
    {
        HiKey key;
        uint64_t fence = 0u;
        uint64_t age = 0u;
        uint32_t ringGen = 0u;
        uint32_t pins = 0u; // held by the window (its GPU may still be reading)
        bool ready = false;
    };
    constexpr uint32_t kHiSlots = GSGpuRaster::kShareSlots;
    std::array<HiSlot, kHiSlots> g_hiSlots;
    uint32_t g_hiRingGen = 0u;
    uint64_t g_hiAge = 0u;
    struct HiTickKey
    {
        uint64_t tick = ~0ull;
        HiKey key;
    };
    std::array<HiTickKey, 16> g_hiTickKeys; // content key of each recent capture
    struct HiLatch
    {
        int slot = -1;        // -1: the latched frame is shown at the PS2 resolution
        uint64_t seq = 0u;    // bumped at every latch
        bool pending = false; // latched but not yet taken by the window
    } g_hiLatch;
    std::atomic<bool> g_hiZeroCopy{false};
    std::atomic<GSGpuRaster *> g_hiRaster{nullptr};
    // Counters (PS2X_PC_DEBUG): why a frame was or was not shown at the higher resolution.
    struct HiCounters
    {
        uint64_t shown = 0, noKey = 0, source = 0, miss = 0, resolves = 0, reused = 0, busy = 0, live = 0, latches = 0, held = 0;
        uint64_t partNative = 0, nativePages = 0, totalPages = 0; // resolves whose picture had native-only pages
    } g_hiCount;

    bool hiDebug()
    {
        static const bool on = [] { const char *e = std::getenv("PS2X_PC_DEBUG"); return e && e[0] == '1'; }();
        return on;
    }

    // The buffer the single-circuit display path shows (PresentFromLocalMemory's copySource without
    // its all-black fallback): base block, width, format, origin and size. False when both circuits
    // are on (merged output is shown at the PS2 resolution).
    bool hiResDisplaySource(const GSPresentationRequest &request, uint32_t &baseBlock, uint32_t &fbw, uint32_t &psm,
                            uint32_t &ox, uint32_t &oy, uint32_t &w, uint32_t &h, uint32_t &sourceFbp)
    {
        const GSPmodeState pmode = decodePmode(request.pmode);
        const GSFrameReg frame1 = decodeDisplayFrame(request.dispfb1);
        const GSFrameReg frame2 = decodeDisplayFrame(request.dispfb2);
        const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, frame1);
        const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, frame2);
        GSDisplayReadOrigin afOrigin{};
        const bool af = valid1 && valid2 && antiFlickerPair(request.pmode, request.dispfb1, request.dispfb2, request.display1, request.display2, afOrigin);
        if (!af && valid1 == valid2)
            return false;
        const bool use1 = valid1 && !af; // anti-flicker pair: circuit 2 (the buffer-swap state's circuit)
        const GSFrameReg &frame = use1 ? frame1 : frame2;
        const GSDisplayReadOrigin origin = af ? afOrigin : decodeDisplayReadOrigin(use1 ? request.dispfb1 : request.dispfb2);
        decodeDisplaySize(use1 ? request.display1 : request.display2, w, h);
        if (af)
            h = (h + 7u) & ~7u; // the anti-flicker frames show DH-2 lines (446 of 448): show the whole picture
        if (hiDebug())
        {
            static uint32_t lastW = 0u, lastH = 0u;
            static bool lastAf = false;
            if (w != lastW || h != lastH)
            {
                uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
                decodeDisplaySize(request.display1, w1, h1);
                decodeDisplaySize(request.display2, w2, h2);
                std::fprintf(stderr, "[gs:hires] display %ux%u (anti-flicker %d, circuits %d%d: %ux%u / %ux%u, dby %u/%u)\n", w, h, af ? 1 : 0,
                             valid1 ? 1 : 0, valid2 ? 1 : 0, w1, h1, w2, h2, decodeDisplayReadOrigin(request.dispfb1).y,
                             decodeDisplayReadOrigin(request.dispfb2).y);
                lastW = w;
                lastH = h;
                lastAf = af;
            }
        }
        if (request.hasPreferredSource && request.preferredDestFbp == frame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != frame.fbp))
        {
            baseBlock = request.preferredSource.fbp;
            fbw = request.preferredSource.fbw ? request.preferredSource.fbw : 10u;
            psm = request.preferredSource.psm;
            ox = oy = 0u;
            sourceFbp = request.preferredSource.fbp;
        }
        else
        {
            baseBlock = GSInternal::framePageBaseToBlock(frame.fbp);
            fbw = frame.fbw ? frame.fbw : 10u;
            psm = frame.psm;
            ox = origin.x;
            oy = origin.y;
            sourceFbp = frame.fbp;
        }
        return psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    }
}

namespace gshires
{
void setWantedScale(uint32_t scale) { g_hiWanted.store(std::clamp<uint32_t>(scale, 1u, kMaxScale)); }
uint32_t wantedScale() { return g_hiWanted.load(); }
void setWantedAniso(uint32_t samples) { g_hiAniso.store(std::clamp<uint32_t>(samples, 1u, 16u)); }
void setAutoRes(bool on) { g_hiAutoWanted.store(on); }
uint32_t activeScale() { return g_hiActive.load(); }
bool available() { return g_hiAvailable.load(); }
bool lowEnd() { return g_hiLowEnd.load(); }
uint32_t highestScale() { return g_hiHighest.load(); }
void setZeroCopy(bool on) { g_hiZeroCopy.store(on); }
bool zeroCopy() { return g_hiZeroCopy.load(); }
uint64_t adapterLuid()
{
    GSGpuRaster *r = g_hiRaster.load();
    return r ? r->AdapterLuid() : 0u;
}
bool vulkanRaster()
{
    GSGpuRaster *r = g_hiRaster.load();
    return r && r->IsVulkan();
}
bool shareRing(ShareRing &out)
{
    GSGpuRaster *r = g_hiRaster.load();
    GSGpuRaster::ShareInfo info;
    if (!r || !r->GetShareInfo(info))
        return false;
    out.generation = info.generation;
    out.width = info.width;
    out.height = info.height;
    for (uint32_t i = 0; i < kShareSlots && i < GSGpuRaster::kShareSlots; ++i)
        out.handles[i] = info.handles[i];
    out.vulkanOwner = info.vulkanOwner;
    return true;
}
int takeLatchedSlot(LatchedSlot &out)
{
    std::lock_guard<std::mutex> lock(g_hiMutex);
    if (!g_hiLatch.pending)
        return 0;
    g_hiLatch.pending = false;
    if (g_hiLatch.slot < 0)
        return -1;
    HiSlot &slot = g_hiSlots[static_cast<uint32_t>(g_hiLatch.slot)];
    if (!slot.ready || slot.ringGen != g_hiRingGen)
        return -1;
    ++slot.pins;
    out.slot = g_hiLatch.slot;
    out.ringGen = slot.ringGen;
    out.fence = slot.fence;
    out.width = slot.key.w * slot.key.scale;
    out.height = slot.key.h * slot.key.scale;
    return 1;
}
void releaseSlot(int slot, uint32_t ringGen)
{
    std::lock_guard<std::mutex> lock(g_hiMutex);
    if (slot < 0 || slot >= static_cast<int>(kHiSlots))
        return;
    HiSlot &s = g_hiSlots[static_cast<uint32_t>(slot)];
    if (s.ringGen == ringGen && s.pins > 0u)
        --s.pins;
}
bool waitSlot(uint64_t fence, uint32_t milliseconds)
{
    GSGpuRaster *r = g_hiRaster.load();
    return r && r->WaitFence(fence, milliseconds);
}
bool takeLatched(std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height, uint32_t &scale)
{
    std::lock_guard<std::mutex> lock(g_hiMutex);
    if (!g_hiLatchedValid)
        return false;
    pixels.swap(g_hiLatched.pixels);
    width = g_hiLatched.width * g_hiLatched.scale;
    height = g_hiLatched.height * g_hiLatched.scale;
    scale = g_hiLatched.scale;
    g_hiLatchedValid = false;
    return true;
}
}

void GSCpuBackend::CaptureFrameNow(const GSPresentationRequest &display)
{
    static const int s_texLog = [] { const char *e = std::getenv("PS2X_GS_TEX_LOG"); return e ? std::atoi(e) : -1; }();
    if (s_texLog >= 0)
    {
        static int s_frame = 0;
        if (g_texLogFrame >= 0)
        {
            for (const auto &[k, e] : g_texLog)
                std::fprintf(stderr, "[gs:tex] tbp=0x%x psm=0x%x %ux%u type=%u alpha=0x%x test=0x%x flags=0x%x n=%u box=(%.0f,%.0f)-(%.0f,%.0f) avg px=%.1f texels=%.1f z=%.0f a=%u\n",
                             k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], e.count, e.x0, e.y0, e.x1, e.y1, e.width / e.count, e.texels / e.count, e.z, e.a);
            g_texLog.clear();
        }
        g_texLogFrame = s_frame++ == s_texLog ? s_frame : -1;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        FlushPendingUnlocked(FlushReason::Capture);
        if (!m_vram || m_vramSize == 0u)
            return;
        // Showing the high-resolution picture straight from the GPU: the CPU copy only needs the displayed
        // buffer (the native fallback for a frame whose picture is not ready). Otherwise everything drawn.
        // That spare may be a frame or two old (the window keeps the last sharp picture when one is missing), so
        // it is copied without waiting for the GPU. PS2X_CAPTURE_SYNC=1 waits, as before.
        bool spare = false;
        {
            static const bool s_captureSync = [] { const char *e = std::getenv("PS2X_CAPTURE_SYNC"); return e && e[0] == '1'; }();
            static const bool s_readAll = [] { const char *e = std::getenv("PS2X_CAPTURE_READALL"); return e && e[0] == '1'; }();
            uint32_t rbp = 0u, rbw = 0u, rpsm = 0u, rox = 0u, roy = 0u, rw = 0u, rh = 0u, rsrc = 0u;
            if (!s_readAll && m_gpu && m_gpu->Scale() > 1u && g_hiZeroCopy.load() && std::min(g_hiWanted.load(), g_hiAuto.cap) == m_gpu->Scale() &&
                hiResDisplaySource(display, rbp, rbw, rpsm, rox, roy, rw, rh, rsrc) && rw != 0u && rh != 0u)
            {
                if (!s_captureSync && m_vramSize == 512u * 8192u)
                {
                    uint8_t want[512] = {};
                    forRectPageRows(rbp, rbw, rpsm, rox, roy, rox + rw - 1u, roy + rh - 1u, [&](const PageSpan &span) {
                        for (uint32_t i = 0; i < span.count; ++i)
                            want[(span.first + i) % 512u] = 1u; });
                    m_captureScratch.resize(m_vramSize);
                    std::memcpy(m_captureScratch.data(), m_vram, m_vramSize);
                    spare = m_gpu->CapturePages(want, m_captureScratch.data());
                }
                const ReadbackTag readbackTag(*m_gpu, 6u, rbp, rpsm, rw, rh);
                if (!spare)
                    GpuCpuRead(rbp, rbw, rpsm, rox, roy, rox + rw - 1u, roy + rh - 1u);
                g_captureReads[0].fetch_add(1u, std::memory_order_relaxed);
            }
            else
            {
                GpuCpuReadAll();
                g_captureReads[1].fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (!spare)
        {
            m_captureScratch.resize(m_vramSize);
            std::memcpy(m_captureScratch.data(), m_vram, m_vramSize);
        }
        if (m_gpu)
        {
            if (g_hiZeroCopy.load() || !hiAutoOn())
                g_hiAuto.frame(*m_gpu, g_hiWanted.load());
            const uint32_t wanted = std::min(g_hiWanted.load(), g_hiAuto.cap);
            if (wanted != m_gpu->Scale() && wanted != g_hiFailedScale && (wanted <= 1u || m_gpu->HiResShadersReady()))
            {
                const uint32_t got = m_gpu->SetScale(wanted);
                g_hiFailedScale = got == wanted ? 0u : wanted;
                g_hiActive.store(got);
            }
            m_gpu->SetAniso(g_hiAniso.load());
            uint32_t bp = 0u, bw = 0u, psm = 0u, ox = 0u, oy = 0u, w = 0u, h = 0u, src = 0u;
            const bool hiSource = m_gpu->Scale() > 1u && hiResDisplaySource(display, bp, bw, psm, ox, oy, w, h, src);
            if (hiSource && g_hiZeroCopy.load())
            {
                const uint32_t S = m_gpu->Scale();
                HiKey key{src, psm, bp, bw, ox, oy, w, h, S, m_gpu->SpanGeneration(psm, bp, bw, ox, oy, w, h), true};
                if (m_gpu->EnsureShareRing(w * S, h * S))
                {
                    GSGpuRaster::ShareInfo info;
                    m_gpu->GetShareInfo(info);
                    int target = -1;
                    {
                        std::lock_guard<std::mutex> hiLock(g_hiMutex);
                        if (info.generation != g_hiRingGen)
                        {
                            g_hiRingGen = info.generation;
                            for (HiSlot &slot : g_hiSlots)
                                slot = HiSlot{};
                        }
                        bool have = false;
                        for (const HiSlot &slot : g_hiSlots)
                            have = have || (slot.ready && slot.key == key);
                        if (have)
                            ++g_hiCount.reused;
                        else
                        {
                            // A slot the window is not using and that is not waiting to be taken: free first, else oldest.
                            for (uint32_t i = 0; i < kHiSlots; ++i)
                            {
                                const HiSlot &slot = g_hiSlots[i];
                                if (slot.pins != 0u || (g_hiLatch.pending && g_hiLatch.slot == static_cast<int>(i)))
                                    continue;
                                if (target < 0 || (!slot.ready && g_hiSlots[static_cast<uint32_t>(target)].ready) ||
                                    (slot.ready == g_hiSlots[static_cast<uint32_t>(target)].ready && slot.age < g_hiSlots[static_cast<uint32_t>(target)].age))
                                    target = static_cast<int>(i);
                            }
                            if (target >= 0)
                                g_hiSlots[static_cast<uint32_t>(target)].ready = false;
                            else
                                ++g_hiCount.busy;
                        }
                    }
                    uint64_t fence = 0u;
                    if (target >= 0 && m_gpu->ResolveToSlot(static_cast<uint32_t>(target), psm, bp, bw, ox, oy, w, h, fence))
                    {
                        std::lock_guard<std::mutex> hiLock(g_hiMutex);
                        HiSlot &slot = g_hiSlots[static_cast<uint32_t>(target)];
                        slot.key = key;
                        slot.fence = fence;
                        slot.ringGen = g_hiRingGen;
                        slot.age = ++g_hiAge;
                        slot.ready = true;
                        ++g_hiCount.resolves;
                        uint32_t total = 0u;
                        const uint32_t native = m_gpu->NativePages(psm, bp, bw, ox, oy, w, h, total);
                        if (native != 0u)
                        {
                            // At most one line every 5 s: which CPU write left a displayed page native.
                            static auto s_lastNativeLog = std::chrono::steady_clock::time_point{};
                            const auto nowLog = std::chrono::steady_clock::now();
                            const uint32_t page = m_gpu->FirstNativePage(psm, bp, bw, ox, oy, w, h);
                            if (page < 512u && nowLog - s_lastNativeLog >= std::chrono::seconds(5))
                            {
                                s_lastNativeLog = nowLog;
                                static const char *const kWhy[5] = {"cpu prim box", "cpu prim whole target", "EE upload", "GS copy", "other"};
                                const NativeWriteTag &t = g_nativeTag[page];
                                std::fprintf(stderr, "[gs:hires] displayed page %u native (%u of %u, display bp=0x%x bw=%u psm=0x%x): last CPU write %s "
                                                     "dbp=0x%x dbw=%u dpsm=0x%x rect=(%u,%u)-(%u,%u)\n",
                                             page, native, total, bp, bw, psm, t.why < 5u ? kWhy[t.why] : "unknown (before start)", t.bp, t.bw, t.psm,
                                             t.x0, t.y0, t.x1, t.y1);
                            }
                        }
                        g_hiCount.partNative += native != 0u ? 1u : 0u;
                        g_hiCount.nativePages += native;
                        g_hiCount.totalPages += total;
                    }
                }
                std::lock_guard<std::mutex> hiLock(g_hiMutex);
                g_hiTickKeys[display.vsyncTick % g_hiTickKeys.size()] = HiTickKey{display.vsyncTick, key};
            }
            else if (hiSource)
            {
                thread_local std::vector<uint8_t> pixels;
                if (m_gpu->Resolve(psm, bp, bw, ox, oy, w, h, pixels))
                {
                    std::lock_guard<std::mutex> hiLock(g_hiMutex);
                    g_hiCaptured.tick = display.vsyncTick;
                    g_hiCaptured.sourceFbp = src;
                    g_hiCaptured.width = w;
                    g_hiCaptured.height = h;
                    g_hiCaptured.scale = m_gpu->Scale();
                    g_hiCaptured.pixels.swap(pixels);
                }
            }
        }
    }
    std::lock_guard<std::mutex> lock(m_captureMutex);
    m_capturedVram.swap(m_captureScratch);
    m_capturedDisplay = display;
}

#include "gs_cpu_backend_hfps.inl"

GSTransferSnapshot GSCpuBackend::GetTransferSnapshotNow() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::PrepareTexturePageCache(const GSDrawState &state)
{
    const auto &ctx = state.context;
    const uint32_t maxX = ctx.scissor.x1;
    const uint32_t maxY = ctx.scissor.y1;
    const uint32_t fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const PageSpan frame = pageSpan(GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw, ctx.frame.psm, 0u, 0u, maxX, maxY);
    const PageSpan depth = pageSpan(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, ctx.zbuf.psm, 0u, 0u, maxX, maxY);

    uint32_t livePage = 0u;
    if (m_texturePageCache.LivePage(livePage))
    {
        const uint32_t page = livePage / GSMem::TexturePageCache::kPageSize;
        if (spanHasPage(frame, page) || spanHasPage(depth, page))
            m_texturePageCache.Snapshot(m_vram);
    }

    // A primitive sampling pages it also writes must see each page as of its load, so copy on miss.
    bool copyOnMiss = false;
    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const uint32_t extentU = (ctx.clamp & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t extentV = ((ctx.clamp >> 2) & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureHeight, 1u);
        const PageSpan texture = pageSpan(tex.tbp0, tex.tbw, tex.psm, 0u, 0u, extentU - 1u, extentV - 1u);
        copyOnMiss = spansOverlap(texture, frame) || spansOverlap(texture, depth);
    }
    m_texturePageCache.SetCopyOnMiss(copyOnMiss, frame.first, frame.count, depth.first, depth.count);
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch, const uint32_t *clut)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;

    if (state.prim.tme && skipTbp0Draw(ctx.tex0.tbp0))
    {
        static std::atomic<uint32_t> skipLogCount{0u};
        if (skipLogCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
            std::fprintf(stderr,
                         "[gs:skip-tbp0] tbp0=%u type=%u fbp=%u fbw=%u abe=%u fst=%u v0=(%d,%d) v1=(%d,%d) alpha=0x%x\n",
                         ctx.tex0.tbp0, static_cast<uint32_t>(state.prim.type), ctx.frame.fbp,
                         static_cast<uint32_t>(ctx.frame.fbw), static_cast<uint32_t>(state.prim.abe),
                         static_cast<uint32_t>(state.prim.fst),
                         static_cast<int>(batch.vertices[0].x), static_cast<int>(batch.vertices[0].y),
                         static_cast<int>(batch.vertices[1].x), static_cast<int>(batch.vertices[1].y),
                         ctx.alpha);
        return;
    }

    // One-shot VRAM dump armed for the main-menu entry frame. The menu background/glow is
    // drawn once (it is not re-emitted every frame), so dump as soon as the menu cursor glyph
    // is seen. Env: PS2X_DUMP_VRAM_ON_MENU=<path>.
    if (const char *vramDumpPath = std::getenv("PS2X_DUMP_VRAM_ON_MENU"))
    {
        static std::atomic<bool> vramDumped{false};
        const bool isMenuCursor = ctx.tex0.tbp0 == 10240u && state.prim.type == 6u && state.prim.fst &&
                                  (batch.vertices[0].u >> 4) == 227 && (batch.vertices[0].v >> 4) == 43;
        if (isMenuCursor && !vramDumped.load(std::memory_order_relaxed))
        {
            bool expected = false;
            if (vramDumped.compare_exchange_strong(expected, true, std::memory_order_relaxed))
            {
                if (m_vram && m_vramSize)
                {
                    std::ofstream file(vramDumpPath, std::ios::binary);
                    if (file)
                    {
                        file.write(reinterpret_cast<const char *>(m_vram), m_vramSize);
                        std::fprintf(stderr, "[gs:vram-dump] saved path=%s bytes=%u\n", vramDumpPath, m_vramSize);
                    }
                    else
                    {
                        std::fprintf(stderr, "[gs:vram-dump] failed path=%s\n", vramDumpPath);
                    }
                }
            }
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        static const bool tracePrims = std::getenv("PS2X_TRACE_GS_PRIMS") != nullptr;
        static const bool traceDrawStates = std::getenv("PS2X_TRACE_GS_DRAW_STATES") != nullptr;
        const auto primWindowActive = [&]()
        {
            static const char *menuEnv = std::getenv("PS2X_TRACE_GS_PRIMS_ON_MENU");
            static const char *countEnv = std::getenv("PS2X_TRACE_GS_PRIMS_COUNT");
            static const bool armed = menuEnv != nullptr;
            static long long remaining = countEnv ? _atoi64(countEnv) : 800;
            static bool started = false;
            if (!armed || remaining <= 0)
                return false;
            if (!started)
            {
                // The menu selection cursor is a 10240 (T8 font atlas) sprite whose
                // first texel is (227,43). Trigger on it to capture the whole frame.
                const bool isMenuCursor =
                    ctx.tex0.tbp0 == 10240u && state.prim.type == 6u && state.prim.fst &&
                    (batch.vertices[0].u >> 4) == 227 && (batch.vertices[0].v >> 4) == 43 &&
                    std::fabs(batch.vertices[0].x - 2034.0f) < 2.0f &&
                    std::fabs(batch.vertices[0].y - 2100.0f) < 2.0f;
                if (!isMenuCursor)
                    return false;
                started = true;
                std::fprintf(stderr, "[primwin] menu cursor seen, logging %lld prims\n", remaining);
                std::fflush(stderr);
            }
            --remaining;
            return true;
        };
        static uint64_t previousDrawState = UINT64_MAX;
        uint64_t drawState = 0u;
        const auto mixState = [&drawState](uint64_t value)
        {
            drawState ^= value + 0x9E3779B97F4A7C15ull + (drawState << 6u) + (drawState >> 2u);
        };
        mixState(static_cast<uint32_t>(state.prim.type) | (static_cast<uint64_t>(state.prim.tme) << 8u) |
                 (static_cast<uint64_t>(state.prim.abe) << 9u) | (static_cast<uint64_t>(state.prim.fst) << 10u) |
                 (static_cast<uint64_t>(state.prim.ctxt) << 11u));
        mixState(ctx.frame.fbp | (static_cast<uint64_t>(ctx.frame.fbw) << 16u) |
                 (static_cast<uint64_t>(ctx.frame.psm) << 24u) | (static_cast<uint64_t>(ctx.frame.fbmsk) << 32u));
        mixState(ctx.zbuf.zbp | (static_cast<uint64_t>(ctx.zbuf.psm) << 24u) |
                 (static_cast<uint64_t>(ctx.zbuf.zmask) << 32u));
        mixState(ctx.tex0.tbp0 | (static_cast<uint64_t>(ctx.tex0.tbw) << 16u) |
                 (static_cast<uint64_t>(ctx.tex0.psm) << 24u) | (static_cast<uint64_t>(ctx.tex0.tw) << 32u) |
                 (static_cast<uint64_t>(ctx.tex0.th) << 40u) | (static_cast<uint64_t>(ctx.tex0.tcc) << 48u) |
                 (static_cast<uint64_t>(ctx.tex0.tfx) << 56u));
        mixState(ctx.tex0.cbp | (static_cast<uint64_t>(ctx.tex0.cpsm) << 24u) |
                 (static_cast<uint64_t>(ctx.tex0.csm) << 32u) | (static_cast<uint64_t>(ctx.tex0.csa) << 40u) |
                 (static_cast<uint64_t>(ctx.tex0.cld) << 48u));
        mixState(ctx.tex1);
        mixState(ctx.clamp);
        mixState(ctx.test);
        mixState(ctx.alpha);
        mixState(state.texclut.cbw | (static_cast<uint64_t>(state.texclut.cou) << 8u) |
                 (static_cast<uint64_t>(state.texclut.cov) << 16u));
        mixState(ctx.scissor.x0 | (static_cast<uint64_t>(ctx.scissor.x1) << 16u) |
                 (static_cast<uint64_t>(ctx.scissor.y0) << 32u) | (static_cast<uint64_t>(ctx.scissor.y1) << 48u));
        const bool drawStateChanged = drawState != previousDrawState;
        if (traceDrawStates && drawStateChanged)
            previousDrawState = drawState;
        if (tracePrims &&
            (primitiveIndex < 64u ||
             (traceDrawStates && drawStateChanged) ||
             (primitiveIndex >= 10000u && primitiveIndex < 100000u && primitiveIndex % 100u == 0u)) ||
            primWindowActive() ||
            [&]()
            {
                // PS2X_TRACE_MOVIE_DRAWS: first N prims sampling the movie texture area.
                // Value = seconds after the first primitive to start; then every 499th
                // textured prim drawn to the display buffers, 60 max.
                static const char *traceMovieEnv = std::getenv("PS2X_TRACE_MOVIE_DRAWS");
                static const double startSeconds = traceMovieEnv ? std::atof(traceMovieEnv) : 0.0;
                static const auto origin = std::chrono::steady_clock::now();
                static int movieDraws = 0;
                static uint64_t matched = 0;
                if (!traceMovieEnv || movieDraws >= 60 || !state.prim.tme)
                    return false;
                if (std::chrono::duration<double>(std::chrono::steady_clock::now() - origin).count() < startSeconds)
                    return false;
                if (ctx.frame.fbp != 0u && ctx.frame.fbp != 112u)
                    return false;
                if ((matched++ % 499u) != 0u)
                    return false;
                ++movieDraws;
                return true;
            }())
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << " tex1=0x" << ctx.tex1
                      << " clamp=0x" << ctx.clamp
                      << " zbuf=(zbp=" << std::dec << ctx.zbuf.zbp
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.zbuf.psm)
                      << " zmask=" << static_cast<uint32_t>(ctx.zbuf.zmask ? 1u : 0u) << ")"
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 128u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    // The title gradient draws against a Z16S buffer the game never clears, so stale high depth
    // rejects alternating columns and produces the vertical comb. The old fix zero-filled the depth
    // rectangle here, but with asynchronous GS threading those writes race the raster workers and
    // the comb returns. MakePixelPipeline instead tests the gradient against an implicit cleared
    // Z=0, which is equivalent and thread-order independent. Trace only when explicitly requested.
    if (titleZResetEnabled() && traceTitleZResetEnabled() && ctx.tex0.tbp0 == 13217u && ctx.zbuf.psm == GS_PSM_Z16S)
        std::fprintf(stderr, "[gs:zreset] bypass tbp0=13217 zbp=%u test=0x%llx\n",
                     GSInternal::framePageBaseToBlock(ctx.zbuf.zbp),
                     static_cast<unsigned long long>(ctx.test));

    PrepareTexturePageCache(state);
    struct CopyOnMissReset
    {
        GSMem::TexturePageCache &cache;
        ~CopyOnMissReset() { cache.SetCopyOnMiss(false); }
    } copyOnMissReset{m_texturePageCache};

    RasterContext raster{};
    raster.cache = &m_texturePageCache;
    raster.clut = clut;
    RasterStats stats;
    if (gsStatsEnabled())
        raster.stats = &stats;
    DrawPrimitiveRows(batch, raster);
    if (raster.stats)
        AddRasterStats(stats);
}

void GSCpuBackend::DrawPrimitiveRows(const GSPrimitiveBatch &batch, const RasterContext &raster)
{
    const GSDrawState &state = batch.state;
    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch, raster);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch, raster);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch, raster);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        if (raster.ownsRow(py))
            WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

namespace
{
    template <uint32_t Value>
    using FormatTag = std::integral_constant<uint32_t, Value>;

    // Calls write(frameTag, depthTag) with the target formats as compile-time constants for the
    // combinations 3D scenes draw with, and as GSCpuBackend::kAnyTarget otherwise.
    template <typename Write>
    PS2_GS_ALWAYS_INLINE void dispatchTargetFormats(uint32_t fpsm, uint32_t zpsm, Write &&write)
    {
        constexpr uint32_t kAny = 0xFFu;
        auto withDepth = [&](auto frameTag)
        {
            switch (zpsm)
            {
            case GS_PSM_Z32:
                write(frameTag, FormatTag<GS_PSM_Z32>{});
                return;
            case GS_PSM_Z24:
                write(frameTag, FormatTag<GS_PSM_Z24>{});
                return;
            case GS_PSM_Z16S:
                write(frameTag, FormatTag<GS_PSM_Z16S>{});
                return;
            default:
                write(FormatTag<kAny>{}, FormatTag<kAny>{});
                return;
            }
        };
        switch (fpsm)
        {
        case GS_PSM_CT32:
            withDepth(FormatTag<GS_PSM_CT32>{});
            return;
        case GS_PSM_CT24:
            withDepth(FormatTag<GS_PSM_CT24>{});
            return;
        default:
            write(FormatTag<kAny>{}, FormatTag<kAny>{});
            return;
        }
    }
}

namespace
{
    struct ScanlineTraceState
    {
        bool enabled = false;
        int y = -1;
        long tbp0 = -1;
        int xmin = 0;
        int xmax = 96;
        uint32_t maxLines = 6000u;
        int path = -1;
    };

    std::atomic<uint32_t> g_scanTraceCount{0u};

    // Namespace scope (initialized once at startup): a function-local static costs a thread-safe guard
    // check on every call, and traceScanlinePixel runs for every pixel.
    ScanlineTraceState g_scanlineTraceState = []()
        {
            ScanlineTraceState t;
            const char *yenv = std::getenv("PS2X_TRACE_SCANLINE_Y");
            if (yenv)
            {
                t.enabled = true;
                t.y = std::atoi(yenv);
                if (const char *b = std::getenv("PS2X_TRACE_SCANLINE_TBP0"))
                    t.tbp0 = std::atol(b);
                if (const char *x = std::getenv("PS2X_TRACE_SCANLINE_XMIN"))
                    t.xmin = std::atoi(x);
                if (const char *x = std::getenv("PS2X_TRACE_SCANLINE_XMAX"))
                    t.xmax = std::atoi(x);
                if (const char *m = std::getenv("PS2X_TRACE_SCANLINE_MAX"))
                    t.maxLines = static_cast<uint32_t>(std::strtoul(m, nullptr, 10));
                if (const char *p = std::getenv("PS2X_TRACE_SCANLINE_PATH"))
                {
                    if (p[0] == 't' || p[0] == 'T')
                        t.path = 0;
                    else if (p[0] == 's' || p[0] == 'S')
                        t.path = 1;
                }
            }
            return t;
        }();

    inline ScanlineTraceState &scanlineTrace()
    {
        return g_scanlineTraceState;
    }

    inline void traceScanlinePixel(int x, int y, long tbp0, uint32_t texel,
                                   uint8_t r, uint8_t g, uint8_t b, uint8_t a, const char *path,
                                   int wrote = -1)
    {
        ScanlineTraceState &t = scanlineTrace();
        if (!t.enabled || y != t.y)
            return;
        if (t.tbp0 >= 0 && tbp0 != t.tbp0)
            return;
        if (t.path >= 0 && ((t.path == 0) != (path[0] == 't')))
            return;
        if (x < t.xmin || x > t.xmax)
            return;
        const uint32_t n = g_scanTraceCount.fetch_add(1u, std::memory_order_relaxed);
        if (n >= t.maxLines)
            return;
        std::fprintf(stderr,
                     "[gs:scan] %s x=%d y=%d tbp0=%ld wrote=%d texel=(%u,%u,%u,%u) color=(%u,%u,%u,%u)\n",
                     path, x, y, tbp0, wrote,
                     texel & 0xFFu, (texel >> 8u) & 0xFFu, (texel >> 16u) & 0xFFu, (texel >> 24u) & 0xFFu,
                     r, g, b, a);
    }

    inline void traceWriteDiag(int x, int y, long tbp0, int reason, uint32_t z, uint32_t storedZ,
                               int zmethod, int a)
    {
        ScanlineTraceState &t = scanlineTrace();
        if (!t.enabled || y != t.y)
            return;
        if (t.tbp0 >= 0 && tbp0 != t.tbp0)
            return;
        if (x < t.xmin || x > t.xmax)
            return;
        const uint32_t n = g_scanTraceCount.fetch_add(1u, std::memory_order_relaxed);
        if (n >= t.maxLines)
            return;
        std::fprintf(stderr,
                     "[gs:wdiag] x=%d y=%d tbp0=%ld reason=%d zmethod=%d z=%u storedZ=%u a=%d\n",
                     x, y, tbp0, reason, zmethod, z, storedZ, a);
    }

    inline void traceZWrite(int x, int y, u32 zbp, u32 zpsm, u32 z, long tbp0, int zmethod, bool abe, int a)
    {
        static const long traceBp = []
        {
            const char *e = std::getenv("PS2X_TRACE_ZWRITE_BP");
            return e ? std::strtol(e, nullptr, 0) : -1L;
        }();
        static const u32 traceMin = []
        {
            const char *e = std::getenv("PS2X_TRACE_ZWRITE_MIN");
            return e ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : 0x8000u;
        }();
        static const u32 traceMax = []
        {
            const char *e = std::getenv("PS2X_TRACE_ZWRITE_MAX");
            return e ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : 0xFFFFFFFFu;
        }();
        static std::atomic<u32> traceCount{0};
        if (traceBp < 0 || static_cast<long>(zbp) != traceBp || z < traceMin || z > traceMax)
            return;
        if (traceCount.fetch_add(1u, std::memory_order_relaxed) >= 4000u)
            return;
        std::fprintf(stderr,
                     "[gs:zwrite] x=%d y=%d zbp=%u zpsm=0x%x z=%u tbp0=%ld zmethod=%d abe=%d a=%d\n",
                     x, y, zbp, zpsm, z, tbp0, zmethod, abe ? 1 : 0, a);
    }

    inline void traceZUploadDraw(uint64_t draw, uint64_t frame, int x, int y, u32 zbp, u32 block,
                                 u32 zpsm, u32 z, int ctxt, int zmethod)
    {
        static std::atomic<u32> traceCount{0u};
        if (traceCount.fetch_add(1u, std::memory_order_relaxed) >= 4000u)
            return;
        std::fprintf(stderr,
                     "[gs:zdraw] draw=%llu frame=%llu x=%d y=%d zbp=%u block=%u zpsm=0x%x "
                     "z=%u ctxt=%d zmethod=%d highZ=%u\n",
                     static_cast<unsigned long long>(draw), static_cast<unsigned long long>(frame),
                     x, y, zbp, block, zpsm, z, ctxt, zmethod, z >= 0x8000u ? 1u : 0u);
    }
}

struct GSCpuBackend::PixelPipeline
{
    const GSDrawState *state = nullptr;
    bool fge = false;
    u32 fbp = 0;
    u32 fbw = 1;
    u32 fpsm = 0;
    u32 zbp = 0;
    u32 zpsm = 0;
    uint32_t ztestMethod = 0;
    bool destinationAlphaTestNeedsRead = false;
    bool framebuffer16 = false;
    bool fbaSetsAlpha = false;
    uint8_t asel = 0;
    uint8_t bsel = 0;
    uint8_t csel = 0;
    uint8_t dsel = 0;
    uint8_t fix = 0;
    // Direct addressing for colour and depth; null falls back to the generic VRAM accessors.
    GSMem::PixelOffsetFn frameOffset = nullptr;
    GSMem::PixelOffsetFn depthOffset = nullptr;
    // Set in tracked batches: words overwritten in undoPages are logged for the pixel being drawn.
    std::vector<UndoEntry> *undo = nullptr;
    const GSPageBits *undoPages = nullptr;
    uint32_t primitive = 0;
    uint64_t traceZUploadDraw = 0;
    mutable uint64_t traceZUploadFrame = UINT64_MAX;
};

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    WritePixel(MakePixelPipeline(state), x, y, z, r, g, b, a, fog);
}

namespace
{
    inline uint32_t readTarget(uint32_t psm, const uint8_t *pixel)
    {
        switch (psm)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            uint32_t value;
            std::memcpy(&value, pixel, sizeof(value));
            return value & 0x00FFFFFFu;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            uint16_t value;
            std::memcpy(&value, pixel, sizeof(value));
            return value;
        }
        default:
        {
            uint32_t value;
            std::memcpy(&value, pixel, sizeof(value));
            return value;
        }
        }
    }

    inline void writeTarget(uint32_t psm, uint8_t *pixel, uint32_t value)
    {
        switch (psm)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            uint32_t old;
            std::memcpy(&old, pixel, sizeof(old));
            value = (old & 0xFF000000u) | (value & 0x00FFFFFFu);
            std::memcpy(pixel, &value, sizeof(value));
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            const uint16_t half = static_cast<uint16_t>(value);
            std::memcpy(pixel, &half, sizeof(half));
            break;
        }
        default:
            std::memcpy(pixel, &value, sizeof(value));
            break;
        }
    }
}

// Runs for most pixels of a tracked batch; as a call it cost about 5% of their raster time.
PS2_GS_ALWAYS_INLINE void GSCpuBackend::RecordUndo(const PixelPipeline &pipe, const uint8_t *pixel, int x, int y)
{
    // Only RGB24/Z24 targets write tracked pages, so the whole word is the pixel's.
    const uint32_t offset = static_cast<uint32_t>(pixel - m_vram);
    if (!pipe.undoPages->test(offset / GSMem::TexturePageCache::kPageSize))
        return;
    UndoEntry entry;
    entry.primitive = pipe.primitive;
    entry.y = y;
    entry.x = x;
    entry.offset = offset;
    std::memcpy(&entry.old, pixel, sizeof(entry.old));
    pipe.undo->push_back(entry);
}

PS2_GS_ALWAYS_INLINE bool GSCpuBackend::WritePixel(const PixelPipeline &pipe, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    return WritePixelFor<kAnyTarget, kAnyTarget>(pipe, x, y, z, r, g, b, a, fog);
}

template <uint32_t FramePsm, uint32_t DepthPsm>
PS2_GS_ALWAYS_INLINE bool GSCpuBackend::WritePixelFor(const PixelPipeline &pipe, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    // With the formats fixed, the format switches below fold away and addressing inlines.
    constexpr bool knownFrame = FramePsm != kAnyTarget;
    constexpr bool knownDepth = DepthPsm != kAnyTarget;
    const GSDrawState &state = *pipe.state;
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
    {
        traceWriteDiag(x, y, static_cast<long>(ctx.tex0.tbp0), 1, static_cast<uint32_t>(z), 0u, 0, a);
        return false;
    }

    {
        static const char *zdumpPrefix = std::getenv("PS2X_DUMP_ZDEPTH");
        if (zdumpPrefix && static_cast<long>(ctx.tex0.tbp0) == 13217)
        {
            static std::atomic<bool> zdumpDone{false};
            bool zdumpExpected = false;
            if (zdumpDone.compare_exchange_strong(zdumpExpected, true, std::memory_order_relaxed))
            {
                const u32 zdumpZbp = pipe.zbp;
                const u32 zdumpZpsm = knownDepth ? DepthPsm : pipe.zpsm;
                const u32 zdumpFbw = pipe.fbw;
                const u32 zx0 = ctx.scissor.x0, zx1 = ctx.scissor.x1;
                const u32 zy0 = ctx.scissor.y0, zy1 = ctx.scissor.y1;
                const u32 dw = zx1 - zx0 + 1u, dh = zy1 - zy0 + 1u;
                auto writePgm = [&](const char *suffix, bool direct)
                {
                    char path[640];
                    std::snprintf(path, sizeof(path), "%s_%s_zbp%u_psm%x_%ux%u.pgm",
                                  zdumpPrefix, suffix, zdumpZbp, zdumpZpsm, dw, dh);
                    std::ofstream f(path, std::ios::binary);
                    if (!f)
                    {
                        std::fprintf(stderr, "[gs:zdump] open failed path=%s\n", path);
                        return;
                    }
                    f << "P5\n" << dw << " " << dh << "\n65535\n";
                    for (u32 yy = zy0; yy <= zy1; ++yy)
                        for (u32 xx = zx0; xx <= zx1; ++xx)
                        {
                            u32 zv;
                            if (direct && (knownDepth || pipe.depthOffset != nullptr))
                            {
                                u32 off;
                                if constexpr (knownDepth)
                                    off = GSMem::TargetOffset<static_cast<GSMem::PixelStorageMode>(DepthPsm)>(zdumpZbp, zdumpFbw, xx, yy);
                                else
                                    off = pipe.depthOffset(zdumpZbp, zdumpFbw, xx, yy);
                                zv = readTarget(zdumpZpsm, m_vram + off);
                            }
                            else
                            {
                                zv = ReadVramUnlocked(zdumpZpsm, zdumpZbp, zdumpFbw, xx, yy);
                            }
                            const uint8_t bytes[2] = {static_cast<uint8_t>(zv >> 8u), static_cast<uint8_t>(zv & 0xFFu)};
                            f.write(reinterpret_cast<const char *>(bytes), 2);
                        }
                    std::fprintf(stderr, "[gs:zdump] %s %s zbp=%u zpsm=0x%x fbw=%u region=(%u,%u)-(%u,%u)\n",
                                 suffix, direct ? "direct" : "linear", zdumpZbp, zdumpZpsm, zdumpFbw, zx0, zy0, zx1, zy1);
                };
                writePgm("linear", false);
                writePgm("direct", true);
            }
        }
    }

    if (pipe.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = pipe.fbp;
    const u32 fbw = pipe.fbw;
    const u32 fpsm = knownFrame ? FramePsm : pipe.fpsm;
    const u32 zbp = pipe.zbp;
    const u32 zpsm = knownDepth ? DepthPsm : pipe.zpsm;
    auto frameOffset = [&]() -> u32
    {
        if constexpr (knownFrame)
            return GSMem::TargetOffset<static_cast<GSMem::PixelStorageMode>(FramePsm)>(fbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
        else
            return pipe.frameOffset(fbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
    };
    auto depthOffset = [&]() -> u32
    {
        if constexpr (knownDepth)
            return GSMem::TargetOffset<static_cast<GSMem::PixelStorageMode>(DepthPsm)>(zbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
        else
            return pipe.depthOffset(zbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
    };
    const bool hasFrameOffset = knownFrame || pipe.frameOffset != nullptr;
    const bool hasDepthOffset = knownDepth || pipe.depthOffset != nullptr;
    const bool framebuffer16 = knownFrame ? bitsPerPixel(FramePsm) == 16 : pipe.framebuffer16;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        traceWriteDiag(x, y, static_cast<long>(ctx.tex0.tbp0), 2, static_cast<uint32_t>(z), 0u, 0, a);
        return false;
    }

    const uint32_t ztestMethod = pipe.ztestMethod;
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = pipe.destinationAlphaTestNeedsRead;

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    uint8_t *framePixel = nullptr;
    if (frmw)
    {
        if (hasFrameOffset)
        {
            framePixel = m_vram + frameOffset();
            rawFramebufferPixel = readTarget(fpsm, framePixel);
        }
        else
        {
            rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        }
        fbrgba = rawFramebufferPixel;

        if (framebuffer16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        traceWriteDiag(x, y, static_cast<long>(ctx.tex0.tbp0), 3, static_cast<uint32_t>(z), rawFramebufferPixel, 0, a);
        return false;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    uint8_t *depthPixel = nullptr;
    auto readDepth = [&]() -> uint32_t
    {
        if (!hasDepthOffset)
            return ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        depthPixel = m_vram + depthOffset();
        return readTarget(zpsm, depthPixel);
    };
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = readDepth();
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = readDepth();
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        traceWriteDiag(x, y, static_cast<long>(ctx.tex0.tbp0), 4, static_cast<uint32_t>(z), storedZ,
                       static_cast<int>(ztestMethod), a);
        return false;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                const uint8_t asel = pipe.asel;
                const uint8_t bsel = pipe.bsel;
                const uint8_t csel = pipe.csel;
                const uint8_t dsel = pipe.dsel;
                const uint8_t fix = pipe.fix;

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && pipe.fbaSetsAlpha)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (framebuffer16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        // PrepareTexturePageCache already made the texture page cache safe for this primitive's writes.
        if (hasFrameOffset)
        {
            if (!framePixel)
                framePixel = m_vram + frameOffset();
            if (pipe.undo)
                RecordUndo(pipe, framePixel, x, y);
            writeTarget(fpsm, framePixel, pixel);
        }
        else
        {
            m_writeVramFuncs[fpsm & 0x3Fu](m_vram, fbp, fbw, x, y, pixel);
        }
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        if (traceZUploadsEnabled() && ctx.zbuf.zbp == 224u)
        {
            const uint64_t frame = g_traceZUploadFrame.load(std::memory_order_relaxed);
            if (pipe.traceZUploadFrame != frame)
            {
                pipe.traceZUploadFrame = frame;
                traceZUploadDraw(pipe.traceZUploadDraw, frame, x, y, ctx.zbuf.zbp, zbp, zpsm,
                                 static_cast<uint32_t>(z), state.prim.ctxt ? 1 : 0, static_cast<int>(ztestMethod));
            }
        }
        traceZWrite(x, y, zbp, zpsm, static_cast<uint32_t>(z), static_cast<long>(ctx.tex0.tbp0), static_cast<int>(ztestMethod),
                    state.prim.abe, a);
        if (hasDepthOffset)
        {
            if (!depthPixel)
                depthPixel = m_vram + depthOffset();
            if (pipe.undo)
                RecordUndo(pipe, depthPixel, x, y);
            writeTarget(zpsm, depthPixel, static_cast<uint32_t>(z));
        }
        else
        {
            m_writeVramFuncs[zpsm & 0x3Fu](m_vram, zbp, fbw, x, y, z);
        }
    }
    return true;
}

template <uint32_t FramePsm, uint32_t DepthPsm>
uint32_t GSCpuBackend::WriteSpanFor(const PixelPipeline &pipe, int y, SpanPixels &span)
{
    // WritePixelFor pixel by pixel waits on each pixel's address lookups and loads before the next pixel
    // starts. A batched primitive's pixels in one row are distinct colour and depth words that nothing else
    // in the chunk touches (colour and depth never share pages in a batch), so the addresses and loads of
    // the whole span go first and only the stores keep their order.
    const GSDrawState &state = *pipe.state;
    const auto &ctx = state.context;
    const int n = span.count;
    constexpr uint32_t fpsm = FramePsm;
    constexpr uint32_t zpsm = DepthPsm;
    const u32 fbp = pipe.fbp;
    const u32 fbw = pipe.fbw;
    const u32 zbp = pipe.zbp;
    const bool rowInScissor = y >= ctx.scissor.y0 && y <= ctx.scissor.y1;

    uint32_t frameOff[SpanPixels::kMax];
    uint32_t depthOff[SpanPixels::kMax];
    uint32_t frameRaw[SpanPixels::kMax] = {};
    uint32_t depthRaw[SpanPixels::kMax] = {};
    // bit0 rgb, bit1 alpha, bit2 depth, bit3 blend, bit4 framebuffer read; 0 skips the pixel
    uint8_t mask[SpanPixels::kMax];
    // ALWAYS/NEVER never consult the stored depth, so the whole span skips the depth read. The menu's
    // glow and tint layers run in this mode against a buffer they also never write, which made every
    // pixel pay a depth load for a comparison that could not fail.
    const bool depthReadNeeded = pipe.ztestMethod == 2u || pipe.ztestMethod == 3u;
    const bool spanPhaseTimed = gsStatsEnabled();
    const uint64_t spanReadStart = spanPhaseTimed ? rasterCycleNow() : 0u;
    for (int i = 0; i < n; ++i)
    {
        const int x = span.x[i];
        if (pipe.fge)
        {
            const uint8_t fog = span.fog[i];
            const uint32_t inverseFog = 255u - fog;
            auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
            {
                return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
            };
            span.r[i] = applyFog(span.r[i], state.fogR);
            span.g[i] = applyFog(span.g[i], state.fogG);
            span.b[i] = applyFog(span.b[i], state.fogB);
        }
        const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, span.a[i], static_cast<uint8_t>(fpsm));
        const bool inside = rowInScissor && x >= ctx.scissor.x0 && x <= ctx.scissor.x1;
        // With C selected as the source alpha and D as the source colour the blend is
        // ((src - dst) * a >> 7) + src, which is src itself when a is zero. The menu's opaque layers are
        // all flat alpha zero, so this drops their per-pixel blend maths (and the framebuffer read that
        // only existed to feed it) without changing a single output value.
        bool blendActive = inside && state.prim.abe && !(state.pabe && (span.a[i] & 0x80u) == 0u);
        if (blendActive && pipe.dsel == 0u && pipe.csel == 0u && span.a[i] == 0u)
            blendActive = false;
        const bool preserveAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
        const bool needFrameRead =
            inside && (pipe.destinationAlphaTestNeedsRead ||
                       (writeMask.writesFramebuffer() && (ctx.frame.fbmsk != 0u || preserveAlpha || blendActive)));
        mask[i] = inside ? static_cast<uint8_t>((writeMask.writeRgb ? 1u : 0u) | (writeMask.writeAlpha ? 2u : 0u) |
                                               (writeMask.writeDepth ? 4u : 0u) | (blendActive ? 8u : 0u) |
                                               (needFrameRead ? 16u : 0u))
                         : 0u;
        frameOff[i] = GSMem::TargetOffset<static_cast<GSMem::PixelStorageMode>(FramePsm)>(fbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
        if (depthReadNeeded || writeMask.writeDepth)
            depthOff[i] = GSMem::TargetOffset<static_cast<GSMem::PixelStorageMode>(DepthPsm)>(zbp, fbw, static_cast<u32>(x), static_cast<u32>(y));
    }
    for (int i = 0; i < n; ++i)
    {
        if ((mask[i] & 16u) != 0u)
            frameRaw[i] = readTarget(fpsm, m_vram + frameOff[i]);
        if (depthReadNeeded)
            depthRaw[i] = readTarget(zpsm, m_vram + depthOff[i]);
    }
    const uint64_t spanReadEnd = spanPhaseTimed ? rasterCycleNow() : 0u;
    if (spanPhaseTimed)
        rasterPhaseCycles().spanRead += spanReadEnd - spanReadStart;

    // Blended colour for every pixel, as if it passes and blends; the ordered loop below decides which
    // pixels use it. Integer arithmetic only, so lanes compute exactly what the scalar formula does.
    uint8_t blendR[SpanPixels::kMax];
    uint8_t blendG[SpanPixels::kMax];
    uint8_t blendB[SpanPixels::kMax];
    const bool blends = state.prim.abe;
    if (blends)
    {
        int i = 0;
#if defined(__ARM_NEON)
        auto selectMasks = [](uint8_t sel, int32x4_t &source, int32x4_t &dest)
        {
            source = vdupq_n_s32(sel == 0 ? -1 : 0);
            dest = vdupq_n_s32(sel == 1 ? -1 : 0);
        };
        int32x4_t aS, aD, bS, bD, dS, dD;
        selectMasks(pipe.asel, aS, aD);
        selectMasks(pipe.bsel, bS, bD);
        selectMasks(pipe.dsel, dS, dD);
        const int32x4_t zero = vdupq_n_s32(0);
        const int32x4_t max = vdupq_n_s32(255);
        auto pick = [](int32x4_t s, int32x4_t d, int32x4_t cs, int32x4_t cd)
        {
            return vorrq_s32(vandq_s32(s, cs), vandq_s32(d, cd));
        };
        auto widen = [](const uint8_t *p)
        {
            const uint32_t word = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                  (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
            return vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(word))))));
        };
        for (; i + 4 <= n; i += 4)
        {
            const uint32x4_t fb = vld1q_u32(frameRaw + i);
            // Destination channels as WritePixelFor sees them (RGB24 reads alpha as 0x80).
            const int32x4_t dr = vreinterpretq_s32_u32(vandq_u32(fb, vdupq_n_u32(0xFFu)));
            const int32x4_t dg = vreinterpretq_s32_u32(vandq_u32(vshrq_n_u32(fb, 8), vdupq_n_u32(0xFFu)));
            const int32x4_t db = vreinterpretq_s32_u32(vandq_u32(vshrq_n_u32(fb, 16), vdupq_n_u32(0xFFu)));
            const int32x4_t da = fpsm == GS_PSM_CT24 ? vdupq_n_s32(0x80) : vreinterpretq_s32_u32(vshrq_n_u32(fb, 24));
            const int32x4_t sr = widen(span.r + i);
            const int32x4_t sg = widen(span.g + i);
            const int32x4_t sb = widen(span.b + i);
            const int32x4_t sa = widen(span.a + i);
            const int32x4_t cAlpha = pipe.csel == 0 ? sa : pipe.csel == 1 ? da : vdupq_n_s32(pipe.fix);
            auto channel = [&](int32x4_t cs, int32x4_t cd)
            {
                const int32x4_t a = pick(aS, aD, cs, cd);
                const int32x4_t b = pick(bS, bD, cs, cd);
                const int32x4_t d = pick(dS, dD, cs, cd);
                const int32x4_t v = vaddq_s32(vshrq_n_s32(vmulq_s32(vsubq_s32(a, b), cAlpha), 7), d);
                return vminq_s32(vmaxq_s32(v, zero), max);
            };
            const int32x4_t br = channel(sr, dr);
            const int32x4_t bg = channel(sg, dg);
            const int32x4_t bb = channel(sb, db);
            const uint16x4_t r16 = vmovn_u32(vreinterpretq_u32_s32(br));
            const uint16x4_t g16 = vmovn_u32(vreinterpretq_u32_s32(bg));
            const uint16x4_t b16 = vmovn_u32(vreinterpretq_u32_s32(bb));
            uint16_t rr[4], gg[4], bbv[4];
            vst1_u16(rr, r16);
            vst1_u16(gg, g16);
            vst1_u16(bbv, b16);
            for (int k = 0; k < 4; ++k)
            {
                blendR[i + k] = static_cast<uint8_t>(rr[k]);
                blendG[i + k] = static_cast<uint8_t>(gg[k]);
                blendB[i + k] = static_cast<uint8_t>(bbv[k]);
            }
        }
#elif defined(_M_X64) || defined(__SSE2__)
        {
            // The scalar formula on four pixels: (A - B) * C >> 7 (arithmetic) + D, clamped to 0..255.
            // |A - B| <= 255 and C <= 255, so 16-bit lanes hold both factors and mullo/mulhi give the
            // exact 32-bit product; the result (-508..763) saturates to 0..255 through the packs.
            const __m128i zero = _mm_setzero_si128();
            const __m128i byteMask = _mm_set1_epi32(0xFF);
            auto selectMasks = [](uint8_t sel, __m128i &source, __m128i &dest)
            {
                source = _mm_set1_epi32(sel == 0 ? -1 : 0);
                dest = _mm_set1_epi32(sel == 1 ? -1 : 0);
            };
            __m128i aS, aD, bS, bD, dS, dD;
            selectMasks(pipe.asel, aS, aD);
            selectMasks(pipe.bsel, bS, bD);
            selectMasks(pipe.dsel, dS, dD);
            auto pick = [](__m128i s, __m128i d, __m128i cs, __m128i cd)
            {
                return _mm_or_si128(_mm_and_si128(s, cs), _mm_and_si128(d, cd));
            };
            auto widen = [&](const uint8_t *p)
            {
                uint32_t word;
                std::memcpy(&word, p, sizeof(word));
                const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(word));
                return _mm_unpacklo_epi16(_mm_unpacklo_epi8(bytes, zero), zero);
            };
            const __m128i fixAlpha = _mm_set1_epi32(static_cast<int>(pipe.fix));
            for (; i + 4 <= n; i += 4)
            {
                const __m128i fb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(frameRaw + i));
                // Destination channels as the scalar loop sees them (RGB24 reads alpha as 0x80).
                const __m128i dr = _mm_and_si128(fb, byteMask);
                const __m128i dg = _mm_and_si128(_mm_srli_epi32(fb, 8), byteMask);
                const __m128i db = _mm_and_si128(_mm_srli_epi32(fb, 16), byteMask);
                const __m128i da = fpsm == GS_PSM_CT24 ? _mm_set1_epi32(0x80) : _mm_srli_epi32(fb, 24);
                const __m128i sr = widen(span.r + i);
                const __m128i sg = widen(span.g + i);
                const __m128i sb = widen(span.b + i);
                const __m128i sa = widen(span.a + i);
                const __m128i cAlpha = pipe.csel == 0 ? sa : pipe.csel == 1 ? da : fixAlpha;
                const __m128i alpha16 = _mm_packs_epi32(cAlpha, zero);
                auto channel = [&](__m128i cs, __m128i cd) -> uint32_t
                {
                    const __m128i a = pick(aS, aD, cs, cd);
                    const __m128i b = pick(bS, bD, cs, cd);
                    const __m128i d = pick(dS, dD, cs, cd);
                    const __m128i diff16 = _mm_packs_epi32(_mm_sub_epi32(a, b), zero);
                    const __m128i product = _mm_unpacklo_epi16(_mm_mullo_epi16(diff16, alpha16), _mm_mulhi_epi16(diff16, alpha16));
                    const __m128i v = _mm_add_epi32(_mm_srai_epi32(product, 7), d);
                    return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(v, zero), zero)));
                };
                const uint32_t r4 = channel(sr, dr);
                const uint32_t g4 = channel(sg, dg);
                const uint32_t b4 = channel(sb, db);
                std::memcpy(blendR + i, &r4, 4);
                std::memcpy(blendG + i, &g4, 4);
                std::memcpy(blendB + i, &b4, 4);
            }
        }
#endif
        for (; i < n; ++i)
        {
            if ((mask[i] & 8u) == 0u)
                continue;
            const u32 fbrgba = fpsm == GS_PSM_CT24 ? (frameRaw[i] | 0x80000000u) : frameRaw[i];
            const int dr = static_cast<int>(fbrgba & 0xFF);
            const int dg = static_cast<int>((fbrgba >> 8) & 0xFF);
            const int db = static_cast<int>((fbrgba >> 16) & 0xFF);
            const int da = static_cast<int>((fbrgba >> 24) & 0xFF);
            auto pickRGB = [](uint8_t sel, int cs, int cd) -> int
            {
                if (sel == 0)
                    return cs;
                if (sel == 1)
                    return cd;
                return 0;
            };
            const int a = span.a[i];
            const int cAlpha = (pipe.csel == 0) ? a : (pipe.csel == 1) ? da : pipe.fix;
            blendR[i] = clampU8(((pickRGB(pipe.asel, span.r[i], dr) - pickRGB(pipe.bsel, span.r[i], dr)) * cAlpha >> 7) + pickRGB(pipe.dsel, span.r[i], dr));
            blendG[i] = clampU8(((pickRGB(pipe.asel, span.g[i], dg) - pickRGB(pipe.bsel, span.g[i], dg)) * cAlpha >> 7) + pickRGB(pipe.dsel, span.g[i], dg));
            blendB[i] = clampU8(((pickRGB(pipe.asel, span.b[i], db) - pickRGB(pipe.bsel, span.b[i], db)) * cAlpha >> 7) + pickRGB(pipe.dsel, span.b[i], db));
        }
    }

    uint32_t written = 0u;
    const uint32_t ztestMethod = pipe.ztestMethod;
    const uint64_t spanBlendEnd = spanPhaseTimed ? rasterCycleNow() : 0u;
    if (spanPhaseTimed)
    {
        rasterPhaseCycles().spanBlend += spanBlendEnd - spanReadEnd;
        rasterPhaseCycles().spanStore -= spanBlendEnd; // starts negative; closed after the store loop
    }
    for (int i = 0; i < n; ++i)
    {
        if (mask[i] == 0u)
            continue;
        const bool writeRgb = (mask[i] & 1u) != 0u;
        const bool writeAlpha = (mask[i] & 2u) != 0u;
        const bool writeDepth = (mask[i] & 4u) != 0u;
        const bool writesFramebuffer = writeRgb || writeAlpha;
        const int x = span.x[i];
        const int z = span.z[i];
        uint8_t r = span.r[i], g = span.g[i], b = span.b[i], a = span.a[i];
        const bool preserveDestinationAlpha = writeRgb && !writeAlpha && fpsm == GS_PSM_CT32;
        const bool frmw = (mask[i] & 16u) != 0u;
        u32 rawFramebufferPixel = 0;
        u32 fbrgba = 0;
        if (frmw)
        {
            rawFramebufferPixel = frameRaw[i];
            fbrgba = rawFramebufferPixel;
            if (fpsm == GS_PSM_CT24)
                fbrgba |= 0x80000000u;
        }
        if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
            continue;
        bool zpass = false;
        switch (ztestMethod)
        {
        case 0:
            zpass = false;
            break;
        case 1:
            zpass = true;
            break;
        case 2:
            zpass = static_cast<uint32_t>(z) >= depthRaw[i];
            break;
        case 3:
            zpass = static_cast<uint32_t>(z) > depthRaw[i];
            break;
        }
        if (!zpass)
            continue;

        if (writesFramebuffer)
        {
            // The blend above only ran for pixels that actually blend (mask bit 3), so the framebuffer
            // read it depends on is only loaded for those pixels too.
            if ((mask[i] & 8u) != 0u)
            {
                r = blendR[i];
                g = blendG[i];
                b = blendB[i];
            }
            if (writeAlpha && pipe.fbaSetsAlpha)
                a = static_cast<uint8_t>(a | 0x80u);
            u32 pixel = pack32(r, g, b, a);
            if (ctx.frame.fbmsk != 0)
                pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
            if (preserveDestinationAlpha)
                pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
            uint8_t *framePixel = m_vram + frameOff[i];
            if (pipe.undo)
                RecordUndo(pipe, framePixel, x, y);
            writeTarget(fpsm, framePixel, pixel);
        }
        if (writeDepth && !ctx.zbuf.zmask)
        {
            uint8_t *depthPixel = m_vram + depthOff[i];
            if (pipe.undo)
                RecordUndo(pipe, depthPixel, x, y);
            writeTarget(zpsm, depthPixel, static_cast<uint32_t>(z));
        }
        ++written;
    }
    if (spanPhaseTimed)
        rasterPhaseCycles().spanStore += rasterCycleNow();
    return written;
}

GSCpuBackend::PixelPipeline GSCpuBackend::MakePixelPipeline(const GSDrawState &state, const RasterContext &raster)
{
    PixelPipeline pipe = MakePixelPipeline(state);
    pipe.undo = raster.undo;
    pipe.undoPages = raster.undoPages;
    pipe.primitive = raster.primitive;
    return pipe;
}

GSCpuBackend::PixelPipeline GSCpuBackend::MakePixelPipeline(const GSDrawState &state)
{
    const auto &ctx = state.context;
    PixelPipeline pipe{};
    pipe.state = &state;
    if (traceZUploadsEnabled())
        pipe.traceZUploadDraw = g_traceZUploadDraw.fetch_add(1u, std::memory_order_relaxed) + 1u;
    pipe.fge = state.prim.fge;
    pipe.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    pipe.fbw = std::max<u32>(ctx.frame.fbw, 1u);
    pipe.fpsm = ctx.frame.psm;
    pipe.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    pipe.zpsm = ctx.zbuf.psm;
    pipe.ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    // TEST.ZTE (bit 16) clear disables the depth test: every pixel passes, as on hardware and in
    // PCSX2 (which forces ZTST=ALWAYS when ZTE=0). Depth writes are masked too (GS::buildDrawBatch). The game's movie player draws its frame sprite
    // with TEST=0, which ZTST=NEVER alone would reject entirely (black FMVs).
    if (((ctx.test >> 16) & 1u) == 0u)
        pipe.ztestMethod = 1u;
    // The title's layers draw against a Z16S buffer the game never clears, so stale high depth
    // rejects alternating columns and produces the vertical black-bar comb. Testing them against an
    // implicit Z=0 (ALWAYS) is exactly what the old per-frame VRAM zero-fill achieved, but it is
    // deterministic under asynchronous GS threading, where that zero-fill races the raster workers.
    // 12705/13217/13233 are the title's logo/gradient blocks (they first appear with the title and
    // repeat 12x per frame); 10240 is the shared font, which passes already because it writes z=65535.
    // 12641 is the main-menu selection glow, drawn as a stack of full-texture triangles against the
    // same stale Z16S buffer; without the bypass it collapses into the vertical white-bar comb.
    if (titleZResetEnabled() && ctx.zbuf.psm == GS_PSM_Z16S && ctx.zbuf.zbp == 224u &&
        (ctx.tex0.tbp0 == 12641u || ctx.tex0.tbp0 == 12705u || ctx.tex0.tbp0 == 13217u ||
         ctx.tex0.tbp0 == 13233u))
        pipe.ztestMethod = 1u;
    pipe.destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u &&
                                         (pipe.fpsm == GS_PSM_CT32 || pipe.fpsm == GS_PSM_CT16 || pipe.fpsm == GS_PSM_CT16S);
    pipe.framebuffer16 = bitsPerPixel(pipe.fpsm) == 16;
    pipe.fbaSetsAlpha = (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24;
    const uint64_t alphaReg = ctx.alpha;
    pipe.asel = alphaReg & 3;
    pipe.bsel = (alphaReg >> 2) & 3;
    pipe.csel = (alphaReg >> 4) & 3;
    pipe.dsel = (alphaReg >> 6) & 3;
    pipe.fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);
    pipe.frameOffset = GSMem::TargetPixelOffset(pipe.fpsm);
    pipe.depthOffset = GSMem::TargetPixelOffset(pipe.zpsm);
    return pipe;
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

void GSCpuBackend::ExpandClut(const GSDrawState &state, uint32_t *rgba)
{
    const auto &tex = state.context.tex0;
    if (tex.cpsm == GS_PSM_CT32)
    {
        // LookupCLUT for a whole row of 16 at a time; 32-bit colours are taken as they are.
        const uint32_t base = (static_cast<uint32_t>(tex.csa) & 0x0Fu) << 4u;
        const bool fourBit = isFourBitIndexedPsm(tex.psm);
        for (uint32_t row = 0u; row < 256u; row += 16u)
        {
            const uint32_t at = fourBit ? base : (tex.csm == 0u && isEightBitIndexedPsm(tex.psm) ? std::min(row + base, 240u) : (row + base) & 0xFFu);
            const uint16_t *const low = m_clut.data() + at, *const high = low + 256u;
            for (uint32_t i = 0u; i < 16u; ++i)
                rgba[row + i] = static_cast<uint32_t>(low[i]) | (static_cast<uint32_t>(high[i]) << 16u);
        }
        return;
    }
    for (uint32_t index = 0; index < 256u; ++index)
        rgba[index] = LookupCLUT(state, static_cast<u8>(index), tex.cpsm, tex.csm, tex.csa, tex.psm);
}

GSCpuBackend::TextureSampler GSCpuBackend::MakeTextureSampler(const GSDrawState &state, GSMem::TexturePageCache &cache, const uint32_t *clut)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;
    TextureSampler sampler{};
    sampler.state = &state;
    sampler.psm = tex.psm;
    sampler.tbp0 = tex.tbp0;
    sampler.tbw = tex.tbw;
    sampler.texW = state.textureWidth;
    sampler.texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    sampler.wrapU = static_cast<uint8_t>(clamp & 0x3u);
    sampler.wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    sampler.minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    sampler.maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    sampler.minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    sampler.maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
    sampler.linear = state.linearFilter;
    sampler.cache = &cache;
    sampler.fetch = GSMem::TextureFetcher(tex.psm);
    sampler.fetchQuad = GSMem::TextureQuadFetcher(tex.psm);

    static const bool traceTitleFont = std::getenv("PS2X_TRACE_TITLE_FONT") != nullptr;
    if (tex.tbp0 == 10240u && traceTitleFont)
    {
        static std::atomic<uint32_t> titleFontDraws{0u};
        const uint32_t n = titleFontDraws.fetch_add(1u, std::memory_order_relaxed);
        if (n < 400u)
            std::fprintf(stderr,
                         "[title-font] draw=%u tbp0=%u tbw=%u psm=0x%x cbp=%u cpsm=0x%x csm=%u texW=%u texH=%u linear=%d clamp=0x%llx\n",
                         n, static_cast<unsigned>(tex.tbp0), static_cast<unsigned>(tex.tbw),
                         static_cast<unsigned>(tex.psm), static_cast<unsigned>(tex.cbp),
                         static_cast<unsigned>(tex.cpsm), static_cast<unsigned>(tex.csm),
                         static_cast<unsigned>(sampler.texW), static_cast<unsigned>(sampler.texH),
                         sampler.linear ? 1 : 0, static_cast<unsigned long long>(clamp));
    }

    if (clut && (isFourBitIndexedPsm(tex.psm) || isEightBitIndexedPsm(tex.psm)))
    {
        sampler.clut = clut;
    }
    else if (isFourBitIndexedPsm(tex.psm) || isEightBitIndexedPsm(tex.psm))
    {
        // LookupCLUT depends only on these inputs and m_clut; expanding all 256 indices once lets the
        // per-texel path index a table. Kept per thread so concurrent rasterizers never share it.
        struct ExpandedClut
        {
            uint64_t generation = UINT64_MAX;
            uint8_t cpsm = 0, csm = 0, csa = 0, psm = 0, ta0 = 0, ta1 = 0;
            bool aem = false;
            std::array<uint32_t, 256> rgba{};
        };
        thread_local ExpandedClut expanded;
        if (expanded.generation != m_clutGeneration || expanded.cpsm != tex.cpsm ||
            expanded.csm != tex.csm || expanded.csa != tex.csa || expanded.psm != tex.psm ||
            expanded.ta0 != state.texa.ta0 || expanded.ta1 != state.texa.ta1 || expanded.aem != state.texa.aem)
        {
            expanded.generation = m_clutGeneration;
            expanded.cpsm = tex.cpsm;
            expanded.csm = tex.csm;
            expanded.csa = tex.csa;
            expanded.psm = tex.psm;
            expanded.ta0 = state.texa.ta0;
            expanded.ta1 = state.texa.ta1;
            expanded.aem = state.texa.aem;
            ExpandClut(state, expanded.rgba.data());
        }
        sampler.clut = expanded.rgba.data();
    }
    return sampler;
}

uint32_t GSCpuBackend::SampleTexture(const TextureSampler &sampler, float s, float t, float q, uint16_t u, uint16_t v)
{
    const int texW = sampler.texW;
    const int texH = sampler.texH;

    float texUf, texVf;
    if (sampler.state->prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    return SampleTextureAxes(sampler,
                             PrepareTextureAxis(texUf, texW, sampler.wrapU, sampler.minU, sampler.maxU, sampler.linear),
                             PrepareTextureAxis(texVf, texH, sampler.wrapV, sampler.minV, sampler.maxV, sampler.linear));
}

GSCpuBackend::TextureAxis GSCpuBackend::PrepareTextureAxis(float coordinate, int size, uint8_t mode, uint16_t regionMin, uint16_t regionMax, bool linear)
{
    TextureAxis axis{};
    if (!linear)
    {
        axis.c0 = wrapTextureCoordinate(static_cast<int>(coordinate), size, mode, regionMin, regionMax);
        return axis;
    }
    const float sample = coordinate - 0.5f;
    // floor without the CRT call; same result as static_cast<int>(std::floor(sample)) for every input
    // (the INT_MIN guard keeps out-of-range values at the conversion's INT_MIN).
    int c0 = static_cast<int>(sample);
    if (c0 != INT_MIN && static_cast<float>(c0) > sample)
        --c0;
    axis.frac = sample - static_cast<float>(c0);
    axis.c0 = wrapTextureCoordinate(c0, size, mode, regionMin, regionMax);
    axis.c1 = wrapTextureCoordinate(c0 + 1, size, mode, regionMin, regionMax);
    return axis;
}

PS2_GS_ALWAYS_INLINE uint32_t GSCpuBackend::SampleTexel(const TextureSampler &sampler, int u, int v)
{
    return ConvertTexel(sampler, sampler.fetch(*sampler.cache, m_vram, sampler.tbp0, sampler.tbw, static_cast<u32>(u), static_cast<u32>(v)));
}

PS2_GS_ALWAYS_INLINE uint32_t GSCpuBackend::ConvertTexel(const TextureSampler &sampler, uint32_t out)
{
    if (sampler.clut)
        return sampler.clut[static_cast<u8>(out)];

    switch (sampler.psm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        return applyTexa(sampler.state->texa, static_cast<uint8_t>(sampler.psm), out);
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return applyTexa(sampler.state->texa, static_cast<uint8_t>(sampler.psm), Rgba5551ToRgba8888(out));
    }

    return 0xFFFF00FFu;
}

namespace
{
    // Read once at startup: SampleTextureAxes runs per texel, where function-local statics cost a guard each.
    const bool g_traceTexelSamples = std::getenv("PS2X_TRACE_GS_TEXEL_SAMPLES") != nullptr;
    const char *const g_dumpTexturePrefix = std::getenv("PS2X_DUMP_GS_TEXTURE_PREFIX");
}

// Per texel: fetch, palette/TEXA conversion and bilinear weights, nothing else. The trace and dump
// diagnostics live in SampleTextureAxesTraced, whose stack frame (arrays, strings, a /GS cookie) every
// texel paid for while they were inline here.
PS2_GS_ALWAYS_INLINE uint32_t GSCpuBackend::SampleTextureAxes(const TextureSampler &sampler, const TextureAxis &u, const TextureAxis &v)
{
    if (g_traceTexelSamples || g_dumpTexturePrefix != nullptr)
        return SampleTextureAxesTraced(sampler, u, v);
    if (!sampler.linear)
        return ConvertTexel(sampler, sampler.fetch(*sampler.cache, m_vram, sampler.tbp0, sampler.tbw,
                                                   static_cast<u32>(u.c0), static_cast<u32>(v.c0)));
    const float fx = u.frac;
    const float fy = v.frac;
    uint32_t quad[4];
    sampler.fetchQuad(*sampler.cache, m_vram, sampler.tbp0, sampler.tbw, static_cast<u32>(u.c0), static_cast<u32>(u.c1),
                      static_cast<u32>(v.c0), static_cast<u32>(v.c1), quad);
    const uint32_t c00 = ConvertTexel(sampler, quad[0]);
    const uint32_t c10 = ConvertTexel(sampler, quad[1]);
    const uint32_t c01 = ConvertTexel(sampler, quad[2]);
    const uint32_t c11 = ConvertTexel(sampler, quad[3]);
    if (fx >= 0.0f && fx <= 1.0f && fy >= 0.0f && fy <= 1.0f)
        return lerpTexels(c00, c10, c01, c11, fx, fy);
    uint32_t out = 0u;
    for (uint32_t shift = 0u; shift < 32u; shift += 8u)
        out |= static_cast<uint32_t>(lerpChannel(static_cast<uint8_t>(c00 >> shift), static_cast<uint8_t>(c10 >> shift),
                                                 static_cast<uint8_t>(c01 >> shift), static_cast<uint8_t>(c11 >> shift), fx, fy))
               << shift;
    return out;
}

PS2_GS_NOINLINE uint32_t GSCpuBackend::SampleTextureAxesTraced(const TextureSampler &sampler, const TextureAxis &u, const TextureAxis &v)
{
    const bool traceSamples = g_traceTexelSamples;
    static std::atomic<uint32_t> trace3584Count{0u};
    static std::atomic<uint32_t> trace7168Count{0u};
    static std::atomic<uint32_t> trace12705Count{0u};
    static std::atomic<uint32_t> trace10240Count{0u};
    const auto trace = [&](const uint32_t *raw, const uint32_t *rgba, uint32_t count)
    {
        const bool traceTarget = sampler.tbp0 == 3584u || sampler.tbp0 == 7168u ||
                                 (sampler.psm == GS_PSM_T8 &&
                                  (sampler.tbp0 == 12705u || sampler.tbp0 == 10240u));
        if (!traceSamples || !traceTarget)
            return;
        if (u.c0 % 64 != 0 || v.c0 % 32 != 0)
            return;
        std::atomic<uint32_t> &sampleCount =
            sampler.tbp0 == 3584u   ? trace3584Count
            : sampler.tbp0 == 7168u ? trace7168Count
            : sampler.tbp0 == 12705u ? trace12705Count
                                    : trace10240Count;
        const uint32_t index = sampleCount.fetch_add(1u, std::memory_order_relaxed);
        if (index >= 256u)
            return;
        uint32_t live[4]{};
        GSMem::TexturePageCache freshCache;
        live[0] = GSMem::ReadTexture(freshCache, m_vram, static_cast<uint32_t>(sampler.psm),
                                     sampler.tbp0, sampler.tbw, static_cast<uint32_t>(u.c0),
                                     static_cast<uint32_t>(v.c0));
        if (count > 1u)
        {
            live[1] = GSMem::ReadTexture(freshCache, m_vram, static_cast<uint32_t>(sampler.psm),
                                         sampler.tbp0, sampler.tbw, static_cast<uint32_t>(u.c1),
                                         static_cast<uint32_t>(v.c0));
            live[2] = GSMem::ReadTexture(freshCache, m_vram, static_cast<uint32_t>(sampler.psm),
                                         sampler.tbp0, sampler.tbw, static_cast<uint32_t>(u.c0),
                                         static_cast<uint32_t>(v.c1));
            live[3] = GSMem::ReadTexture(freshCache, m_vram, static_cast<uint32_t>(sampler.psm),
                                         sampler.tbp0, sampler.tbw, static_cast<uint32_t>(u.c1),
                                         static_cast<uint32_t>(v.c1));
        }
        std::fprintf(stderr,
                     "[gs:texsample] idx=%u tbp0=%u psm=0x%x tbw=%u linear=%u "
                     "u=(%d,%d,%.3f) v=(%d,%d,%.3f) raw=%08x,%08x,%08x,%08x "
                     "live=%08x,%08x,%08x,%08x rgba=%08x,%08x,%08x,%08x\n",
                     index, sampler.tbp0, static_cast<unsigned int>(sampler.psm), sampler.tbw,
                     sampler.linear ? 1u : 0u, u.c0, u.c1, u.frac, v.c0, v.c1, v.frac,
                     raw[0], count > 1u ? raw[1] : 0u, count > 2u ? raw[2] : 0u, count > 3u ? raw[3] : 0u,
                     live[0], live[1], live[2], live[3],
                     rgba[0], count > 1u ? rgba[1] : 0u, count > 2u ? rgba[2] : 0u, count > 3u ? rgba[3] : 0u);
    };

    const char *const dumpTexturePrefix = g_dumpTexturePrefix;
    if (dumpTexturePrefix &&
        (sampler.psm == GS_PSM_T8 || (sampler.psm == GS_PSM_CT16 && sampler.tbp0 == 7168u)))
    {
        uint32_t dumpBit = 0u;
        switch (sampler.tbp0)
        {
        case 12705u: dumpBit = 1u << 0u; break;
        case 10240u: dumpBit = 1u << 1u; break;
        case 12129u: dumpBit = 1u << 2u; break;
        case 12385u: dumpBit = 1u << 3u; break;
        case 12641u: dumpBit = 1u << 4u; break;
        case 12897u: dumpBit = 1u << 5u; break;
        case 13233u: dumpBit = 1u << 6u; break;
        case 7168u: dumpBit = 1u << 7u; break;
        default: break;
        }
        const auto dumpTexture = [&](const std::string &path)
        {
            std::ofstream colorFile(path + ".ppm", std::ios::binary);
            std::ofstream alphaFile(path + "_alpha.pgm", std::ios::binary);
            std::ofstream rawFile(path + "_raw16.bin", std::ios::binary);
            if (!colorFile || !alphaFile || !rawFile || sampler.texW <= 0 || sampler.texH <= 0 ||
                sampler.texW > 1024 || sampler.texH > 1024)
            {
                std::fprintf(stderr, "[gs:texture-dump] failed path=%s size=%dx%d\n",
                             path.c_str(), sampler.texW, sampler.texH);
                return;
            }
            std::fprintf(stderr, "[gs:texture-dump] texa ta0=0x%02x aem=%u ta1=0x%02x\n",
                         sampler.state->texa.ta0, sampler.state->texa.aem ? 1u : 0u,
                         sampler.state->texa.ta1);
            colorFile << "P6\n" << sampler.texW << " " << sampler.texH << "\n255\n";
            alphaFile << "P5\n" << sampler.texW << " " << sampler.texH << "\n255\n";
            GSMem::TexturePageCache dumpCache;
            for (int y = 0; y < sampler.texH; ++y)
            {
                for (int x = 0; x < sampler.texW; ++x)
                {
                    const uint32_t raw = GSMem::ReadTexture(dumpCache, m_vram,
                                                            static_cast<uint32_t>(sampler.psm),
                                                            sampler.tbp0, sampler.tbw,
                                                            static_cast<uint32_t>(x),
                                                            static_cast<uint32_t>(y));
                    const uint32_t rgba = ConvertTexel(sampler, raw);
                    const char rgb[3] = {
                        static_cast<char>(rgba & 0xFFu),
                        static_cast<char>((rgba >> 8u) & 0xFFu),
                        static_cast<char>((rgba >> 16u) & 0xFFu)};
                    const char alpha = static_cast<char>((rgba >> 24u) & 0xFFu);
                    const uint16_t raw16 = static_cast<uint16_t>(raw & 0xFFFFu);
                    colorFile.write(rgb, sizeof(rgb));
                    alphaFile.write(&alpha, sizeof(alpha));
                    rawFile.write(reinterpret_cast<const char *>(&raw16), sizeof(raw16));
                }
            }
            if (!colorFile || !alphaFile || !rawFile)
                std::fprintf(stderr, "[gs:texture-dump] write failed path=%s\n", path.c_str());
            else
                std::fprintf(stderr, "[gs:texture-dump] saved path=%s size=%dx%d\n",
                             path.c_str(), sampler.texW, sampler.texH);
        };

        static std::atomic<uint32_t> dumpedTextureMask{0u};
        if (dumpBit != 0u && (dumpedTextureMask.load(std::memory_order_relaxed) & dumpBit) == 0u &&
            (dumpedTextureMask.fetch_or(dumpBit, std::memory_order_relaxed) & dumpBit) == 0u)
        {
            dumpTexture(std::string(dumpTexturePrefix) + "_" + std::to_string(sampler.tbp0));
        }

        if (sampler.tbp0 == 7168u)
        {
            static const auto lateDumpStart = std::chrono::steady_clock::now();
            static std::atomic<uint32_t> lateDumpStage{0u};
            const double lateSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - lateDumpStart).count();
            const uint32_t stage =
                lateSeconds >= 24.0 ? 3u : lateSeconds >= 16.0 ? 2u : lateSeconds >= 8.0 ? 1u : 0u;
            if (stage != 0u && stage > lateDumpStage.load(std::memory_order_relaxed))
            {
                const uint32_t previous = lateDumpStage.exchange(stage, std::memory_order_relaxed);
                if (stage > previous)
                {
                    dumpTexture(std::string(dumpTexturePrefix) + "_" + std::to_string(sampler.tbp0) +
                                "_t" + std::to_string(stage * 8u));
                }
            }
        }
    }

    if (!sampler.linear)
    {
        const uint32_t raw = sampler.fetch(*sampler.cache, m_vram, sampler.tbp0, sampler.tbw,
                                           static_cast<u32>(u.c0), static_cast<u32>(v.c0));
        const uint32_t rgba = ConvertTexel(sampler, raw);
        const uint32_t rawSamples[4] = {raw, 0u, 0u, 0u};
        const uint32_t rgbaSamples[4] = {rgba, 0u, 0u, 0u};
        trace(rawSamples, rgbaSamples, 1u);
        return rgba;
    }

    const float fx = u.frac;
    const float fy = v.frac;
    uint32_t quad[4];
    sampler.fetchQuad(*sampler.cache, m_vram, sampler.tbp0, sampler.tbw, static_cast<u32>(u.c0), static_cast<u32>(u.c1),
                      static_cast<u32>(v.c0), static_cast<u32>(v.c1), quad);
    const uint32_t c00 = ConvertTexel(sampler, quad[0]);
    const uint32_t c10 = ConvertTexel(sampler, quad[1]);
    const uint32_t c01 = ConvertTexel(sampler, quad[2]);
    const uint32_t c11 = ConvertTexel(sampler, quad[3]);
    const uint32_t rgbaSamples[4] = {c00, c10, c01, c11};
    trace(quad, rgbaSamples, 4u);
    if (fx >= 0.0f && fx <= 1.0f && fy >= 0.0f && fy <= 1.0f)
        return lerpTexels(c00, c10, c01, c11, fx, fy);

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch, const RasterContext &raster)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    // Texel coordinates at the corners, then the GS's own edges (alignSpriteAxis).
    float u0f = 0.0f, v0f = 0.0f, u1f = 0.0f, v1f = 0.0f;
    if (state.prim.tme)
    {
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(state.textureWidth);
            v0f = (v0.t / q0) * static_cast<float>(state.textureHeight);
            u1f = (v1.s / q1) * static_cast<float>(state.textureWidth);
            v1f = (v1.t / q1) * static_cast<float>(state.textureHeight);
        }
    }
    alignSprite(state, v0, v1, x0, y0, x1, y1, u0f, v0f, u1f, v1f);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);
    if (raster.firstRow(drawY0) > raster.lastRow(drawY1))
        return;

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;
    uint64_t writtenPixels = 0u;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        // Texel coordinates depend only on the column or the row, so wrap them once per axis
        // with exactly the arithmetic SampleTexture applies to each pixel.
        const uint64_t clamp = ctx.clamp;
        const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
        const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
        const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
        const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
        const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
        const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
        auto axisCoordinate = [&](float texF, int size) -> float
        {
            if (state.prim.fst) { return texF; }
            const float normalized = texF / static_cast<float>(size);
            const float invQ = 1.0f / fabsQ(1.0f);
            return normalized * invQ * static_cast<float>(size);
        };

        thread_local std::vector<TextureAxis> columns;
        columns.resize(static_cast<size_t>(drawX1 - drawX0 + 1));
        for (int x = drawX0; x <= drawX1; ++x)
        {
            float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
            float texUf = u0f + (u1f - u0f) * tx;
            columns[static_cast<size_t>(x - drawX0)] =
                PrepareTextureAxis(axisCoordinate(texUf, texW), texW, wrapU, minU, maxU, state.linearFilter);
        }

        const PixelPipeline pipe = MakePixelPipeline(state, raster);
        const TextureSampler sampler = MakeTextureSampler(state, *raster.cache, raster.clut);
        for (int y = raster.firstRow(drawY0); y <= raster.lastRow(drawY1); ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;
            const TextureAxis row = PrepareTextureAxis(axisCoordinate(texVf, texH), texH, wrapV, minV, maxV, state.linearFilter);

            if (raster.batched)
            {
                // As for batched triangles: a chunk is sampled, then written as one span.
                auto writeRow = [&](auto frameFormat, auto depthFormat)
                {
                    constexpr uint32_t kFrame = decltype(frameFormat)::value;
                    constexpr uint32_t kDepth = decltype(depthFormat)::value;
                    SpanPixels span;
                    for (int chunkX = drawX0; chunkX <= drawX1; chunkX += SpanPixels::kMax)
                    {
                        const int count = std::min(SpanPixels::kMax, drawX1 - chunkX + 1);
                        uint32_t texels[SpanPixels::kMax];
                        for (int i = 0; i < count; ++i)
                        {
                            const int x = chunkX + i;
                            raster.beginSample(y, x);
                            texels[i] = SampleTextureAxes(sampler, columns[static_cast<size_t>(x - drawX0)], row);
                            raster.sampled(y, x);
                        }
                        span.count = count;
                        for (int i = 0; i < count; ++i)
                        {
                            const uint32_t texel = texels[i];
                            const TextureCombineResult color = combineTexture(tex, r, g, b, a,
                                                                              static_cast<uint8_t>(texel & 0xFF), static_cast<uint8_t>((texel >> 8) & 0xFF),
                                                                              static_cast<uint8_t>((texel >> 16) & 0xFF), static_cast<uint8_t>((texel >> 24) & 0xFF));
                            traceScanlinePixel(chunkX + i, y, ctx.tex0.tbp0, texel, color.r, color.g, color.b, color.a, "sprite-batched");
                            if constexpr (kFrame != kAnyTarget && kDepth != kAnyTarget)
                            {
                                span.x[i] = chunkX + i;
                                span.z[i] = static_cast<int>(z1);
                                span.r[i] = color.r;
                                span.g[i] = color.g;
                                span.b[i] = color.b;
                                span.a[i] = color.a;
                                span.fog[i] = v1.fog;
                            }
                            else
                            {
                                writtenPixels += WritePixelFor<kFrame, kDepth>(pipe, chunkX + i, y, z1, color.r, color.g, color.b, color.a, v1.fog) ? 1u : 0u;
                            }
                        }
                        if constexpr (kFrame != kAnyTarget && kDepth != kAnyTarget)
                            writtenPixels += WriteSpanFor<kFrame, kDepth>(pipe, y, span);
                    }
                };
                dispatchTargetFormats(pipe.fpsm, pipe.zpsm, writeRow);
                continue;
            }

            for (int x = drawX0; x <= drawX1; ++x)
            {
                raster.beginSample(y, x);
                const uint32_t texel = SampleTextureAxes(sampler, columns[static_cast<size_t>(x - drawX0)], row);
                raster.sampled(y, x);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                traceScanlinePixel(x, y, ctx.tex0.tbp0, texel, color.r, color.g, color.b, color.a, "sprite-serial");
                writtenPixels += WritePixel(pipe, x, y, z1, color.r, color.g, color.b, color.a, v1.fog) ? 1u : 0u;
            }
        }
    }
    else
    {
        const PixelPipeline pipe = MakePixelPipeline(state, raster);
        for (int y = raster.firstRow(drawY0); y <= raster.lastRow(drawY1); ++y)
        {
            for (int x = drawX0; x <= drawX1; ++x)
                writtenPixels += WritePixel(pipe, x, y, z1, r, g, b, a, v1.fog) ? 1u : 0u;
        }
    }
    if (raster.stats)
    {
        const uint64_t box = static_cast<uint64_t>(raster.lastRow(drawY1) - raster.firstRow(drawY0) + 1) *
                             static_cast<uint64_t>(drawX1 - drawX0 + 1);
        raster.stats->boxPixels += box;
        raster.stats->insidePixels += box;
        raster.stats->writtenPixels += writtenPixels;
        if (state.prim.tme)
            raster.stats->texSamples += box;
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch, const RasterContext &raster)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    // Pairwise min/max: the initializer-list overloads call the out-of-line vectorized
    // min_element/max_element, which cost ~8% of a raster worker per triangle per band.
    int minX = static_cast<int>(std::floor(std::min(fx0, std::min(fx1, fx2))));
    int maxX = static_cast<int>(std::ceil(std::max(fx0, std::max(fx1, fx2))));
    int minY = static_cast<int>(std::floor(std::min(fy0, std::min(fy1, fy2))));
    int maxY = static_cast<int>(std::ceil(std::max(fy0, std::max(fy1, fy2))));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
    if (raster.firstRow(minY) > raster.lastRow(maxY))
        return;
    const PixelPipeline pipe = MakePixelPipeline(state, raster);
    const TextureSampler sampler = state.prim.tme ? MakeTextureSampler(state, *raster.cache, raster.clut) : TextureSampler{};

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    // Each weight is linear in px along a row. Solving the three edge tests in double, widened by more than
    // the float evaluation can be off, bounds the columns worth testing; the exact per-pixel test below still
    // decides coverage, so the drawn pixels are unchanged while most of the bounding box is skipped.
    struct EdgeBound
    {
        double a = 0.0;   // weight change per pixel
        double b = 0.0;   // weight at px = 0 for the current row
        double err = 0.0; // bound on the float evaluation error of the weight
    };
    const double scale = static_cast<double>(winding) * static_cast<double>(invAbsDenom);
    const double extentX = static_cast<double>(std::max(std::fabs(static_cast<double>(minX) - fx2), std::fabs(static_cast<double>(maxX) + 1.0 - fx2)));
    auto rowEdge = [&](double A, double B, double py) -> EdgeBound
    {
        const double C = B * (py - fy2);
        EdgeBound edge;
        edge.a = A * scale;
        edge.b = (C - A * fx2) * scale;
        edge.err = (std::fabs(A) * extentX + std::fabs(C) + 1.0) * 1.0e-6 * std::fabs(scale) + 1.0e-6;
        return edge;
    };
    // Narrows [lo, hi] to the columns where a*px + b >= -eps could hold, px = x + 0.5.
    auto clipToEdge = [&](const EdgeBound &edge, int &lo, int &hi)
    {
        const double threshold = -static_cast<double>(kEdgeEpsilon) - edge.err - edge.b;
        if (std::fabs(edge.a) < 1.0e-12)
        {
            if (threshold > 0.0)
                hi = lo - 1;
            return;
        }
        const double boundary = threshold / edge.a - 0.5;
        if (!(std::fabs(boundary) < 1.0e9))
        {
            // Beyond any column: the whole row is on one side of this edge.
            if ((edge.a > 0.0) == (boundary > 0.0))
                hi = lo - 1;
            return;
        }
        const double margin = 2.0;
        if (edge.a > 0.0)
            lo = std::max(lo, static_cast<int>(std::floor(boundary - margin)));
        else
            hi = std::min(hi, static_cast<int>(std::ceil(boundary + margin)));
    };

    uint64_t insidePixels = 0u;
    uint64_t writtenPixels = 0u;
    uint64_t testedPixels = 0u;
    for (int y = raster.firstRow(minY); y <= raster.lastRow(maxY); ++y)
    {
        float py = static_cast<float>(y) + 0.5f;
        int spanX0 = minX;
        int spanX1 = maxX;
        {
            const double pyd = static_cast<double>(py);
            const EdgeBound e0 = rowEdge(static_cast<double>(fy1 - fy2), static_cast<double>(fx2 - fx1), pyd);
            const EdgeBound e1 = rowEdge(static_cast<double>(fy2 - fy0), static_cast<double>(fx0 - fx2), pyd);
            EdgeBound e2;
            e2.a = -(e0.a + e1.a);
            e2.b = 1.0 - e0.b - e1.b;
            e2.err = e0.err + e1.err + 1.0e-6;
            clipToEdge(e0, spanX0, spanX1);
            clipToEdge(e1, spanX0, spanX1);
            clipToEdge(e2, spanX0, spanX1);
        }
        if (spanX0 > spanX1)
            continue;
        testedPixels += static_cast<uint64_t>(spanX1 - spanX0 + 1);
        if (raster.batched)
        {
            // Untextured primitives take this path too (no texture stage), so their pixels also reach the
            // span writer instead of WritePixel one at a time; Mark of Kri interleaves untextured strips with
            // its textured geometry.
            const bool textured = state.prim.tme;
            // Pixel by pixel, every texel waits on its own interpolation, division and fetch, and the write
            // waits on the texel: one long dependency chain per pixel. Running each stage over a chunk of the
            // row lets independent pixels overlap. Batched primitives never sample anything their batch's
            // writes change, so sampling a chunk before writing it reads the same texels, in the same order.
            constexpr int kChunk = 32;
            int xs[kChunk];
            float w0s[kChunk];
            float w1s[kChunk];
            float w2s[kChunk];
            uint32_t texels[kChunk];
            TextureAxis axesU[kChunk];
            TextureAxis axesV[kChunk];
            for (int chunkX = spanX0; chunkX <= spanX1; chunkX += kChunk)
            {
                const int chunkEnd = std::min(spanX1, chunkX + kChunk - 1);
                int count = 0;
                int x = chunkX;
#if defined(_M_X64) || defined(__SSE2__)
                {
                    // Four pixels per step: every lane performs the scalar loop's float operations in the same
                    // order (no contraction), so the weights and the inside test come out bit for bit the same.
                    const float rowB0 = (fx2 - fx1) * (py - fy2);
                    const float rowB1 = (fx0 - fx2) * (py - fy2);
                    const __m128 eA0 = _mm_set1_ps(fy1 - fy2);
                    const __m128 eB0 = _mm_set1_ps(rowB0);
                    const __m128 eA1 = _mm_set1_ps(fy2 - fy0);
                    const __m128 eB1 = _mm_set1_ps(rowB1);
                    const __m128 wind = _mm_set1_ps(winding);
                    const __m128 inv = _mm_set1_ps(invAbsDenom);
                    const __m128 one = _mm_set1_ps(1.0f);
                    const __m128 negEps = _mm_set1_ps(-kEdgeEpsilon);
                    const __m128 half = _mm_set1_ps(0.5f);
                    const __m128 fx2v = _mm_set1_ps(fx2);
                    const __m128i lane = _mm_setr_epi32(0, 1, 2, 3);
                    for (; x + 3 <= chunkEnd; x += 4)
                    {
                        const __m128 px = _mm_add_ps(_mm_cvtepi32_ps(_mm_add_epi32(_mm_set1_epi32(x), lane)), half);
                        const __m128 dx = _mm_sub_ps(px, fx2v);
                        const __m128 w0 = _mm_mul_ps(_mm_mul_ps(_mm_add_ps(_mm_mul_ps(eA0, dx), eB0), wind), inv);
                        const __m128 w1 = _mm_mul_ps(_mm_mul_ps(_mm_add_ps(_mm_mul_ps(eA1, dx), eB1), wind), inv);
                        const __m128 w2 = _mm_sub_ps(_mm_sub_ps(one, w0), w1);
                        const int outside = _mm_movemask_ps(
                            _mm_or_ps(_mm_or_ps(_mm_cmplt_ps(w0, negEps), _mm_cmplt_ps(w1, negEps)), _mm_cmplt_ps(w2, negEps)));
                        if (outside == 0xF)
                            continue;
                        alignas(16) float l0[4];
                        alignas(16) float l1[4];
                        alignas(16) float l2[4];
                        _mm_store_ps(l0, w0);
                        _mm_store_ps(l1, w1);
                        _mm_store_ps(l2, w2);
                        for (int j = 0; j < 4; ++j)
                        {
                            xs[count] = x + j;
                            w0s[count] = l0[j];
                            w1s[count] = l1[j];
                            w2s[count] = l2[j];
                            count += ((outside >> j) & 1) ? 0 : 1;
                        }
                    }
                }
#endif
                for (; x <= chunkEnd; ++x)
                {
                    float px = static_cast<float>(x) + 0.5f;
                    float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
                    float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
                    float w2 = 1.0f - w0 - w1;
                    xs[count] = x;
                    w0s[count] = w0;
                    w1s[count] = w1;
                    w2s[count] = w2;
                    count += (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon) ? 0 : 1;
                }
                insidePixels += static_cast<uint64_t>(count);
                // Texel coordinates exactly as SampleTexture derives them.
                const float texWf = static_cast<float>(sampler.texW);
                const float texHf = static_cast<float>(sampler.texH);
                const bool phaseTimed = gsStatsEnabled();
                const uint64_t stageStart = phaseTimed ? rasterCycleNow() : 0u;
                int stagedFrom = 0;
#if defined(_M_X64) || defined(__SSE2__)
                if (textured && !state.prim.fst)
                {
                    // Perspective texel coordinates four pixels at a time, the scalar expressions' operations
                    // in the same order; the wrap/clamp per axis stays scalar below.
                    const __m128 s0 = _mm_set1_ps(v0.s), s1 = _mm_set1_ps(v1.s), s2 = _mm_set1_ps(v2.s);
                    const __m128 t0 = _mm_set1_ps(v0.t), t1 = _mm_set1_ps(v1.t), t2 = _mm_set1_ps(v2.t);
                    const __m128 q0 = _mm_set1_ps(v0.q), q1 = _mm_set1_ps(v1.q), q2 = _mm_set1_ps(v2.q);
                    const __m128 texWv = _mm_set1_ps(texWf), texHv = _mm_set1_ps(texHf);
                    const __m128 oneV = _mm_set1_ps(1.0f);
                    const __m128 tinyQ = _mm_set1_ps(1.0e-8f);
                    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
                    alignas(16) float us[4];
                    alignas(16) float vs[4];
                    for (; stagedFrom + 4 <= count; stagedFrom += 4)
                    {
                        const __m128 w0 = _mm_loadu_ps(w0s + stagedFrom);
                        const __m128 w1 = _mm_loadu_ps(w1s + stagedFrom);
                        const __m128 w2 = _mm_loadu_ps(w2s + stagedFrom);
                        const __m128 is = _mm_add_ps(_mm_add_ps(_mm_mul_ps(s0, w0), _mm_mul_ps(s1, w1)), _mm_mul_ps(s2, w2));
                        const __m128 it = _mm_add_ps(_mm_add_ps(_mm_mul_ps(t0, w0), _mm_mul_ps(t1, w1)), _mm_mul_ps(t2, w2));
                        const __m128 iq = _mm_add_ps(_mm_add_ps(_mm_mul_ps(q0, w0), _mm_mul_ps(q1, w1)), _mm_mul_ps(q2, w2));
                        // fabsQ: q itself when |q| > 1e-8, else 1 (a NaN compares false and takes 1 too).
                        const __m128 big = _mm_cmpgt_ps(_mm_and_ps(iq, absMask), tinyQ);
                        const __m128 q = _mm_or_ps(_mm_and_ps(big, iq), _mm_andnot_ps(big, oneV));
                        const __m128 invQ = _mm_div_ps(oneV, q);
                        _mm_store_ps(us, _mm_mul_ps(_mm_mul_ps(is, invQ), texWv));
                        _mm_store_ps(vs, _mm_mul_ps(_mm_mul_ps(it, invQ), texHv));
                        for (int j = 0; j < 4; ++j)
                        {
                            axesU[stagedFrom + j] = PrepareTextureAxis(us[j], sampler.texW, sampler.wrapU, sampler.minU, sampler.maxU, sampler.linear);
                            axesV[stagedFrom + j] = PrepareTextureAxis(vs[j], sampler.texH, sampler.wrapV, sampler.minV, sampler.maxV, sampler.linear);
                        }
                    }
                }
#endif
                for (int i = stagedFrom; textured && i < count; ++i)
                {
                    const float w0 = w0s[i], w1 = w1s[i], w2 = w2s[i];
                    float texUf, texVf;
                    if (state.prim.fst)
                    {
                        const uint16_t iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                        const uint16_t iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                        texUf = static_cast<float>(iu) / 16.0f;
                        texVf = static_cast<float>(iv) / 16.0f;
                    }
                    else
                    {
                        const float is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                        const float it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                        const float iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                        const float invQ = 1.0f / fabsQ(iq);
                        texUf = is * invQ * texWf;
                        texVf = it * invQ * texHf;
                    }
                    axesU[i] = PrepareTextureAxis(texUf, sampler.texW, sampler.wrapU, sampler.minU, sampler.maxU, sampler.linear);
                    axesV[i] = PrepareTextureAxis(texVf, sampler.texH, sampler.wrapV, sampler.minV, sampler.maxV, sampler.linear);
                }
                const uint64_t texStart = phaseTimed ? rasterCycleNow() : 0u;
                for (int i = 0; textured && i < count; ++i)
                {
                    raster.beginSample(y, xs[i]);
                    texels[i] = SampleTextureAxes(sampler, axesU[i], axesV[i]);
                    raster.sampled(y, xs[i]);
                }
                const uint64_t texEnd = phaseTimed ? rasterCycleNow() : 0u;
                if (phaseTimed)
                {
                    RasterPhaseCycles &cycles = rasterPhaseCycles();
                    cycles.stage += texStart - stageStart;
                    cycles.tex += texEnd - texStart;
                }
                auto writeChunk = [&](auto frameFormat, auto depthFormat)
                {
                constexpr uint32_t kFrame = decltype(frameFormat)::value;
                constexpr uint32_t kDepth = decltype(depthFormat)::value;
                constexpr bool staged = kFrame != kAnyTarget && kDepth != kAnyTarget;
                SpanPixels span;
                span.count = 0;
#if defined(_M_X64) || defined(__SSE2__)
                const __m128 shade0 = _mm_setr_ps(v0.r, v0.g, v0.b, v0.a);
                const __m128 shade1 = _mm_setr_ps(v1.r, v1.g, v1.b, v1.a);
                const __m128 shade2 = _mm_setr_ps(v2.r, v2.g, v2.b, v2.a);
#endif
                for (int i = 0; i < count; ++i)
                {
                    const float w0 = w0s[i], w1 = w1s[i], w2 = w2s[i];
                    const double z = v0.z * w0 + v1.z * w1 + v2.z * w2;
                    uint8_t r, g, b, a;
                    if (state.prim.iip)
                    {
#if defined(_M_X64) || defined(__SSE2__)
                        // The four channels of v0.c * w0 + v1.c * w1 + v2.c * w2 at once: same float
                        // operations in the same order, truncation, then the 0..255 clamp via saturating packs.
                        const __m128 sum = _mm_add_ps(_mm_add_ps(_mm_mul_ps(shade0, _mm_set1_ps(w0)), _mm_mul_ps(shade1, _mm_set1_ps(w1))),
                                                      _mm_mul_ps(shade2, _mm_set1_ps(w2)));
                        const __m128i ints = _mm_cvttps_epi32(sum);
                        const __m128i words = _mm_packs_epi32(ints, ints);
                        const uint32_t rgba = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(words, words)));
                        r = static_cast<uint8_t>(rgba);
                        g = static_cast<uint8_t>(rgba >> 8);
                        b = static_cast<uint8_t>(rgba >> 16);
                        a = static_cast<uint8_t>(rgba >> 24);
#else
                        r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                        g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                        b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                        a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
#endif
                    }
                    else
                    {
                        r = v2.r;
                        g = v2.g;
                        b = v2.b;
                        a = v2.a;
                    }
                    const uint32_t texel = textured ? texels[i] : 0u;
                    const TextureCombineResult color =
                        textured ? combineTexture(ctx.tex0, r, g, b, a, static_cast<uint8_t>(texel & 0xFF), static_cast<uint8_t>((texel >> 8) & 0xFF),
                                                  static_cast<uint8_t>((texel >> 16) & 0xFF), static_cast<uint8_t>((texel >> 24) & 0xFF))
                                 : TextureCombineResult{r, g, b, a};
                    traceScanlinePixel(xs[i], y, ctx.tex0.tbp0, texel, color.r, color.g, color.b, color.a, "tri-batched");
                    const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
                    if constexpr (staged)
                    {
                        const int k = span.count++;
                        span.x[k] = xs[i];
                        span.z[k] = static_cast<int>(static_cast<u32>(z + 0.5));
                        span.r[k] = color.r;
                        span.g[k] = color.g;
                        span.b[k] = color.b;
                        span.a[k] = color.a;
                        span.fog[k] = fog;
                    }
                    else
                    {
                        writtenPixels += WritePixelFor<kFrame, kDepth>(pipe, xs[i], y, static_cast<u32>(z + 0.5), color.r, color.g, color.b,
                                                                       color.a, fog) ? 1u : 0u;
                    }
                }
                if constexpr (staged)
                    writtenPixels += WriteSpanFor<kFrame, kDepth>(pipe, y, span);
                };
                const uint64_t writeStart = phaseTimed ? rasterCycleNow() : 0u;
                dispatchTargetFormats(pipe.fpsm, pipe.zpsm, writeChunk);
                if (phaseTimed)
                    rasterPhaseCycles().write += rasterCycleNow() - writeStart;
            }
            continue;
        }
        for (int x = spanX0; x <= spanX1; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;
            ++insidePixels;

            double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            uint32_t texel = 0;
            if (state.prim.tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (state.prim.fst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                raster.beginSample(y, x);
                texel = SampleTexture(sampler, is, it, iq, iu, iv);
                raster.sampled(y, x);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
            const bool wrote = WritePixel(pipe, x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
            writtenPixels += wrote ? 1u : 0u;
            traceScanlinePixel(x, y, ctx.tex0.tbp0, texel, r, g, b, a, "tri-serial", wrote ? 1 : 0);
        }
    }
    if (raster.stats)
    {
        // Pixels the edge test ran on, after the per-row column bounds.
        const uint64_t box = testedPixels;
        raster.stats->boxPixels += box;
        raster.stats->insidePixels += insidePixels;
        raster.stats->writtenPixels += writtenPixels;
        if (state.prim.tme)
            raster.stats->texSamples += insidePixels;
        if (static_cast<uint64_t>(maxY - minY + 1) * static_cast<uint64_t>(maxX - minX + 1) >= 65536u)
        {
            raster.stats->bigBoxPixels += box;
            raster.stats->bigInsidePixels += insidePixels;
        }
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch, const RasterContext &raster)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;
    const PixelPipeline pipe = MakePixelPipeline(state, raster);

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        if (raster.ownsRow(y0))
            WritePixel(pipe, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransferNow(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Transfer);
    static const bool traceTransfers = std::getenv("PS2X_TRACE_GS_TRANSFERS") != nullptr;
    if (traceTransfers && (command.bitbltbuf.dbp == 0u || command.bitbltbuf.dbp == 3584u ||
                           command.bitbltbuf.dbp == 12705u || command.bitbltbuf.sbp == 12705u))
    {
        static std::atomic<uint32_t> transferIndex{0u};
        const uint32_t index = transferIndex.fetch_add(1u, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "[gs:transfer] idx=%u dir=%u src=(bp=%u bw=%u psm=0x%x) "
                     "dst=(bp=%u bw=%u psm=0x%x) pos=(src=%u,%u dst=%u,%u flip=%u) "
                     "size=%ux%u pixels=%u\n",
                     index, command.direction,
                     command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm,
                     command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                     command.trxpos.ssax, command.trxpos.ssay,
                     command.trxpos.dsax, command.trxpos.dsay, command.trxpos.dir,
                     command.trxreg.rrw, command.trxreg.rrh,
                     static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh);
    }
    if (traceTransfers &&
        ((command.bitbltbuf.dbp >= 7168u && command.bitbltbuf.dbp < 7680u) ||
         (command.bitbltbuf.sbp >= 7168u && command.bitbltbuf.sbp < 7680u)))
    {
        static std::atomic<uint32_t> transfer7168Index{0u};
        const uint32_t index = transfer7168Index.fetch_add(1u, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "[gs:7168-xfer] idx=%u dir=%u src=(bp=%u bw=%u psm=0x%x) "
                     "dst=(bp=%u bw=%u psm=0x%x) pos=(src=%u,%u dst=%u,%u flip=%u) "
                     "size=%ux%u pixels=%u\n",
                     index, command.direction,
                     command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm,
                     command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                     command.trxpos.ssax, command.trxpos.ssay,
                     command.trxpos.dsax, command.trxpos.dsay, command.trxpos.dir,
                     command.trxreg.rrw, command.trxreg.rrh,
                     static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh);
    }
    TraceZUploadState &zUploadTrace = traceZUploadState();
    zUploadTrace.active = false;
    if (traceZUploadsEnabled() && (command.direction == 0u || command.direction == 2u) &&
        command.trxreg.rrw != 0u && command.trxreg.rrh != 0u)
    {
        const uint32_t maxX = static_cast<uint32_t>(command.trxpos.dsax) + command.trxreg.rrw - 1u;
        const uint32_t maxY = static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh - 1u;
        const PageSpan destination = pageSpan(command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                                              command.bitbltbuf.dpsm, command.trxpos.dsax, command.trxpos.dsay, maxX, maxY);
        const PageSpan zBufferStart{224u, 16u};
        bool overlaps = spansOverlap(destination, zBufferStart);
        if (overlaps)
        {
            const GSMem::PixelOffsetFn offset = GSMem::TransferPixelOffset(command.bitbltbuf.dpsm);
            overlaps = false;
            for (uint32_t y = command.trxpos.dsay; offset && !overlaps && y <= maxY; ++y)
            {
                for (uint32_t x = command.trxpos.dsax; x <= maxX; ++x)
                {
                    const uint32_t block = offset(command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u), x, y) >> 8u;
                    if (block >= 7168u && block < 7680u)
                    {
                        overlaps = true;
                        break;
                    }
                }
            }
        }
        if (overlaps)
        {
            const uint32_t totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
            zUploadTrace.active = true;
            zUploadTrace.index = g_traceZUploadIndex.fetch_add(1u, std::memory_order_relaxed) + 1u;
            zUploadTrace.frame = g_traceZUploadFrame.load(std::memory_order_relaxed);
            zUploadTrace.hash = 2166136261u;
            zUploadTrace.bytes = 0u;
            zUploadTrace.expectedBytes = command.direction == 2u
                                             ? static_cast<uint64_t>(totalPixels) * 4u
                                             : (static_cast<uint64_t>(totalPixels) *
                                                    GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(command.bitbltbuf.dpsm)) + 7u) / 8u;
            zUploadTrace.command = command;
            std::fprintf(stderr,
                         "[gs:z-upload-begin] idx=%u frame=%llu dir=%u dst=(bp=%u bw=%u psm=0x%x) "
                         "pos=(%u,%u) size=%ux%u fnv1a=pending\n",
                         zUploadTrace.index, static_cast<unsigned long long>(zUploadTrace.frame), command.direction,
                         command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                         command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw, command.trxreg.rrh);
        }
    }
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;
    m_uploadCarryBytes = 0u;

    if (m_gpu && (command.direction == 1u || command.direction == 2u) && command.trxreg.rrw != 0u && command.trxreg.rrh != 0u)
    {
        const ReadbackTag readbackTag(*m_gpu, 3u, command.bitbltbuf.sbp, command.bitbltbuf.spsm, command.trxreg.rrw, command.trxreg.rrh);
        GpuCpuRead(command.bitbltbuf.sbp, std::max<uint32_t>(command.bitbltbuf.sbw, 1u), command.bitbltbuf.spsm,
                   command.trxpos.ssax, command.trxpos.ssay, command.trxpos.ssax + command.trxreg.rrw - 1u,
                   command.trxpos.ssay + command.trxreg.rrh - 1u);
        if (command.direction == 2u)
            noteNativeWrite(3u);
        if (command.direction == 2u)
            GpuCpuWrite(command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u), command.bitbltbuf.dpsm,
                        command.trxpos.dsax, command.trxpos.dsay, command.trxpos.dsax + command.trxreg.rrw - 1u,
                        command.trxpos.dsay + command.trxreg.rrh - 1u);
    }
    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImageNow(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Transfer);
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;
    if (m_gpu)
        noteNativeWrite(2u);
    if (m_gpu)
    {
        const ReadbackTag readbackTag(*m_gpu, 2u, m_transfer.bitbltbuf.dbp, m_transfer.bitbltbuf.dpsm, m_transfer.trxreg.rrw, m_transfer.trxreg.rrh);
        // Whole transfer in this one call: pages it covers completely are replaced, whatever the GPU drew there.
        const uint32_t psm = m_transfer.bitbltbuf.dpsm, w = m_transfer.trxreg.rrw, h = m_transfer.trxreg.rrh;
        uint32_t bits = 0u; // formats that write every bit of their page (CT24, T8H and T4H* keep some)
        switch (psm)
        {
        case GS_PSM_CT32: case GS_PSM_Z32: bits = 32u; break;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: bits = 16u; break;
        case GS_PSM_T8: bits = 8u; break;
        case GS_PSM_T4: bits = 4u; break;
        default: break;
        }
        const uint32_t base = m_transfer.bitbltbuf.dbp, ox = m_transfer.trxpos.dsax, oy = m_transfer.trxpos.dsay;
        if (bits != 0u && (base % 32u) == 0u && m_transferState.copiedPixels == 0u && m_uploadCarryBytes == 0u &&
            static_cast<uint64_t>(sizeBytes) * 8u >= static_cast<uint64_t>(w) * h * bits)
        {
            uint32_t ws = 6u, hs = 5u;
            psmPageShift(psm, ws, hs);
            const uint32_t stride = (std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u) * 64u) >> ws;
            const uint32_t px0 = (ox + (1u << ws) - 1u) >> ws, px1 = std::min((ox + w) >> ws, stride);
            const uint32_t py0 = (oy + (1u << hs) - 1u) >> hs, py1 = (oy + h) >> hs;
            for (uint32_t py = py0; py < py1 && px0 < px1; ++py)
                m_gpu->CpuReplace((base / 32u + py * stride + px0) % 512u, px1 - px0);
        }
        GpuCpuWrite(m_transfer.bitbltbuf.dbp, std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u), m_transfer.bitbltbuf.dpsm,
                    m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, m_transfer.trxpos.dsax + m_transfer.trxreg.rrw - 1u,
                    m_transfer.trxpos.dsay + m_transfer.trxreg.rrh - 1u);
    }

    TraceZUploadState &zUploadTrace = traceZUploadState();
    if (zUploadTrace.active && zUploadTrace.bytes < zUploadTrace.expectedBytes)
    {
        const uint64_t remaining = zUploadTrace.expectedBytes - zUploadTrace.bytes;
        const size_t bytesToHash = static_cast<size_t>(std::min<uint64_t>(remaining, sizeBytes));
        zUploadTrace.hash = traceFnv1a(zUploadTrace.hash, data, bytesToHash);
        zUploadTrace.bytes += bytesToHash;
    }

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;
    // Track the column/row of copiedPixels incrementally; a divide per uploaded pixel showed up in movie playback.
    uint32_t column = m_transferState.copiedPixels % rrw;
    uint32_t row = m_transferState.copiedPixels / rrw;

    // Off without the variable: high frame rates upload from two threads, and the buffer below belongs to neither.
    static const bool s_dumpTextures = std::getenv("PS2X_DUMP_GS_TEXTURE_PREFIX") != nullptr;
    const bool dump7168Upload = s_dumpTextures && dbp == 7168u && dpsm == GS_PSM_CT16 && rrw == 512u &&
                                (rrh == 128u || rrh == 64u);
    static std::vector<uint8_t> upload7168Payload;
    static std::atomic<uint32_t> upload7168NonzeroCount{0u};
    static std::atomic<uint32_t> upload7168LastSecond{0xFFFFFFFFu};
    if (dump7168Upload && m_transferState.copiedPixels == 0u)
        upload7168Payload.clear();
    if (dump7168Upload)
        upload7168Payload.insert(upload7168Payload.end(), data, data + sizeBytes);
    const auto maybeDump7168Upload = [&]()
    {
        if (!dump7168Upload || m_transferState.direction != 3u)
            return;
        const char *prefix = std::getenv("PS2X_DUMP_GS_TEXTURE_PREFIX");
        if (!prefix)
            return;
        const size_t expectedBytes = static_cast<size_t>(rrw) * rrh * 2u;
        const size_t payloadBytes = std::min(upload7168Payload.size(), expectedBytes);
        const bool nonzero = std::any_of(upload7168Payload.begin(),
                                         upload7168Payload.begin() + payloadBytes,
                                         [](uint8_t b) { return b != 0u; });
        const uint32_t second = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        const bool wantLast = second != upload7168LastSecond.exchange(second, std::memory_order_relaxed);
        uint32_t index = 0xFFFFFFFFu;
        if (nonzero)
            index = upload7168NonzeroCount.fetch_add(1u, std::memory_order_relaxed);
        if ((!nonzero || index >= 4u) && !wantLast)
            return;
        const std::string stem = std::string(prefix) + "_7168_upload_" +
                                 (nonzero && index < 4u ? "u" + std::to_string(index)
                                                        : std::string("last"));
        std::ofstream rawFile(stem + "_raw16.bin", std::ios::binary);
        std::ofstream payloadFile(stem + "_payload.bin", std::ios::binary);
        if (!rawFile || !payloadFile)
        {
            std::fprintf(stderr, "[gs:7168-upload-dump] open failed path=%s\n", stem.c_str());
            return;
        }
        GSMem::TexturePageCache dumpCache;
        for (uint32_t y = 0; y < 128u; ++y)
        {
            for (uint32_t x = 0; x < 512u; ++x)
            {
                const uint32_t raw = GSMem::ReadTexture(dumpCache, m_vram, GS_PSM_CT16, 7168u, 8u, x, y);
                const uint16_t raw16 = static_cast<uint16_t>(raw & 0xFFFFu);
                rawFile.write(reinterpret_cast<const char *>(&raw16), sizeof(raw16));
            }
        }
        payloadFile.write(reinterpret_cast<const char *>(upload7168Payload.data()),
                          static_cast<std::streamsize>(payloadBytes));
        std::fprintf(stderr, "[gs:7168-upload-dump] saved path=%s payload=%u nonzero=%u\n",
                     stem.c_str(), static_cast<uint32_t>(payloadBytes), nonzero ? 1u : 0u);
    };

    static const char *dumpUploadBpEnv = std::getenv("PS2X_DUMP_UPLOAD_BP");
    uint32_t dumpUploadBp = 0xFFFFFFFFu;
    if (dumpUploadBpEnv)
        dumpUploadBp = static_cast<uint32_t>(std::strtoul(dumpUploadBpEnv, nullptr, 0));
    const bool dumpUpload = dumpUploadBp != 0xFFFFFFFFu && dbp == dumpUploadBp;
    static std::vector<uint8_t> uploadPayload;
    static std::atomic<uint32_t> uploadDumpIndex{0u};
    if (dumpUpload && m_transferState.copiedPixels == 0u)
        uploadPayload.clear();
    if (dumpUpload && uploadPayload.size() < (8u * 1024u * 1024u))
        uploadPayload.insert(uploadPayload.end(), data, data + sizeBytes);
    const auto maybeDumpUpload = [&]()
    {
        if (!dumpUpload || m_transferState.direction != 3u)
            return;
        const char *prefix = std::getenv("PS2X_DUMP_GS_TEXTURE_PREFIX");
        if (!prefix)
            return;
        const uint32_t index = uploadDumpIndex.fetch_add(1u, std::memory_order_relaxed);
        if (index >= 6u)
            return;
        const uint32_t w = std::min<uint32_t>(rrw, 1024u);
        const uint32_t h = std::min<uint32_t>(rrh, 1024u);
        const std::string stem = std::string(prefix) + "_" + std::to_string(dbp) +
                                 "_upload" + std::to_string(index);
        std::ofstream payloadFile(stem + "_payload.bin", std::ios::binary);
        std::ofstream decodedFile(stem + "_decoded.bin", std::ios::binary);
        if (!payloadFile || !decodedFile)
            return;
        payloadFile.write(reinterpret_cast<const char *>(uploadPayload.data()),
                          static_cast<std::streamsize>(uploadPayload.size()));
        uint32_t payloadNonzero = 0u;
        for (uint8_t b : uploadPayload)
            if (b != 0u) { payloadNonzero = 1u; break; }
        uint32_t decodedNonzero = 0u;
        GSMem::TexturePageCache dumpCache;
        for (uint32_t y = 0; y < h; ++y)
        {
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint32_t raw = GSMem::ReadTexture(dumpCache, m_vram, dpsm, dbp, dbw, x, y);
                if ((raw & 0x00FFFFFFu) != 0u)
                    decodedNonzero = 1u;
                decodedFile.write(reinterpret_cast<const char *>(&raw), sizeof(raw));
            }
        }
        std::fprintf(stderr,
                     "[gs:upload-dump] base=%u psm=0x%x rrw=%u rrh=%u payloadBytes=%u payloadNonzero=%u decodedNonzero=%u path=%s\n",
                     dbp, static_cast<unsigned>(dpsm), rrw, rrh,
                     static_cast<uint32_t>(uploadPayload.size()), payloadNonzero, decodedNonzero, stem.c_str());
    };

    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            finishTraceZUpload("host-stream");
            return;
        }

        column += count;
        while (column >= rrw)
        {
            column -= rrw;
            ++row;
        }
        m_transferState.x = dsax + column;
        m_transferState.y = m_transfer.trxpos.dsay + row;
    };

    const auto traceTitleFontUpload = [&]()
    {
        if (dbp != 10240u || m_transferState.direction != 3u || !std::getenv("PS2X_TRACE_TITLE_FONT"))
            return;
        uint32_t hash = 2166136261u;
        uint32_t zeros = 0u;
        GSMem::TexturePageCache traceCache;
        for (uint32_t y = 0; y < 128u; ++y)
        {
            for (uint32_t x = 0; x < 256u; ++x)
            {
                const uint8_t texel = static_cast<uint8_t>(GSMem::ReadTexture(traceCache, m_vram, dpsm, dbp, dbw, x, y) & 0xFFu);
                zeros += (texel == 0u) ? 1u : 0u;
                hash = (hash ^ texel) * 16777619u;
            }
        }
        std::fprintf(stderr,
                     "[title-font] upload dbp=%u dbw=%u dpsm=0x%x rrw=%u rrh=%u vramHash=%08x zeroTexels=%u\n",
                     dbp, dbw, static_cast<unsigned>(dpsm), rrw, rrh, hash, zeros);
    };

    uint32_t bytesPerPixel = 0u;
    switch (dpsm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        bytesPerPixel = 4u;
        break;
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        bytesPerPixel = 3u;
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        bytesPerPixel = 2u;
        break;
    default:
        break;
    }

    // Whole rows at a time, as far as the data goes; what is left over (part of a pixel, odd widths of 4-bit images) is
    // done one by one below. PS2X_GS_UPLOAD_SLOW=1: everything is.
    static const bool s_slowUpload = [] { const char *e = std::getenv("PS2X_GS_UPLOAD_SLOW"); return e && e[0] == '1'; }();
    const bool fourBits = dpsm == GS_PSM_T4 || dpsm == GS_PSM_T4HL || dpsm == GS_PSM_T4HH;
    const GSMem::WriteRowFn writeRow = s_slowUpload ? nullptr : GSMem::RowWriter(dpsm);
    if (writeRow && m_uploadCarryBytes == 0u && !(fourBits && ((rrw | m_transferState.copiedPixels) & 1u) != 0u))
    {
        const uint32_t pixelBits = fourBits ? 4u : bytesPerPixel != 0u ? bytesPerPixel * 8u : 8u;
        const uint32_t dsay = m_transfer.trxpos.dsay;
        while (m_transferState.direction == 0u)
        {
            uint32_t count = std::min(rrw - column, m_transferState.totalPixels - m_transferState.copiedPixels);
            count = static_cast<uint32_t>(std::min<uint64_t>(count, static_cast<uint64_t>(sizeBytes - offset) * 8u / pixelBits));
            if (count == 0u)
                break;
            const uint32_t x = dsax + column, y = dsay + row;
            uint32_t livePage = 0u; // as WriteVramUnlocked, for the row
            if (m_texturePageCache.LivePage(livePage) &&
                spanHasPage(pageSpan(dbp, dbw, dpsm, x, y, x + count - 1u, y), livePage / GSMem::TexturePageCache::kPageSize))
                m_texturePageCache.Snapshot(m_vram);
            writeRow(m_vram, dbp, dbw, x, y, data + offset, count);
            offset += count * pixelBits / 8u;
            advancePixel(count);
        }
    }

    if (bytesPerPixel != 0u)
    {
        auto writeDirectPixel = [&](const uint8_t *bytes)
        {
            uint32_t value = 0u;
            std::memcpy(&value, bytes, bytesPerPixel);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            advancePixel(1u);
        };

        if (m_uploadCarryBytes != 0u)
        {
            const uint32_t take = std::min<uint32_t>(bytesPerPixel - m_uploadCarryBytes, sizeBytes);
            std::memcpy(m_uploadCarry.data() + m_uploadCarryBytes, data, take);
            m_uploadCarryBytes += take;
            offset = take;
            if (m_uploadCarryBytes < bytesPerPixel)
                return;
            m_uploadCarryBytes = 0u;
            writeDirectPixel(m_uploadCarry.data());
        }

        while (m_transferState.direction == 0u && sizeBytes - offset >= bytesPerPixel)
        {
            writeDirectPixel(data + offset);
            offset += bytesPerPixel;
        }

        if (m_transferState.direction == 0u && offset < sizeBytes)
        {
            m_uploadCarryBytes = sizeBytes - offset;
            std::memcpy(m_uploadCarry.data(), data + offset, m_uploadCarryBytes);
        }
        maybeDump7168Upload();
        maybeDumpUpload();
        return;
    }

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_T8:
        case GS_PSM_T8H:
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + column,
                              m_transfer.trxpos.dsay + row,
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const bool wraps = column + 1u >= rrw;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (wraps ? column + 1u - rrw : column + 1u),
                                  m_transfer.trxpos.dsay + (wraps ? row + 1u : row),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
    maybeDumpUpload();
    traceTitleFontUpload();
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    TraceZUploadState &zUploadTrace = traceZUploadState();
    const bool traceUpload = zUploadTrace.active;
    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        if (traceUpload)
        {
            uint8_t sourceBytes[4];
            std::memcpy(sourceBytes, &value, sizeof(sourceBytes));
            zUploadTrace.hash = traceFnv1a(zUploadTrace.hash, sourceBytes, sizeof(sourceBytes));
            zUploadTrace.bytes += sizeof(sourceBytes);
        }
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
    finishTraceZUpload("local-read-le32");
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytesNow(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Readback);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebufferNow(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::Other);
    static const bool traceClears = std::getenv("PS2X_TRACE_CLEARS") != nullptr;
    if (traceClears)
    {
        static std::atomic<uint32_t> s_clearLog{0u};
        if (s_clearLog.fetch_add(1u, std::memory_order_relaxed) < 40u)
        {
            std::fprintf(stderr,
                         "[gs:clear] fbp=%u fbw=%u fpsm=0x%x zbp=%u zpsm=0x%x zmask=%u scissor=(%u,%u)-(%u,%u)\n",
                         context.frame.fbp, context.frame.fbw, context.frame.psm,
                         context.zbuf.zbp, context.zbuf.psm, context.zbuf.zmask,
                         context.scissor.x0, context.scissor.y0, context.scissor.x1, context.scissor.y1);
        }
    }
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    // On the GPU: a sprite over the scissor that ignores every test. Cleared here, each page row waited for
    // what the GPU had drawn (RGB24 clears keep the top byte), and the whole buffer was uploaded again.
    static const bool s_clearCpu = [] { const char *e = std::getenv("PS2X_GS_CLEAR_CPU"); return e && e[0] == '1'; }();
    if (m_gpu && !s_clearCpu && context.frame.fbmsk == 0u && x1 < 2048u && y1 < 2048u &&
        (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24 || context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S))
    {
        GSPrimitiveBatch batch{};
        GSDrawState &state = batch.state;
        state.context = context;
        state.context.scissor.x1 = static_cast<decltype(state.context.scissor.x1)>(x1);
        state.context.scissor.y1 = static_cast<decltype(state.context.scissor.y1)>(y1);
        state.context.xyoffset = {};
        state.context.test = (1ull << 16) | (1ull << 17); // depth test: always
        state.context.zbuf.zmask = true;
        state.prim = {};
        state.prim.type = GS_PRIM_SPRITE;
        state.colclamp = 1u;
        batch.vertexCount = 2u;
        batch.vertices[0].x = static_cast<float>(x0);
        batch.vertices[0].y = static_cast<float>(y0);
        batch.vertices[1].x = static_cast<float>(x1 + 1u);
        batch.vertices[1].y = static_cast<float>(y1 + 1u);
        for (int i = 0; i < 2; ++i)
        {
            batch.vertices[i].r = r;
            batch.vertices[i].g = g;
            batch.vertices[i].b = b;
            batch.vertices[i].a = a;
            batch.vertices[i].q = 1.0f;
        }
        GpuSubmitUnlocked(batch);
        return true;
    }
    noteNativeWrite(4u);
    if (m_gpu)
        m_gpu->SetReadbackTag(4u, fbp, context.frame.psm, x1 - x0 + 1u, y1 - y0 + 1u);
    GpuCpuWrite(fbp, fbw, context.frame.psm, x0, y0, x1, y1);
    if (context.frame.psm != GS_PSM_CT32 && context.frame.psm != GS_PSM_CT24 && context.frame.psm != GS_PSM_CT16 &&
        context.frame.psm != GS_PSM_CT16S)
        return false;
    // WriteVramUnlocked snapshots the texture cache's live page before the first write to it. A row writes
    // exactly the pages of its span and the live page keeps its bytes until then, so checking every row up
    // front is the same, and leaves the rows free to be written directly and in parallel.
    for (uint32_t y = y0; y <= y1; ++y)
    {
        uint32_t livePage = 0u;
        if (!m_texturePageCache.LivePage(livePage))
            break;
        if (spanHasPage(pageSpan(fbp, fbw, context.frame.psm, x0, y, x1, y), livePage / GSMem::TexturePageCache::kPageSize))
            m_texturePageCache.Snapshot(m_vram);
    }
    const WriteVramFunc write = m_writeVramFuncs[context.frame.psm & 0x3Fu];
    const ReadVramFunc read = m_readVramFuncs[context.frame.psm & 0x3Fu];
    const bool sixteen = context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S;
    const uint32_t mask = sixteen ? static_cast<uint16_t>(context.frame.fbmsk) : context.frame.fbmsk;
    const uint32_t source = sixteen ? encodeFramePixelPSMCT16(r, g, b, a)
                                    : static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8u) |
                                          (static_cast<uint32_t>(b) << 16u) | (static_cast<uint32_t>(a) << 24u);
    auto clearRows = [&](uint32_t first, uint32_t last)
    {
        for (uint32_t y = first; y <= last; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (mask != 0u)
                    pixel = (pixel & ~mask) | (read(m_vram, fbp, fbw, x, y) & mask);
                write(m_vram, fbp, fbw, x, y, sixteen ? (pixel & 0xFFFFu) : pixel);
            }
    };
    const uint64_t pixels = static_cast<uint64_t>(y1 - y0 + 1u) * static_cast<uint64_t>(x1 - x0 + 1u);
    if (pixels < kMinParallelPixels || RasterParticipants() <= 1u)
    {
        clearRows(y0, y1);
        return true;
    }
    // A pixel's bytes belong to its row alone, so rows clear independently.
    if (!m_workers || m_workers->participants() != RasterParticipants())
        m_workers = std::make_unique<RasterWorkers>(RasterParticipants());
    const uint32_t chunks = (y1 - y0) / 8u + 1u;
    m_workers->runBands(chunks, [&](uint32_t chunk)
                        { clearRows(y0 + chunk * 8u, std::min(y1, y0 + chunk * 8u + 7u)); });
    return true;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    if (titleZResetEnabled())
        g_titleZResetFrame.fetch_add(1u, std::memory_order_relaxed);
    if (traceZUploadsEnabled())
    {
        const uint64_t frame = g_traceZUploadFrame.fetch_add(1u, std::memory_order_relaxed) + 1u;
        std::fprintf(stderr, "[gs:frame] n=%llu\n", static_cast<unsigned long long>(frame));
    }
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    GSPresentationRequest shown = request;
    bool behind = false;
    uint64_t quietTarget = 0u;
    if (m_async)
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        behind = m_queueCompleted.load(std::memory_order_acquire) < m_queueSubmitted;
        // Nothing queued since the last vblank: the game drew its last picture and went quiet (loading an area,
        // waiting for a slower frame), so no capture followed it and that picture never got its sharp version.
        // Queue the capture its next command would have brought, at the same place in the stream.
        if (!behind && m_displayRegs)
        {
            const uint64_t tick = m_displayRegs->vsyncTick.load(std::memory_order_acquire);
            if (tick != m_lastQueuedVSync && tick == request.vsyncTick)
            {
                m_lastQueuedVSync = tick;
                Command capture{};
                capture.kind = Command::Kind::CaptureFrame;
                capture.display = request;
                m_queue.push_back(std::move(capture));
                quietTarget = ++m_queueSubmitted;
            }
        }
    }
    if (quietTarget != 0u)
    {
        m_queueReady.notify_one();
        std::unique_lock<std::mutex> lock(m_queueMutex);
        m_queueProgress.wait_for(lock, std::chrono::milliseconds(8), [&]() { return m_queueCompleted.load(std::memory_order_acquire) >= quietTarget; });
        behind = m_queueCompleted.load(std::memory_order_acquire) < quietTarget;
    }
    bool captured = false;
    {
        // The capture taken at this vblank pairs the display registers with the memory the game had
        // finished drawing by then. Live memory races the EE: between building the request and copying
        // VRAM, the game can clear the buffer DISPFB still names (it clears the next draw buffer before
        // moving DISPFB off it), which showed as a black frame every few seconds in Mana Khemia's maps.
        // Only when nothing was queued since the vblank is live memory still the vblank state, unless
        // the GS thread is behind, in which case the previous capture is the newest consistent frame.
        std::lock_guard<std::mutex> lock(m_captureMutex);
        const bool captureIsCurrent = !m_capturedVram.empty() && m_capturedDisplay.vsyncTick == request.vsyncTick;
        if (!m_capturedVram.empty() && (captureIsCurrent || behind))
        {
            snapshot = m_capturedVram;
            shown.pmode = m_capturedDisplay.pmode;
            shown.smode2 = m_capturedDisplay.smode2;
            shown.dispfb1 = m_capturedDisplay.dispfb1;
            shown.display1 = m_capturedDisplay.display1;
            shown.dispfb2 = m_capturedDisplay.dispfb2;
            shown.display2 = m_capturedDisplay.display2;
            shown.bgcolor = m_capturedDisplay.bgcolor;
            shown.vsyncTick = m_capturedDisplay.vsyncTick;
            captured = true;
        }
    }
    if (!captured)
        SnapshotVramNow(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    PresentationFrame frame = snapshotBackend.PresentFromLocalMemory(shown);
    {
        // The higher-resolution picture goes with this frame only if it was resolved from the same
        // capture and the same buffer the native conversion chose.
        if (g_hiZeroCopy.load())
        {
            HiKey key;
            bool fromCapture = false;
            if (captured)
            {
                std::lock_guard<std::mutex> hiLock(g_hiMutex);
                const HiTickKey &tk = g_hiTickKeys[shown.vsyncTick % g_hiTickKeys.size()];
                if (tk.tick == shown.vsyncTick)
                {
                    key = tk.key;
                    fromCapture = true;
                }
            }
            if (!fromCapture && m_gpu)
            {
                // No capture for this vblank: the content key of what is in memory now.
                std::lock_guard<std::mutex> lock(m_mutex);
                uint32_t bp = 0u, bw = 0u, psm = 0u, ox = 0u, oy = 0u, w = 0u, h = 0u, src = 0u;
                if (m_gpu->Scale() > 1u && hiResDisplaySource(shown, bp, bw, psm, ox, oy, w, h, src))
                    key = HiKey{src, psm, bp, bw, ox, oy, w, h, m_gpu->Scale(), m_gpu->SpanGeneration(psm, bp, bw, ox, oy, w, h), true};
            }
            std::lock_guard<std::mutex> hiLock(g_hiMutex);
            int found = -1;
            if (!key.valid)
                ++g_hiCount.noKey;
            else if (!frame || key.src != frame.sourceFbp || key.w != frame.width || key.h != frame.height)
                ++g_hiCount.source;
            else
            {
                for (uint32_t i = 0; i < kHiSlots && found < 0; ++i)
                    if (g_hiSlots[i].ready && g_hiSlots[i].ringGen == g_hiRingGen && g_hiSlots[i].key == key)
                        found = static_cast<int>(i);
                if (found < 0)
                    ++g_hiCount.miss;
                else
                    ++g_hiCount.shown;
            }
            // A vblank without its own capture while the game already draws on: no slot holds exactly that
            // picture. The one shown last is at most a few vblanks old, and keeping it beats dropping to the
            // PS2's resolution for one refresh (seen as pixelation while moving and when entering an area).
            static uint32_t s_held = 0u;    // guarded by g_hiMutex
            static bool s_lastHiRes = false;
            if (found >= 0)
            {
                s_held = 0u;
                s_lastHiRes = true;
            }
            else if (key.valid && s_lastHiRes && s_held < 8u)
            {
                ++s_held;
                ++g_hiCount.held;
            }
            else
                s_lastHiRes = false;
            const bool hold = found < 0 && s_lastHiRes;
            if (!fromCapture)
                ++g_hiCount.live;
            if (!hold) // holding: nothing new for the window, which keeps the slot it shows (or has yet to take)
            {
                g_hiLatch.slot = found;
                mokhfps::noteLatched(shown.vsyncTick);
                g_hiLatch.pending = true;
                ++g_hiLatch.seq;
            }
            if (++g_hiCount.latches >= 300u)
            {
                if (hiDebug())
                    std::fprintf(stderr,
                                 "[gs:hires] last 300 frames: high-res %llu, kept the last one %llu, no source %llu, other buffer %llu, not resolved %llu "
                                 "(live %llu) | resolves %llu, reused %llu, ring busy %llu | resolves with native parts %llu (%llu of %llu pages)\n",
                                 (unsigned long long)g_hiCount.shown, (unsigned long long)g_hiCount.held, (unsigned long long)g_hiCount.noKey,
                                 (unsigned long long)g_hiCount.source, (unsigned long long)g_hiCount.miss,
                                 (unsigned long long)g_hiCount.live, (unsigned long long)g_hiCount.resolves,
                                 (unsigned long long)g_hiCount.reused, (unsigned long long)g_hiCount.busy,
                                 (unsigned long long)g_hiCount.partNative, (unsigned long long)g_hiCount.nativePages,
                                 (unsigned long long)g_hiCount.totalPages);
                g_hiCount = HiCounters{};
            }
            return frame;
        }
        std::lock_guard<std::mutex> hiLock(g_hiMutex);
        g_hiLatchedValid = false;
        if (captured && frame && g_hiCaptured.tick == shown.vsyncTick && g_hiCaptured.sourceFbp == frame.sourceFbp &&
            g_hiCaptured.width == frame.width && g_hiCaptured.height == frame.height && !g_hiCaptured.pixels.empty())
        {
            g_hiLatched.tick = g_hiCaptured.tick;
            g_hiLatched.sourceFbp = g_hiCaptured.sourceFbp;
            g_hiLatched.width = g_hiCaptured.width;
            g_hiLatched.height = g_hiCaptured.height;
            g_hiLatched.scale = g_hiCaptured.scale;
            g_hiLatched.pixels = g_hiCaptured.pixels; // CPU fallback path only (no zero-copy interop)
            g_hiLatchedValid = true;
        }
    }
    return frame;
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    static const char *dumpFramePrefix = std::getenv("PS2X_DUMP_PRESENTATION_PREFIX");
    static std::atomic<bool> dumpedFrame{false};
    const auto writeFrameDump = [&](const char *name,
                                    const GSFrameReg &frame,
                                    const std::vector<uint8_t> &pixels,
                                    uint32_t width,
                                    uint32_t height)
    {
        const std::string path = std::string(dumpFramePrefix) + "_" + name + "_fbp" +
                                 std::to_string(frame.fbp) + "_tick" + std::to_string(request.vsyncTick) + ".ppm";
        std::ofstream file(path, std::ios::binary);
        if (!file)
        {
            std::fprintf(stderr, "[gs:frame-dump] failed path=%s\n", path.c_str());
            return;
        }
        file << "P6\n" << width << " " << height << "\n255\n";
        for (uint32_t y = 0u; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + static_cast<size_t>(y) * kHostFrameWidth * 4u;
            for (uint32_t x = 0u; x < width; ++x)
                file.write(reinterpret_cast<const char *>(row + static_cast<size_t>(x) * 4u), 3);
        }
        if (!file)
            std::fprintf(stderr, "[gs:frame-dump] write failed path=%s\n", path.c_str());
        else
            std::fprintf(stderr, "[gs:frame-dump] saved path=%s size=%ux%u\n", path.c_str(), width, height);
    };
    const auto dumpFramesOnce = [&](const GSFrameReg &frame1,
                                    const std::vector<uint8_t> &pixels1,
                                    uint32_t width1,
                                    uint32_t height1,
                                    const GSFrameReg *frame2,
                                    const std::vector<uint8_t> *pixels2,
                                    uint32_t width2,
                                    uint32_t height2,
                                    const std::vector<uint8_t> &output,
                                    uint32_t outputWidth,
                                    uint32_t outputHeight)
    {
        static const uint64_t dumpAfterTick = []()
        {
            const char *e = std::getenv("PS2X_DUMP_PRESENTATION_AFTER_TICK");
            return e ? static_cast<uint64_t>(std::strtoull(e, nullptr, 10)) : 1800ull;
        }();
        if (!dumpFramePrefix || request.vsyncTick < dumpAfterTick)
            return;
        bool expected = false;
        if (!dumpedFrame.compare_exchange_strong(expected, true, std::memory_order_relaxed))
            return;
        if (const char *vramPresentPath = std::getenv("PS2X_DUMP_VRAM_PRESENT"))
        {
            if (m_vram && m_vramSize)
            {
                std::ofstream vfile(vramPresentPath, std::ios::binary);
                if (vfile)
                {
                    vfile.write(reinterpret_cast<const char *>(m_vram), m_vramSize);
                    std::fprintf(stderr, "[gs:vram-present-dump] saved path=%s bytes=%u tick=%llu\n",
                                 vramPresentPath, m_vramSize,
                                 static_cast<unsigned long long>(request.vsyncTick));
                }
            }
        }
        const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
        const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
        const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
        const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
        uint32_t displayWidth1 = 0u, displayHeight1 = 0u, displayWidth2 = 0u, displayHeight2 = 0u;
        decodeDisplaySize(request.display1, displayWidth1, displayHeight1);
        decodeDisplaySize(request.display2, displayWidth2, displayHeight2);
        std::fprintf(stderr,
                     "[gs:display-dump] tick=%llu dispfb1=0x%llx display1=0x%llx "
                     "decoded1=(fbp=%u fbw=%u psm=0x%x origin=%u,%u size=%ux%u magh=%u) "
                     "selected1=(fbp=%u fbw=%u psm=0x%x) "
                     "dispfb2=0x%llx display2=0x%llx "
                     "decoded2=(fbp=%u fbw=%u psm=0x%x origin=%u,%u size=%ux%u magh=%u) "
                     "selected2=(fbp=%u fbw=%u psm=0x%x)\n",
                     static_cast<unsigned long long>(request.vsyncTick),
                     static_cast<unsigned long long>(request.dispfb1),
                     static_cast<unsigned long long>(request.display1),
                     displayFrame1.fbp, displayFrame1.fbw, displayFrame1.psm, origin1.x, origin1.y,
                     displayWidth1, displayHeight1, static_cast<uint32_t>((request.display1 >> 23u) & 0xFu),
                     frame1.fbp, frame1.fbw, frame1.psm,
                     static_cast<unsigned long long>(request.dispfb2),
                     static_cast<unsigned long long>(request.display2),
                     displayFrame2.fbp, displayFrame2.fbw, displayFrame2.psm, origin2.x, origin2.y,
                     displayWidth2, displayHeight2, static_cast<uint32_t>((request.display2 >> 23u) & 0xFu),
                     frame2 ? frame2->fbp : 0u, frame2 ? frame2->fbw : 0u, frame2 ? frame2->psm : 0u);
        writeFrameDump("source1", frame1, pixels1, width1, height1);
        if (frame2 && pixels2)
            writeFrameDump("source2", *frame2, *pixels2, width2, height2);
        writeFrameDump("output", frame1, output, outputWidth, outputHeight);
    };
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    // In interlaced field mode (SMODE2 INT=1, FFMD=0) each field reads alternate lines of the same
    // full-height buffer and a TV shows both, so the host presents the whole buffer instead of
    // line-doubling one field, which halved the vertical resolution.
    (void)smode2;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;
    GSDisplayReadOrigin afOrigin{};
    const bool af = valid1 && valid2 && antiFlickerPair(request.pmode, request.dispfb1, request.dispfb2, request.display1, request.display2, afOrigin);

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2 && !af)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            dumpFramesOnce(selected1, crt1, width1, height1, &selected2, &crt2, width2, height2,
                           result.pixels, result.width, result.height);
            return result;
        }
    }

    const bool use1 = valid1 && !af;
    const GSFrameReg &displayFrame = use1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = af ? afOrigin : (use1 ? origin1 : origin2);
    result.width = use1 ? width1 : width2;
    result.height = use1 ? height1 : height2;
    if (af)
        result.height = (result.height + 7u) & ~7u; // as hiResDisplaySource: the whole picture, every field
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    dumpFramesOnce(selected, result.pixels, result.width, result.height, nullptr, nullptr, 0u, 0u,
                   result.pixels, result.width, result.height);
    return result;
}

// ---- GPU rasterizer glue (gs_gpu_raster.h) ----

void GSCpuBackend::GpuCreateUnlocked()
{
    gsvk::setSecondary(m_secondary);
    m_gpu = gsvk::CreateGsRaster(m_vram); // Direct3D 11, or Vulkan when asked for (gs_vk_raster.h)
    m_gpuClutGeneration = UINT64_MAX;
    if (m_secondary)
    {
        // Its pictures go through one ring with the game's: both Direct3D 11 or both Vulkan.
        const GSGpuRaster *const second = m_gpu.get(), *const game = g_hiRaster.load();
        if (second && (!game || typeid(*second) != typeid(*game)))
            m_gpu.reset();
        return;
    }
    g_hiAvailable.store(m_gpu != nullptr);
    g_hiRaster.store(m_gpu.get());
    mokhfps::setSupported(m_gpu != nullptr); // last: the second renderer asks for g_hiRaster
    g_hiLowEnd.store(!m_gpu || m_gpu->LowEndAdapter());
    g_hiHighest.store(m_gpu ? m_gpu->HighestScale() : 1u);
    g_hiWanted.store(std::min(g_hiWanted.load(), std::max(4u, g_hiHighest.load()))); // set before the card was known
    if (!m_gpu)
        std::fprintf(stderr, "[gs:gpu] GPU rasterizer unavailable, drawing on the CPU\n");
}

void GSCpuBackend::GpuCpuRead(uint32_t baseBlock, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (!m_gpu)
        return;
    forRectPageRows(baseBlock, bw, psm, x0, y0, x1, y1, [&](const PageSpan &span) { m_gpu->CpuRead(span.first, span.count); });
}

// One page row at a time: a rectangle spanning several rows must not take in the pages between its
// columns (pageSpan is one contiguous run), or a small CPU write turns whole screen rows back to native.
void GSCpuBackend::GpuCpuWrite(uint32_t baseBlock, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                               bool planesFollow)
{
    if (!m_gpu)
        return;
    const NativeWriteTag tag{g_nativeWhy, baseBlock, bw, psm, x0, y0, x1, y1};
    forRectPageRows(baseBlock, bw, psm, x0, y0, x1, y1, [&](const PageSpan &span) {
        m_gpu->CpuWrite(span.first, span.count, planesFollow);
        if (!planesFollow)
            for (uint32_t i = 0; i < span.count; ++i)
                g_nativeTag[(span.first + i) % 512u] = tag;
    });
    g_nativeWhy = 4u;
}

void GSCpuBackend::GpuCpuReadAll()
{
    if (m_gpu)
    {
        m_gpu->SetReadbackTag(7u, 0u, 0u, 0u, 0u);
        m_gpu->CpuReadAll();
    }
}

namespace
{
    bool gpuTargetFormat(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return true;
        default:
            return false;
        }
    }

    // Bits of each 32-bit word a target in this format can change. Only formats storing one pixel per
    // word get a narrower mask; the others share words differently and count as touching all bits.
    uint32_t gpuWriteMask(uint32_t psm, uint32_t fbmsk)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            return ~fbmsk;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 0x00FFFFFFu & ~fbmsk;
        default:
            return 0xFFFFFFFFu;
        }
    }

    uint32_t gpuReadMask(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_T8H:
            return 0xFF000000u;
        case GS_PSM_T4HL:
            return 0x0F000000u;
        case GS_PSM_T4HH:
            return 0xF0000000u;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 0x00FFFFFFu;
        default:
            return 0xFFFFFFFFu;
        }
    }

    // Which page table a target addresses through, with its base and width: equal keys map every pixel
    // to the same word.
    uint32_t gpuTargetKey(uint32_t psm, uint32_t block, uint32_t fbw)
    {
        uint32_t layout = 0u;
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24: layout = 1u; break;
        case GS_PSM_Z32:
        case GS_PSM_Z24: layout = 2u; break;
        case GS_PSM_CT16: layout = 3u; break;
        case GS_PSM_CT16S: layout = 4u; break;
        case GS_PSM_Z16: layout = 5u; break;
        default: layout = 6u; break;
        }
        return 0x80000000u | (layout << 26) | ((fbw & 63u) << 20) | (block & 0xFFFFFu);
    }

    uint32_t packColor(const GSVertex &v)
    {
        return static_cast<uint32_t>(v.r) | (static_cast<uint32_t>(v.g) << 8) | (static_cast<uint32_t>(v.b) << 16) |
               (static_cast<uint32_t>(v.a) << 24);
    }

    bool spanMasksOverlap(const PageSpan &a, uint32_t maskA, const PageSpan &b, uint32_t maskB)
    {
        return (maskA & maskB) != 0u && spansOverlap(a, b);
    }

    // The shader's record of a primitive, from the primitive alone. False: it draws nothing.
    // std::floor and std::ceil are calls, a dozen for each triangle.
    inline int floorToInt(float v)
    {
        const int whole = static_cast<int>(v);
        return static_cast<float>(whole) > v ? whole - 1 : whole;
    }
    inline int ceilToInt(float v)
    {
        const int whole = static_cast<int>(v);
        return static_cast<float>(whole) < v ? whole + 1 : whole;
    }

    bool setupGpuPrim(const GSPrimitiveBatch &batch, uint32_t scale, GSGpuPrim &prim)
    {
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;
        const uint32_t type = state.prim.type;
        prim = GSGpuPrim{};
        const int ofx = ctx.xyoffset.ofx >> 4;
        const int ofy = ctx.xyoffset.ofy >> 4;
        if (type == GS_PRIM_SPRITE)
        {
            // DrawSprite's setup.
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            int x0 = static_cast<int>(v0.x) - ofx;
            int y0 = static_cast<int>(v0.y) - ofy;
            int x1 = static_cast<int>(v1.x) - ofx;
            int y1 = static_cast<int>(v1.y) - ofy;
            const u32 z1 = static_cast<u32>(v1.z);
            if (x0 > x1)
                std::swap(x0, x1);
            if (y0 > y1)
                std::swap(y0, y1);
            // Texel coordinates at the corners, then the GS's own edges (alignSpriteAxis).
            float u0f = 0.0f, v0f = 0.0f, u1f = 0.0f, v1f = 0.0f;
            if (state.prim.tme)
            {
                if (state.prim.fst)
                {
                    u0f = static_cast<float>(v0.u >> 4);
                    v0f = static_cast<float>(v0.v >> 4);
                    u1f = static_cast<float>(v1.u >> 4);
                    v1f = static_cast<float>(v1.v >> 4);
                }
                else
                {
                    const float q0 = fabsQ(v0.q);
                    const float q1 = fabsQ(v1.q);
                    u0f = (v0.s / q0) * static_cast<float>(state.textureWidth);
                    v0f = (v0.t / q0) * static_cast<float>(state.textureHeight);
                    u1f = (v1.s / q1) * static_cast<float>(state.textureWidth);
                    v1f = (v1.t / q1) * static_cast<float>(state.textureHeight);
                }
            }
            alignSprite(state, v0, v1, x0, y0, x1, y1, u0f, v0f, u1f, v1f);
            const int unclippedX0 = x0;
            const int unclippedY0 = y0;
            const int spanX = std::max(1, x1 - x0);
            const int spanY = std::max(1, y1 - y0);
            const int unclippedX1 = unclippedX0 + spanX - 1;
            const int unclippedY1 = unclippedY0 + spanY - 1;
            if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 || unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
                return false;
            prim.hdr[0] = 3u;
            prim.box[0] = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
            prim.box[1] = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
            prim.box[2] = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
            prim.box[3] = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);
            prim.zlo[0] = z1;
            prim.col[0] = packColor(v1);
            prim.col[3] = v1.fog;
            if (state.prim.tme)
            {
                float spriteW = static_cast<float>(spanX);
                float spriteH = static_cast<float>(spanY);
                if (spriteW < 1.0f)
                    spriteW = 1.0f;
                if (spriteH < 1.0f)
                    spriteH = 1.0f;
                prim.aux[0] = u0f;
                prim.aux[1] = v0f;
                prim.aux[2] = u1f;
                prim.aux[3] = v1f;
                prim.aux2[0] = spriteW;
                prim.aux2[1] = spriteH;
                std::memcpy(&prim.aux2[2], &unclippedX0, 4);
                std::memcpy(&prim.aux2[3], &unclippedY0, 4);
            }
        }
        else if (type == GS_PRIM_POINT)
        {
            const GSVertex &v = batch.vertices[0];
            const int px = static_cast<int>(v.x) - ofx;
            const int py = static_cast<int>(v.y) - ofy;
            if (px < ctx.scissor.x0 || px > ctx.scissor.x1 || py < ctx.scissor.y0 || py > ctx.scissor.y1)
                return false;
            prim.hdr[0] = 0u;
            prim.box[0] = prim.box[2] = px;
            prim.box[1] = prim.box[3] = py;
            prim.zlo[0] = static_cast<u32>(v.z);
            prim.col[0] = packColor(v);
            prim.col[3] = v.fog;
        }
        else
        {
            // DrawTriangle's setup.
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &v2 = batch.vertices[2];
            const float fx0 = v0.x - static_cast<float>(ofx);
            const float fy0 = v0.y - static_cast<float>(ofy);
            const float fx1 = v1.x - static_cast<float>(ofx);
            const float fy1 = v1.y - static_cast<float>(ofy);
            const float fx2 = v2.x - static_cast<float>(ofx);
            const float fy2 = v2.y - static_cast<float>(ofy);
            int minX = floorToInt(std::min(fx0, std::min(fx1, fx2)));
            int maxX = ceilToInt(std::max(fx0, std::max(fx1, fx2)));
            int minY = floorToInt(std::min(fy0, std::min(fy1, fy2)));
            int maxY = ceilToInt(std::max(fy0, std::max(fy1, fy2)));
            minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
            maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
            minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
            maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
            if (minY > maxY || minX > maxX)
                return false;
            const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
            if (std::fabs(denom) < 0.001f)
                return false;
            // The box above is rounded outwards. Distant models are thousands of triangles smaller than a pixel, and with that
            // box each one is a candidate for up to nine pixels of its tile. For triangles small enough for the inside
            // test to be exact, keep only the pixels that have a sample the triangle can reach: the centre in GS memory
            // (nat), any of the sub-pixels, 1/8 to 7/8 at 4x, in the high-resolution planes. One that reaches none is dropped.
            int nat[4] = {minX, minY, maxX, maxY};
            const float lowX = std::min(fx0, std::min(fx1, fx2)), highX = std::max(fx0, std::max(fx1, fx2));
            const float lowY = std::min(fy0, std::min(fy1, fy2)), highY = std::max(fy0, std::max(fy1, fy2));
            if (highX - lowX <= 64.0f && highY - lowY <= 64.0f)
            {
                constexpr float kSlack = 0.05f; // the inside test's tolerance is 1e-4 of the triangle's size
                nat[0] = std::max(minX, ceilToInt(lowX - kSlack - 0.5f));
                nat[1] = std::max(minY, ceilToInt(lowY - kSlack - 0.5f));
                nat[2] = std::min(maxX, floorToInt(highX + kSlack - 0.5f));
                nat[3] = std::min(maxY, floorToInt(highY + kSlack - 0.5f));
                minX = std::max(minX, ceilToInt(lowX - kSlack - 0.875f));
                minY = std::max(minY, ceilToInt(lowY - kSlack - 0.875f));
                maxX = std::min(maxX, floorToInt(highX + kSlack - 0.125f));
                maxY = std::min(maxY, floorToInt(highY + kSlack - 0.125f));
                const bool nativeEmpty = nat[0] > nat[2] || nat[1] > nat[3];
                if (nativeEmpty && (scale <= 1u || minX > maxX || minY > maxY))
                    return false;
                if (scale <= 1u)
                {
                    minX = nat[0];
                    minY = nat[1];
                    maxX = nat[2];
                    maxY = nat[3];
                }
            }
            std::memcpy(prim.aux2, nat, sizeof(nat));
            prim.hdr[0] = 2u;
            prim.box[0] = minX;
            prim.box[1] = minY;
            prim.box[2] = maxX;
            prim.box[3] = maxY;
            prim.vx[0] = fx0;
            prim.vx[1] = fx1;
            prim.vx[2] = fx2;
            prim.vx[3] = (denom < 0.0f) ? -1.0f : 1.0f;
            prim.vy[0] = fy0;
            prim.vy[1] = fy1;
            prim.vy[2] = fy2;
            prim.vy[3] = 1.0f / std::fabs(denom);
            const GSVertex *vs[3] = {&v0, &v1, &v2};
            uint32_t fogs = 0u;
            for (int i = 0; i < 3; ++i)
            {
                uint64_t zbits = 0u;
                std::memcpy(&zbits, &vs[i]->z, 8);
                prim.zlo[i] = static_cast<uint32_t>(zbits);
                prim.zhi[i] = static_cast<uint32_t>(zbits >> 32);
                prim.col[i] = packColor(*vs[i]);
                fogs |= static_cast<uint32_t>(vs[i]->fog) << (8 * i);
                prim.s[i] = vs[i]->s;
                prim.t[i] = vs[i]->t;
                prim.q[i] = vs[i]->q;
                prim.uv[i] = static_cast<uint32_t>(vs[i]->u) | (static_cast<uint32_t>(vs[i]->v) << 16);
            }
            prim.col[3] = fogs;
            {
                // Higher-resolution planes interpolate depth in single precision (double precision runs at a
                // fraction of the speed on consumer GPUs): z2 + 0.5 as an integer base and a fraction, and the
                // other vertices relative to z2. The native variant keeps the exact double-precision depth.
                static_assert(sizeof(v2.z) == 8, "vertex depth is a double");
                const double z2 = static_cast<double>(v2.z);
                const double zb = z2 + 0.5;
                const double fb = std::clamp(std::floor(zb), 0.0, 4294967295.0);
                const uint32_t baseU = static_cast<uint32_t>(fb);
                std::memcpy(&prim.aux[0], &baseU, 4);
                prim.aux[1] = static_cast<float>(static_cast<double>(v0.z) - z2);
                prim.aux[2] = static_cast<float>(static_cast<double>(v1.z) - z2);
                prim.aux[3] = static_cast<float>(zb - fb);
                // 8: those are exact and in range, so the native variant can use them too (interpolateZ).
                if (fb == std::floor(zb) && fb < 16777216.0 && static_cast<double>(prim.aux[1]) == static_cast<double>(v0.z) - z2 &&
                    static_cast<double>(prim.aux[2]) == static_cast<double>(v1.z) - z2 && static_cast<double>(prim.aux[3]) == zb - fb)
                    prim.hdr[3] |= 8u;
            }
        }
        return true;
    }
}

void GSCpuBackend::PreparePrim(GSPreparedPrim &out, const GSPrimitiveBatch &batch, const GSPrimitiveBatch *before, uint32_t scale)
{
    out.batch = &batch;
    out.sameState = before && before->vertexCount != 0u && std::memcmp(&before->state, &batch.state, sizeof(batch.state)) == 0;
    out.draws = out.drawsAny = batch.vertexCount != 0u && setupGpuPrim(batch, scale, out.prim);
    std::memcpy(out.reach, out.prim.box, sizeof(out.reach));
    out.inPlace = nullptr;
}

bool GSCpuBackend::PrepareMoving(GSPreparedPrim &out, GSOlderPrim &from, const GSPrimitiveBatch &batch, const GSPrimitiveBatch &older, bool sameTexels, const GSPrimitiveBatch *before, uint32_t scale)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    const uint32_t type = state.prim.type;
    if (batch.vertexCount < 3u || scale <= 1u || (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN))
        return false;
    out.batch = &batch;
    out.sameState = before && before->vertexCount != 0u && std::memcmp(&before->state, &state, sizeof(state)) == 0;
    GSGpuPrim &prim = out.prim;
    prim.hdr[0] = 2u, prim.hdr[1] = prim.hdr[2] = 0u, prim.hdr[3] = GSGpuRaster::kMoving;
    const float ax = older.state.context.xyoffset.ofx / 16.0f, ay = older.state.context.xyoffset.ofy / 16.0f;
    const float bx = ctx.xyoffset.ofx / 16.0f, by = ctx.xyoffset.ofy / 16.0f;
    const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
    from.how = (state.prim.tme && !state.prim.fst ? 1u : 0u) | (sameTexels ? 2u : 0u);
    from.shift = static_cast<uint32_t>(ofx) | static_cast<uint32_t>(ofy) << 16;
    float lowX = 1.0e9f, lowY = 1.0e9f, highX = -1.0e9f, highY = -1.0e9f;
    uint32_t fogs = 0u, olderFogs = 0u, least = 255u, most = 0u;
    for (int i = 0; i < 3; ++i)
    {
        const GSVertex &n = batch.vertices[i], &o = older.vertices[i];
        prim.vx[i] = n.x, prim.vy[i] = n.y; // the shader takes the offset off
        from.dx[i] = (o.x - ax) - (n.x - bx), from.dy[i] = (o.y - ay) - (n.y - by);
        const float nx = n.x - static_cast<float>(ofx), ny = n.y - static_cast<float>(ofy), ox = nx + from.dx[i], oy = ny + from.dy[i];
        lowX = std::min(lowX, std::min(nx, ox)), highX = std::max(highX, std::max(nx, ox));
        lowY = std::min(lowY, std::min(ny, oy)), highY = std::max(highY, std::max(ny, oy));
        uint64_t z[2];
        std::memcpy(&z[0], &n.z, 8), std::memcpy(&z[1], &o.z, 8);
        prim.zlo[i] = static_cast<uint32_t>(z[0]), prim.zhi[i] = static_cast<uint32_t>(z[0] >> 32);
        from.zlo[i] = static_cast<uint32_t>(z[1]), from.zhi[i] = static_cast<uint32_t>(z[1] >> 32);
        prim.col[i] = packColor(n), from.col[i] = packColor(o);
        if (state.prim.iip || i == 2)
        {
            least = std::min<uint32_t>(least, std::min(n.a, o.a));
            most = std::max<uint32_t>(most, std::max(n.a, o.a));
        }
        fogs |= static_cast<uint32_t>(n.fog) << (8 * i), olderFogs |= static_cast<uint32_t>(o.fog) << (8 * i);
        prim.s[i] = n.s, prim.t[i] = n.t, prim.q[i] = n.q;
        from.s[i] = o.s, from.t[i] = o.t, from.q[i] = o.q;
        prim.uv[i] = static_cast<uint32_t>(n.u) | (static_cast<uint32_t>(n.v) << 16);
    }
    prim.col[3] = fogs, from.col[3] = olderFogs;
    prim.zlo[3] = prim.zhi[3] = prim.uv[3] = 0u;
    prim.vx[3] = prim.vy[3] = prim.s[3] = prim.t[3] = prim.q[3] = 0.0f;
    prim.aux[0] = prim.aux[1] = prim.aux[2] = prim.aux[3] = 0.0f;
    const uint32_t alphas[4] = {least, most, 0u, 0u}; // in all the pictures in between, for FrontFlags
    std::memcpy(prim.aux2, alphas, sizeof(alphas));
    // Around the triangle wherever it is on the way: as setupGpuPrim, which only looks at the outermost corners.
    int minX = clampInt(floorToInt(lowX), ctx.scissor.x0, ctx.scissor.x1), maxX = clampInt(ceilToInt(highX), ctx.scissor.x0, ctx.scissor.x1);
    int minY = clampInt(floorToInt(lowY), ctx.scissor.y0, ctx.scissor.y1), maxY = clampInt(ceilToInt(highY), ctx.scissor.y0, ctx.scissor.y1);
    if (highX - lowX <= 63.0f && highY - lowY <= 63.0f)
    {
        constexpr float kSlack = 0.0625f; // a little more than there, for the rounding of what is in between
        minX = std::max(minX, ceilToInt(lowX - kSlack - 0.875f)), minY = std::max(minY, ceilToInt(lowY - kSlack - 0.875f));
        maxX = std::min(maxX, floorToInt(highX + kSlack - 0.125f)), maxY = std::min(maxY, floorToInt(highY + kSlack - 0.125f));
    }
    prim.box[0] = out.reach[0] = minX, prim.box[1] = out.reach[1] = minY, prim.box[2] = out.reach[2] = maxX, prim.box[3] = out.reach[3] = maxY;
    out.draws = out.drawsAny = minX <= maxX && minY <= maxY;
    return true;
}

namespace
{
    // The last primitive GpuSubmitUnlocked was given went to the GPU, for nothing but its drawing state: so do others with the same.
    thread_local bool t_plainlyQueued = false;
}

void GSCpuBackend::SubmitPrepared(const GSPreparedPrim *prims, size_t count)
{
    static const bool s_oneByOne = std::getenv("PS2X_GS_NO_RUNS") != nullptr;
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_vram)
        return;
    if (!m_gpu)
    {
        lock.unlock();
        for (size_t i = 0; i < count; ++i)
            SubmitNow(*prims[i].batch);
        return;
    }
    for (size_t i = 0; i < count; ++i)
        if (prims[i].batch->vertexCount != 0u)
        {
            if (i == 0u && prims[i].sameState) // relative to a primitive of an earlier call
            {
                GSPreparedPrim first = prims[i];
                first.sameState = false;
                GpuSubmitUnlocked(*first.batch, &first);
            }
            else
                GpuSubmitUnlocked(*prims[i].batch, &prims[i]);
            if (t_plainlyQueued && !s_oneByOne && i + 1u < count && prims[i + 1u].sameState)
                i += gsvk::QueueSame(*m_gpu, &prims[i + 1u], count - i - 1u);
        }
}

// prepared: from SubmitPrepared, whose primitives all come through here in order; so its sameState can be used from the
// second one of a call on (the first compares, as something else may have been drawn since).
void GSCpuBackend::GpuSubmitUnlocked(const GSPrimitiveBatch &batch, const GSPreparedPrim *prepared)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    t_plainlyQueued = false;
    if (state.prim.tme && skipTbp0Draw(ctx.tex0.tbp0))
        return;
    // Models arrive as thousands of triangles in a row with the same drawing state. Everything that follows from the
    // state alone (page ranges, why it can't go to the GPU, the shader's state record) is worked out once per run.
    struct StateRun
    {
        bool valid = false, gpuStateValid = false;
        uint32_t clutEntries = 0u;
        int cpuReason = -1;
        GSDrawState state;
        PixelPipeline pipe;
        PageSpan frame, depth, texture;
        uint32_t frameMask = 0u, depthMask = 0u, frameKey = 0u, depthKey = 0u, textureMask = 0u;
        GSGpuState gpuState{};
    };
    static thread_local StateRun run; // a pure function of the state: nothing in it can go stale
    const bool sameRun = run.valid && ((prepared && prepared->sameState) || std::memcmp(&run.state, &state, sizeof(state)) == 0);
    if (!sameRun)
    {
        std::memcpy(&run.state, &state, sizeof(state)); // the padding too, for the comparison
        run.pipe = MakePixelPipeline(state);
        run.pipe.state = &run.state;
        run.clutEntries = state.prim.tme && isIndexedClutPsm(ctx.tex0.psm) ? clutEntryMask(ctx.tex0) : 0u;
        run.gpuStateValid = false;
        run.valid = true;
    }
    if (run.clutEntries != 0u && g_deferredCluts[m_secondary ? 1 : 0].owner == this)
        ResolveDeferredClut(run.clutEntries);
    const PixelPipeline &pipe = run.pipe;
    const uint32_t type = state.prim.type;
    const bool usesDepth = pipe.ztestMethod >= 2u || !ctx.zbuf.zmask;

    const uint32_t maxX = ctx.scissor.x1;
    const uint32_t maxY = ctx.scissor.y1;
    if (!sameRun)
    {
        run.frame = pageSpan(pipe.fbp, pipe.fbw, pipe.fpsm, 0u, 0u, maxX, maxY);
        run.depth = usesDepth ? pageSpan(pipe.zbp, pipe.fbw, pipe.zpsm, 0u, 0u, maxX, maxY) : PageSpan{};
        run.frameMask = gpuWriteMask(pipe.fpsm, ctx.frame.fbmsk);
        run.depthMask = gpuWriteMask(pipe.zpsm, 0u);
        run.frameKey = gpuTargetKey(pipe.fpsm, pipe.fbp, pipe.fbw);
        run.depthKey = gpuTargetKey(pipe.zpsm, pipe.zbp, pipe.fbw);
    }
    const PageSpan frame = run.frame, depth = run.depth;
    const uint32_t frameMask = run.frameMask, depthMask = run.depthMask, frameKey = run.frameKey, depthKey = run.depthKey;
    PageSpan texture = sameRun ? run.texture : PageSpan{};
    uint32_t textureMask = sameRun ? run.textureMask : 0u;
    if (state.prim.tme && !sameRun)
    {
        // Texels the wrap modes can reach (every fetch goes through wrapTextureCoordinate): REGION_CLAMP
        // stops at MAXU, REGION_REPEAT at MINU | MAXU. A flat 1024 for the region modes made atlas textures
        // high in GS memory wrap around to page 0 and "overlap" the frame buffer, so they were drawn on the CPU.
        const uint64_t clampReg = ctx.clamp;
        auto axisExtent = [](uint32_t mode, uint32_t size, uint32_t regionMin, uint32_t regionMax) -> uint32_t {
            if (mode == 2u)
                return regionMax + 1u;
            if (mode == 3u)
                return (regionMin | regionMax) + 1u;
            return std::max<uint32_t>(size, 1u);
        };
        const uint32_t extentU = axisExtent(static_cast<uint32_t>(clampReg & 0x3u), state.textureWidth,
                                            static_cast<uint32_t>((clampReg >> 4) & 0x3FFu), static_cast<uint32_t>((clampReg >> 14) & 0x3FFu));
        const uint32_t extentV = axisExtent(static_cast<uint32_t>((clampReg >> 2) & 0x3u), state.textureHeight,
                                            static_cast<uint32_t>((clampReg >> 24) & 0x3FFu), static_cast<uint32_t>((clampReg >> 34) & 0x3FFu));
        texture = pageSpan(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u, 0u, extentU - 1u, extentV - 1u);
        textureMask = gpuReadMask(ctx.tex0.psm);
    }

    // Kept on the CPU: lines, unusual target formats, primitives sampling what they draw (the CPU's
    // texture page cache decides what they see), and colour and depth sharing pages through different layouts.
    int cpuReason = -1;
    if (sameRun)
        cpuReason = run.cpuReason;
    else if (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP || type > GS_PRIM_SPRITE)
        cpuReason = 0;
    else if (!gpuTargetFormat(pipe.fpsm) || (usesDepth && !gpuTargetFormat(pipe.zpsm)))
        cpuReason = 2;
    else if (state.prim.tme && (spanMasksOverlap(texture, textureMask, frame, frameMask) ||
                                (usesDepth && spanMasksOverlap(texture, textureMask, depth, depthMask))))
        cpuReason = 1;
    else if (usesDepth && frameKey != depthKey && spansOverlap(frame, depth))
        cpuReason = 3;
    if (!sameRun)
    {
        run.texture = texture;
        run.textureMask = textureMask;
        run.cpuReason = cpuReason;
    }
    // The spans above cover everything the texture and the scissor could reach. A sprite that copies one part
    // of a buffer to another (the game's 1x1 visibility probes: hundreds per frame) doesn't read what it
    // draws: with its exact rectangles it stays on the GPU, where the CPU path waited for a read-back each
    // time. When both share a page, Queue's page rules keep it apart from whatever writes that page.
    // PS2X_GS_PROBES_CPU=1 reverts.
    constexpr uint32_t kMaxTight = 8u;
    std::array<PageSpan, kMaxTight> tightWrite{}, tightRead{};
    uint32_t tightWrites = 0u, tightReads = 0u;
    static const bool s_probesCpu = [] { const char *e = std::getenv("PS2X_GS_PROBES_CPU"); return e && e[0] == '1'; }();
    if (cpuReason == 1 && !s_probesCpu && type == GS_PRIM_SPRITE && state.prim.fst && !usesDepth && batch.vertexCount >= 2u &&
        (ctx.clamp & 0xAu) == 0u) // CLAMP or REPEAT only: neither moves a texel inside the texture
    {
        const GSVertex &a = batch.vertices[0], &b = batch.vertices[1];
        const int ofx0 = ctx.xyoffset.ofx >> 4, ofy0 = ctx.xyoffset.ofy >> 4;
        int ax = static_cast<int>(a.x) - ofx0, ay = static_cast<int>(a.y) - ofy0, bx = static_cast<int>(b.x) - ofx0, by = static_cast<int>(b.y) - ofy0;
        float unusedU0 = 0.0f, unusedV0 = 0.0f, unusedU1 = 0.0f, unusedV1 = 0.0f;
        alignSprite(state, a, b, ax, ay, bx, by, unusedU0, unusedV0, unusedU1, unusedV1); // the pixels it draws
        const int dx0 = std::max<int>(std::min(ax, bx), ctx.scissor.x0), dy0 = std::max<int>(std::min(ay, by), ctx.scissor.y0);
        const int dx1 = std::min<int>(std::max(std::min(ax, bx), std::max(ax, bx) - 1), ctx.scissor.x1);
        const int dy1 = std::min<int>(std::max(std::min(ay, by), std::max(ay, by) - 1), ctx.scissor.y1);
        const int pad = state.linearFilter ? 1 : 0;
        int tx0 = static_cast<int>(std::min(a.u, b.u) >> 4) - pad, ty0 = static_cast<int>(std::min(a.v, b.v) >> 4) - pad;
        // Filtering at texel 0 also reaches texel -1: the first one again (CLAMP) or the last one (REPEAT).
        const bool wrapLeft = tx0 < 0 && (ctx.clamp & 1u) == 0u, wrapTop = ty0 < 0 && (ctx.clamp & 4u) == 0u;
        tx0 = std::max(tx0, 0);
        ty0 = std::max(ty0, 0);
        const int tx1 = static_cast<int>(std::max(a.u, b.u) >> 4) + pad, ty1 = static_cast<int>(std::max(a.v, b.v) >> 4) + pad;
        if (dx0 <= dx1 && dy0 <= dy1 && tx1 < state.textureWidth && ty1 < state.textureHeight)
        {
            bool fits = true;
            // Rows as wide as the buffer follow each other: one span (a whole movie picture is 16 rows).
            auto add = [&](std::array<PageSpan, kMaxTight> &list, uint32_t &count, const PageSpan &span) {
                if (count != 0u && span.first >= list[count - 1u].first && span.first <= list[count - 1u].first + list[count - 1u].count)
                    list[count - 1u].count = std::max(list[count - 1u].count, span.first + span.count - list[count - 1u].first);
                else if (count < kMaxTight)
                    list[count++] = span;
                else
                    fits = false;
            };
            forRectPageRows(pipe.fbp, pipe.fbw, pipe.fpsm, dx0, dy0, dx1, dy1, [&](const PageSpan &span) { add(tightWrite, tightWrites, span); });
            auto readRect = [&](uint32_t rx0, uint32_t ry0, uint32_t rx1, uint32_t ry1) {
                forRectPageRows(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, rx0, ry0, rx1, ry1, [&](const PageSpan &span) { add(tightRead, tightReads, span); });
            };
            readRect(tx0, ty0, tx1, ty1);
            const uint32_t lastU = state.textureWidth - 1u, lastV = state.textureHeight - 1u;
            if (wrapLeft)
                readRect(lastU, ty0, lastU, ty1);
            if (wrapTop)
                readRect(tx0, lastV, tx1, lastV);
            if (wrapLeft && wrapTop)
                readRect(lastU, lastV, lastU, lastV);
            bool sharePage = false;
            for (uint32_t i = 0; i < tightWrites; ++i)
                for (uint32_t j = 0; j < tightReads; ++j)
                    sharePage = sharePage || spansOverlap(tightWrite[i], tightRead[j]);
            const bool sameBuffer = ctx.tex0.tbp0 == pipe.fbp && ctx.tex0.tbw == pipe.fbw && ctx.tex0.psm == pipe.fpsm;
            const bool apart = !wrapLeft && !wrapTop && (tx1 < dx0 || tx0 > dx1 || ty1 < dy0 || ty0 > dy1);
            if (fits && (!sharePage || (sameBuffer && apart)))
                cpuReason = -1;
        }
        if (cpuReason >= 0)
            tightWrites = tightReads = 0u;
    }
    // Triangles showing the other frame buffer (see-through and distortion effects): a 512-line texture over a
    // 448-line picture runs into the depth buffer behind it, but the corners' coordinates stay in the picture.
    // Every texel lies between the corners' (all q of one sign), so only those rows count as read.
    if (cpuReason == 1 && !s_probesCpu && type != GS_PRIM_SPRITE && type != GS_PRIM_POINT && batch.vertexCount >= 3u)
    {
        float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
        bool good = true;
        const bool negative = batch.vertices[0].q < 0.0f;
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            float u, w;
            if (state.prim.fst)
            {
                u = static_cast<float>(v.u) / 16.0f;
                w = static_cast<float>(v.v) / 16.0f;
            }
            else
            {
                good = good && std::fabs(v.q) > 1e-12f && (v.q < 0.0f) == negative;
                const float q = good ? std::fabs(v.q) : 1.0f; // the rasterizers divide by |q|
                u = v.s / q * static_cast<float>(state.textureWidth);
                w = v.t / q * static_cast<float>(state.textureHeight);
            }
            good = good && std::isfinite(u) && std::isfinite(w);
            u0 = std::min(u0, u); u1 = std::max(u1, u); v0 = std::min(v0, w); v1 = std::max(v1, w);
        }
        const uint32_t wrapU = static_cast<uint32_t>(ctx.clamp & 3u), wrapV = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
        const float tw = static_cast<float>(state.textureWidth), th = static_cast<float>(state.textureHeight);
        good = good && wrapU < 2u && wrapV < 2u && (wrapU == 1u || (u0 >= 1.0f && u1 <= tw - 1.0f)) && (wrapV == 1u || (v0 >= 1.0f && v1 <= th - 1.0f));
        if (good)
        {
            const float pad = state.linearFilter ? 0.5f : 0.0f;
            const uint32_t tx0 = static_cast<uint32_t>(std::clamp(std::floor(u0 - pad), 0.0f, tw - 1.0f));
            const uint32_t ty0 = static_cast<uint32_t>(std::clamp(std::floor(v0 - pad), 0.0f, th - 1.0f));
            // A corner exactly on the picture's lower edge samples the last line inside it.
            const uint32_t tx1 = static_cast<uint32_t>(std::clamp(std::ceil(u1) - 1.0f, static_cast<float>(tx0), tw - 1.0f));
            const uint32_t ty1 = static_cast<uint32_t>(std::clamp(std::ceil(v1) - 1.0f, static_cast<float>(ty0), th - 1.0f));
            const PageSpan part = pageSpan(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, tx0, ty0, tx1, ty1);
            if (!spanMasksOverlap(part, textureMask, frame, frameMask) && !(usesDepth && spanMasksOverlap(part, textureMask, depth, depthMask)))
            {
                texture = part;
                cpuReason = -1;
                if (usesDepth && frameKey != depthKey && spansOverlap(frame, depth))
                    cpuReason = 3;
            }
        }
    }
    if (cpuReason >= 0 && prepared && prepared->inPlace)
    {
        GSPreparedPrim there = *prepared;
        there.batch = prepared->inPlace(*prepared);
        there.inPlace = nullptr;
        there.sameState = true;
        GpuSubmitUnlocked(*there.batch, &there);
        return;
    }
    if (cpuReason >= 0)
    {
        // PS2X_GS_FEEDBACK_LOG=N: describe the first N primitives kept on the CPU (what they read and write).
        static const int s_fbLog = [] { const char *e = std::getenv("PS2X_GS_FEEDBACK_LOG"); return e ? std::atoi(e) : 0; }();
        static int s_fbLogged = 0;
        if (s_fbLogged < s_fbLog)
        {
            ++s_fbLogged;
            float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f, x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (uint32_t i = 0; i < batch.vertexCount && i < 3u; ++i)
            {
                const auto &v = batch.vertices[i];
                const float vx = static_cast<float>(v.x) - static_cast<float>(ctx.xyoffset.ofx >> 4), vy = static_cast<float>(v.y) - static_cast<float>(ctx.xyoffset.ofy >> 4);
                const float vu = state.prim.fst ? static_cast<float>(v.u) / 16.0f : static_cast<float>(v.s) * state.textureWidth / std::max(1e-6f, static_cast<float>(v.q));
                const float vv = state.prim.fst ? static_cast<float>(v.v) / 16.0f : static_cast<float>(v.t) * state.textureHeight / std::max(1e-6f, static_cast<float>(v.q));
                x0 = std::min(x0, vx); x1 = std::max(x1, vx); y0 = std::min(y0, vy); y1 = std::max(y1, vy);
                u0 = std::min(u0, vu); u1 = std::max(u1, vu); v0 = std::min(v0, vv); v1 = std::max(v1, vv);
            }
            std::fprintf(stderr, "[gs:cpuprim] reason=%d type=%u fbp=0x%x fbw=%u fpsm=0x%x tex tbp=0x%x tbw=%u tpsm=0x%x %ux%u fst=%u filt=%u abe=%u "
                                 "xy=(%.1f,%.1f)-(%.1f,%.1f) uv=(%.1f,%.1f)-(%.1f,%.1f) zte=%u verts=%u scissor=(%u,%u)-(%u,%u)\n",
                         cpuReason, type, pipe.fbp, pipe.fbw, pipe.fpsm, ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, state.textureWidth,
                         state.textureHeight, state.prim.fst ? 1u : 0u, static_cast<unsigned>((ctx.tex1 >> 5) & 1u), state.prim.abe ? 1u : 0u,
                         x0, y0, x1, y1, u0, v0, u1, v1, usesDepth ? 1u : 0u, batch.vertexCount, ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1, ctx.scissor.y1);
        }
        ++m_gpuCpuPrims[cpuReason];
        // A primitive sampling what it draws stays on the CPU for GS memory (exact), and at a higher
        // internal resolution is also queued for the planes alone, which keep their pixels meanwhile:
        // marking its pages native wiped the high-resolution picture under every such primitive (combat).
        const bool mirror = cpuReason == 1 && m_gpu->Scale() > 1u;
        // Only the pages the primitive can touch: its box (inside the scissor) for the targets, and for
        // sprites the texels it samples. Marking the whole scissor turned the whole picture back to native
        // resolution (and read it all back) for every 1x1 probe the game draws off screen.
        bool frameRect = false, texRect = false, emptyRect = false;
        uint32_t rx0 = 0u, ry0 = 0u, rx1 = 0u, ry1 = 0u, tu0 = 0u, tv0 = 0u, tu1 = 0u, tv1 = 0u;
        if (batch.vertexCount > 0u)
        {
            // Vertex positions are in GS primitive space: the window position is minus XYOFFSET.
            const float ofxF = static_cast<float>(ctx.xyoffset.ofx >> 4);
            const float ofyF = static_cast<float>(ctx.xyoffset.ofy >> 4);
            float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
            for (uint32_t i = 0; i < batch.vertexCount; ++i)
            {
                minX = std::min(minX, batch.vertices[i].x - ofxF);
                maxX = std::max(maxX, batch.vertices[i].x - ofxF);
                minY = std::min(minY, batch.vertices[i].y - ofyF);
                maxY = std::max(maxY, batch.vertices[i].y - ofyF);
            }
            const float sx0 = ctx.scissor.x0, sy0 = ctx.scissor.y0;
            const float bx0 = std::max(sx0, std::floor(minX) - 1.0f), by0 = std::max(sy0, std::floor(minY) - 1.0f);
            const float bx1 = std::min(static_cast<float>(maxX), static_cast<float>(ctx.scissor.x1)), by1 = std::min(static_cast<float>(maxY), static_cast<float>(ctx.scissor.y1));
            const float cx1 = std::min(static_cast<float>(ctx.scissor.x1), std::ceil(bx1) + 1.0f);
            const float cy1 = std::min(static_cast<float>(ctx.scissor.y1), std::ceil(by1) + 1.0f);
            const bool finite = std::isfinite(minX) && std::isfinite(maxX) && std::isfinite(minY) && std::isfinite(maxY);
            if (finite && (bx0 > cx1 || by0 > cy1))
                emptyRect = true; // entirely outside the scissor: draws nothing
            else if (finite)
            {
                rx0 = static_cast<uint32_t>(bx0);
                ry0 = static_cast<uint32_t>(by0);
                rx1 = static_cast<uint32_t>(cx1);
                ry1 = static_cast<uint32_t>(cy1);
                frameRect = true;
            }
            if (state.prim.tme && type == GS_PRIM_SPRITE && state.prim.fst)
            {
                float minU = 1e30f, minV = 1e30f, maxU = -1e30f, maxV = -1e30f;
                for (uint32_t i = 0; i < batch.vertexCount; ++i)
                {
                    minU = std::min(minU, batch.vertices[i].u / 16.0f);
                    maxU = std::max(maxU, batch.vertices[i].u / 16.0f);
                    minV = std::min(minV, batch.vertices[i].v / 16.0f);
                    maxV = std::max(maxV, batch.vertices[i].v / 16.0f);
                }
                const float tw = static_cast<float>(std::max<uint32_t>(state.textureWidth, 1u));
                const float th = static_cast<float>(std::max<uint32_t>(state.textureHeight, 1u));
                const float u0 = std::floor(minU) - 1.0f, v0 = std::floor(minV) - 1.0f, u1 = std::ceil(maxU) + 1.0f, v1 = std::ceil(maxV) + 1.0f;
                // Inside the texture only (no wrapping or clamping to reason about); otherwise the whole span.
                if (u0 >= 0.0f && v0 >= 0.0f && u1 < tw && v1 < th)
                {
                    tu0 = static_cast<uint32_t>(u0);
                    tv0 = static_cast<uint32_t>(v0);
                    tu1 = static_cast<uint32_t>(u1);
                    tv1 = static_cast<uint32_t>(v1);
                    texRect = true;
                }
            }
        }
        if (emptyRect)
        {
            if (!mirror)
                g_cpuWriteWhy[0].fetch_add(1u, std::memory_order_relaxed);
        }
        else if (frameRect)
        {
            if (!mirror)
                noteNativeWrite(0u);
            GpuCpuWrite(pipe.fbp, pipe.fbw, pipe.fpsm, rx0, ry0, rx1, ry1, mirror);
            if (usesDepth)
            {
                g_nativeWhy = 0u;
                GpuCpuWrite(pipe.zbp, pipe.fbw, pipe.zpsm, rx0, ry0, rx1, ry1, mirror);
            }
        }
        else
        {
            m_gpu->SetReadbackTag(8u, pipe.fbp, pipe.fpsm, static_cast<uint32_t>(cpuReason), type);
            m_gpu->CpuWrite(frame.first, frame.count, mirror);
            if (usesDepth)
                m_gpu->CpuWrite(depth.first, depth.count, mirror);
            if (!mirror)
            {
                g_cpuWriteWhy[1].fetch_add(1u, std::memory_order_relaxed);
                const NativeWriteTag tag{1u, pipe.fbp, pipe.fbw, pipe.fpsm, 0u, 0u, maxX, maxY};
                for (uint32_t i = 0; i < frame.count; ++i)
                    g_nativeTag[(frame.first + i) % 512u] = tag;
            }
            static int s_wholeLogged = 0;
            if (s_fbLog > 0 && s_wholeLogged < 20)
            {
                ++s_wholeLogged;
                std::fprintf(stderr, "[gs:cpuprim] whole-target fallback: reason=%d type=%u verts=%u v0=(%.1f,%.1f) v1=(%.1f,%.1f) ofs=(%u,%u) scissor=(%u,%u)-(%u,%u)\n",
                             cpuReason, type, batch.vertexCount, batch.vertices[0].x, batch.vertices[0].y, batch.vertices[1].x, batch.vertices[1].y,
                             ctx.xyoffset.ofx >> 4, ctx.xyoffset.ofy >> 4, ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1, ctx.scissor.y1);
            }
        }
        if (state.prim.tme)
        {
            const ReadbackTag readbackTag(*m_gpu, 5u, ctx.tex0.tbp0, ctx.tex0.psm, static_cast<uint32_t>(state.textureWidth), static_cast<uint32_t>(state.textureHeight));
            if (texRect)
                GpuCpuRead(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, tu0, tv0, tu1, tv1);
            else
                m_gpu->CpuRead(texture.first, texture.count);
        }
        m_texturePageCache.Invalidate();
        DrawPrimitive(batch);
        m_texturePageCache.Invalidate();
        if (!mirror)
            return;
        // Fall through: the same primitive for the planes only (Queue(..., shadowOnly)).
    }
    const bool shadowOnly = cpuReason >= 0;
    if (!m_secondary && g_texLogFrame >= 0 && state.prim.tme && state.prim.abe)
    {
        // PS2X_GS_TEX_LOG=N: what the blended textures of the N-th captured picture look like.
        const uint32_t n = type == GS_PRIM_SPRITE ? 2u : 3u;
        const uint32_t wrap = static_cast<uint32_t>(ctx.clamp & 0xFu);
        auto &e = g_texLog[{ctx.tex0.tbp0, ctx.tex0.psm, static_cast<uint32_t>(state.textureWidth), static_cast<uint32_t>(state.textureHeight), type,
                            static_cast<uint32_t>(ctx.alpha & 0xFFu), static_cast<uint32_t>(ctx.test), (state.prim.fst ? 1u : 0u) | (state.linearFilter ? 2u : 0u) | (ctx.zbuf.zmask ? 4u : 0u) | (wrap << 4) |
                                (static_cast<uint32_t>(ctx.tex0.tfx) << 8) | (state.prim.fge ? 0x1000u : 0u)}];
        if (e.count++ == 0u)
            e.x0 = e.y0 = 1e9f, e.x1 = e.y1 = -1e9f;
        float bx0 = 1e9f, bx1 = -1e9f, bu0 = 1e9f, bu1 = -1e9f;
        for (uint32_t i = 0; i < n; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            const float x = static_cast<float>(v.x) - static_cast<float>(ctx.xyoffset.ofx >> 4), y = static_cast<float>(v.y) - static_cast<float>(ctx.xyoffset.ofy >> 4);
            const float u = state.prim.fst ? static_cast<float>(v.u) / 16.0f : v.s / v.q * static_cast<float>(state.textureWidth);
            e.x0 = std::min(e.x0, x); e.x1 = std::max(e.x1, x); e.y0 = std::min(e.y0, y); e.y1 = std::max(e.y1, y);
            bx0 = std::min(bx0, x); bx1 = std::max(bx1, x); bu0 = std::min(bu0, u); bu1 = std::max(bu1, u);
        }
        e.width += bx1 - bx0;
        e.texels += bu1 - bu0;
        e.z = static_cast<double>(batch.vertices[0].z);
        e.a = batch.vertices[0].a;
        static const char *const s_fontDump = std::getenv("PS2X_GS_FONT_DUMP"); // <prefix>: the font's texels and where its letters go
        static bool s_fontDone = false;
        if (s_fontDump && type == GS_PRIM_SPRITE && state.textureWidth == 256 && isEightBitIndexedPsm(ctx.tex0.psm) && state.prim.fst)
        {
            const std::string prefix = s_fontDump;
            if (!s_fontDone)
            {
                s_fontDone = true;
                uint32_t palette[256];
                ExpandClut(state, palette);
                std::vector<uint32_t> texels(static_cast<size_t>(state.textureWidth) * state.textureHeight);
                m_texturePageCache.Invalidate();
                for (uint32_t y = 0; y < state.textureHeight; ++y)
                    for (uint32_t x = 0; x < state.textureWidth; ++x)
                        texels[y * state.textureWidth + x] = palette[GSMem::ReadTexture(m_texturePageCache, m_vram, ctx.tex0.psm, ctx.tex0.tbp0, ctx.tex0.tbw, x, y) & 0xFFu];
                std::ofstream(prefix + ".rgba", std::ios::binary).write(reinterpret_cast<const char *>(texels.data()), static_cast<std::streamsize>(texels.size() * 4u));
            }
            const GSVertex &a = batch.vertices[0], &b = batch.vertices[1];
            std::ofstream(prefix + ".txt", std::ios::app) << a.x - (ctx.xyoffset.ofx >> 4) << ' ' << a.y - (ctx.xyoffset.ofy >> 4) << ' ' << b.x - (ctx.xyoffset.ofx >> 4) << ' '
                                                          << b.y - (ctx.xyoffset.ofy >> 4) << ' ' << a.u / 16.0f << ' ' << a.v / 16.0f << ' ' << b.u / 16.0f << ' ' << b.v / 16.0f << ' '
                                                          << static_cast<int>(b.r) << ' ' << static_cast<int>(b.g) << ' ' << static_cast<int>(b.b) << ' ' << static_cast<int>(b.a) << ' ' << static_cast<int>(ctx.tex0.tfx) << '\n';
        }
    }

    GSGpuPrim own;
    if (prepared ? !prepared->drawsAny : !setupGpuPrim(batch, m_gpu->Scale(), own))
        return;
    const GSGpuPrim &prim = prepared ? prepared->prim : own;

    GSGpuState &gpuState = run.gpuState;
    const bool buildState = !run.gpuStateValid;
    if (buildState)
    {
    gpuState = GSGpuState{};
    gpuState.frame[0] = pipe.fbp;
    gpuState.frame[1] = pipe.fbw;
    gpuState.frame[2] = pipe.fpsm;
    gpuState.frame[3] = ctx.frame.fbmsk;
    gpuState.zbuf[0] = pipe.zbp;
    gpuState.zbuf[1] = pipe.zpsm;
    gpuState.zbuf[2] = ctx.zbuf.zmask ? 1u : 0u;
    gpuState.zbuf[3] = pipe.ztestMethod;
    uint32_t flags = 0u;
    flags |= state.prim.abe ? GSGpuFlags::kAbe : 0u;
    flags |= state.pabe ? GSGpuFlags::kPabe : 0u;
    flags |= pipe.fbaSetsAlpha ? GSGpuFlags::kFbaSetsAlpha : 0u;
    flags |= pipe.destinationAlphaTestNeedsRead ? GSGpuFlags::kDestAlphaRead : 0u;
    flags |= pipe.fge ? GSGpuFlags::kFge : 0u;
    flags |= state.prim.iip ? GSGpuFlags::kIip : 0u;
    flags |= state.prim.tme ? GSGpuFlags::kTme : 0u;
    flags |= state.prim.fst ? GSGpuFlags::kFst : 0u;
    gpuState.pipe[0] = static_cast<uint32_t>(ctx.test);
    gpuState.pipe[1] = static_cast<uint32_t>(pipe.asel) | (static_cast<uint32_t>(pipe.bsel) << 2) | (static_cast<uint32_t>(pipe.csel) << 4) |
                       (static_cast<uint32_t>(pipe.dsel) << 6) | (static_cast<uint32_t>(pipe.fix) << 8);
    gpuState.pipe[2] = flags;
    gpuState.pipe[3] = static_cast<uint32_t>(state.fogR) | (static_cast<uint32_t>(state.fogG) << 8) | (static_cast<uint32_t>(state.fogB) << 16);
    gpuState.scissor[0] = ctx.scissor.x0;
    gpuState.scissor[1] = ctx.scissor.x1;
    gpuState.scissor[2] = ctx.scissor.y0;
    gpuState.scissor[3] = ctx.scissor.y1;
    run.gpuStateValid = true;
    }
    const uint32_t *clut = nullptr;
    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const uint64_t clamp = ctx.clamp;
        if (buildState)
        {
        gpuState.tex[0] = tex.tbp0;
        gpuState.tex[1] = tex.tbw;
        gpuState.tex[2] = tex.psm;
        gpuState.tex[3] = static_cast<uint32_t>(tex.tcc) | (static_cast<uint32_t>(tex.tfx) << 8) | (state.linearFilter ? (1u << 16) : 0u);
        gpuState.tex2[0] = state.textureWidth;
        gpuState.tex2[1] = state.textureHeight;
        gpuState.tex2[2] = static_cast<uint32_t>(clamp & 0x3u) | (static_cast<uint32_t>((clamp >> 2) & 0x3u) << 8);
        gpuState.tex2[3] = static_cast<uint32_t>(state.texa.ta0) | (state.texa.aem ? (1u << 8) : 0u) | (static_cast<uint32_t>(state.texa.ta1) << 16);
        gpuState.region[0] = static_cast<uint32_t>((clamp >> 4) & 0x3FFu);
        gpuState.region[1] = static_cast<uint32_t>((clamp >> 14) & 0x3FFu);
        gpuState.region[2] = static_cast<uint32_t>((clamp >> 24) & 0x3FFu);
        gpuState.region[3] = static_cast<uint32_t>((clamp >> 34) & 0x3FFu);
        }
        if (isFourBitIndexedPsm(tex.psm) || isEightBitIndexedPsm(tex.psm))
        {
            // The palette as MakeTextureSampler expands it for this draw.
            const uint64_t params = static_cast<uint64_t>(tex.cpsm) | (static_cast<uint64_t>(tex.csm) << 8) |
                                    (static_cast<uint64_t>(tex.csa) << 16) | (static_cast<uint64_t>(tex.psm) << 24) |
                                    (static_cast<uint64_t>(state.texa.ta0) << 32) | (static_cast<uint64_t>(state.texa.ta1) << 40) |
                                    (static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 48);
            if (m_gpuClutGeneration != m_clutGeneration || m_gpuClutParams != params)
            {
                ExpandClut(state, m_gpuClut.data());
                m_gpuClutGeneration = m_clutGeneration;
                m_gpuClutParams = params;
                ++m_gpuClutKey;
            }
            clut = m_gpuClut.data();
        }
    }

    gsvk::From(*m_gpu, prepared);
    GSGpuRaster::PageAccess writes[2];
    uint32_t writeCount = 0u;
    writes[writeCount++] = {frame.first, frame.count, frameMask, frameKey};
    if (usesDepth)
        writes[writeCount++] = {depth.first, depth.count, depthMask, depthKey};
    if (tightWrites != 0u)
    {
        std::array<GSGpuRaster::PageAccess, kMaxTight> tw{}, tr{};
        for (uint32_t i = 0; i < tightWrites; ++i)
            tw[i] = {tightWrite[i].first, tightWrite[i].count, frameMask, frameKey};
        for (uint32_t i = 0; i < tightReads; ++i)
            tr[i] = {tightRead[i].first, tightRead[i].count, textureMask, 0u};
        m_gpu->Queue(prim, gpuState, clut, m_gpuClutKey, tw.data(), tightWrites, tr.data(), tightReads, false);
        return;
    }
    GSGpuRaster::PageAccess read{texture.first, texture.count, textureMask, 0u};
    m_gpu->Queue(prim, gpuState, clut, m_gpuClutKey, writes, writeCount, &read, state.prim.tme ? 1u : 0u, shadowOnly);
    t_plainlyQueued = run.cpuReason < 0;
}
