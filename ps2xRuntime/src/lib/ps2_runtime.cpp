#include "ps2_verbose_logs.h"
#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_mtvu.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/CD.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Syscalls/RPC.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_audio_stream.h"
#include "ps2x/iop/iop_subsystem.h"
#include "runtime/mok_pc_settings.h"
#include "runtime/mok_quit.h"
#include "runtime/gs/gs_hires.h"
#include "mok_hires_present.h"
#include "mok_fps_counter.h"
#include "mok_mem_log.h"
#include "vk/mok_vk_game.h"
#include "gs/gs_vk_raster.h"
#include "rlgl.h"
#include "runtime/mok_hud_aspect.h"
#include "mok_crash_report.h"

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <cmath>
#include <filesystem>
#include <vector>
#include <sstream>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

void gsRequestRecording(); // gs_cpu_backend.cpp

namespace ps2_stubs
{
    void resetSifState();
}

extern uint64_t g_eeCheckpointYields;       // EeScheduler.cpp; EE thread only
static uint64_t g_guestJumpsToScheduler = 0u; // jumps handed to the scheduler; EE thread only

// PS2X_PERF_LOG timing counters. dispatchGuestBranch is the single choke point for every
// inter-function transfer, so subtracting the time spent here and in the checkpoint path from
// the wall clock says whether a slow scene is guest work (inside targetFn) or emulator overhead.
// Only the outermost dispatch is timed: guest functions nest arbitrarily deep, so summing every
// level inflates the total past 100% of wall time.
static std::atomic<uint64_t> g_statDispatchCalls{0u};
static std::atomic<uint64_t> g_statDispatchTicks{0u};
static std::atomic<uint64_t> g_statDispatchBodyTicks{0u};
static std::atomic<uint64_t> g_statDispatchRootCalls{0u};
static std::atomic<uint64_t> g_statDispatchRootTicks{0u};
static thread_local uint32_t t_statDispatchDepth = 0u;

// Which opt-in diagnostics of the dispatch path are on. Everything they guard is skipped with one test
// each when unset, instead of a function-local static check per feature on every guest call.
static bool mokAnyEnvSet(std::initializer_list<const char *> names)
{
    for (const char *name : names)
        if (std::getenv(name) != nullptr)
            return true;
    return false;
}
// Timing counters and return traces around a dispatch (dispatchGuestBranch).
static const bool g_dispatchStats = mokAnyEnvSet({"PS2X_PERF_LOG", "PS2X_INCL_PROF", "PS2X_SELF_PROF", "MOK_TRACE_RET", "MOK_TC_CHECK"});
// Entry traces (dispatchGuestBranchImpl).
static const bool g_dispatchTraces = mokAnyEnvSet({"PS2X_TRACE_DISPATCH", "MOK_ABORT_TRACE", "MOK_MOVIE_TRACE", "MOK_LEVEL_WATCH",
                                                   "MOK_TRAIN_TRACE", "MOK_TRACE_FUNCS", "MOK_CALL_HIST"});

// MOK_VU_PROF=1: wall time and VU cycle count spent in the VU1 microprogram interpreter
// (called synchronously from the VIF1 MSCAL/MSCNT handlers). Diagnostic only, default off.
static const bool g_mokVuProfEnabled = []() {
    const char *v = std::getenv("MOK_VU_PROF");
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}();
// MOK_VU_CAPTURE=<file>: record VU1 microprogram runs for offline replay (ps2x_tests "VU1 replay"
// with MOK_VU_REPLAY=<file>). After vsync tick MOK_VU_CAPTURE_AFTER (default 6200) the next
// MOK_VU_CAPTURE_COUNT (default 1500) MSCAL/MSCNT runs are written as:
//   u32 magic 'VUC1', u32 kind (0 MSCAL, 1 MSCNT), u32 startPC, u32 top, u32 itop, u32 stateSize,
//   VU1State before, code[PS2_VU1_CODE_SIZE], data[PS2_VU1_DATA_SIZE], VU1State after, data after.
struct MokVuCapture
{
    FILE *file = nullptr;
    uint64_t afterTick = 6200u;
    uint32_t remaining = 0u;
    bool active = false;
    VU1State before{};
    std::vector<uint8_t> code;
    std::vector<uint8_t> data;

    static MokVuCapture &get()
    {
        static MokVuCapture capture = []() {
            MokVuCapture c;
            const char *path = std::getenv("MOK_VU_CAPTURE");
            if (path == nullptr || path[0] == '\0')
                return c;
            c.file = std::fopen(path, "wb");
            if (const char *after = std::getenv("MOK_VU_CAPTURE_AFTER"))
                c.afterTick = std::strtoull(after, nullptr, 10);
            c.remaining = 1500u;
            if (const char *count = std::getenv("MOK_VU_CAPTURE_COUNT"))
                c.remaining = static_cast<uint32_t>(std::strtoul(count, nullptr, 10));
            return c;
        }();
        return capture;
    }

    void begin(uint64_t tick, const VU1State &state, const uint8_t *vuCode, const uint8_t *vuData)
    {
        active = file != nullptr && remaining != 0u && tick >= afterTick;
        if (!active)
            return;
        before = state;
        code.assign(vuCode, vuCode + PS2_VU1_CODE_SIZE);
        data.assign(vuData, vuData + PS2_VU1_DATA_SIZE);
    }

    void end(uint32_t kind, uint32_t startPC, uint32_t top, uint32_t itop, const VU1State &after, const uint8_t *vuData)
    {
        if (!active)
            return;
        active = false;
        const uint32_t header[6] = {0x31435556u, kind, startPC, top, itop, static_cast<uint32_t>(sizeof(VU1State))};
        std::fwrite(header, sizeof(header), 1, file);
        std::fwrite(&before, sizeof(before), 1, file);
        std::fwrite(code.data(), 1, code.size(), file);
        std::fwrite(data.data(), 1, data.size(), file);
        std::fwrite(&after, sizeof(after), 1, file);
        std::fwrite(vuData, 1, PS2_VU1_DATA_SIZE, file);
        if (--remaining == 0u)
        {
            std::fclose(file);
            file = nullptr;
            std::fprintf(stderr, "[vu-capture] done\n");
        }
    }
};
static std::atomic<uint64_t> g_mokVu1ExecTicks{0u};
static std::atomic<uint64_t> g_mokVu1ExecCalls{0u};
static std::atomic<uint64_t> g_mokVu1ResumeTicks{0u};
static std::atomic<uint64_t> g_mokVu1ResumeCalls{0u};
static std::atomic<uint64_t> g_mokVu1ExecCycles{0u};
static std::atomic<uint64_t> g_mokVu1ResumeCycles{0u};
extern std::atomic<int64_t> g_mokWindowLatchNs; // EeScheduler.cpp
extern "C" uint64_t g_mokVuDetail[16];

// Defined in EeScheduler.cpp: wall time inside generated guest code per scheduler slice.
uint64_t eeGuestSliceTicks() noexcept;
uint64_t eeGuestSliceCalls() noexcept;

// Defined in ps2_memory.cpp: DMA channel polling counters for the menu-phase frame-time hunt.
uint64_t ps2xDmaBusyReads() noexcept;
uint64_t ps2xDmaStalledBusyReads() noexcept;
uint64_t ps2xDmaStallSets() noexcept;
uint64_t ps2xDmaStallResumes() noexcept;

// PS2X_INCL_PROF=1: inclusive wall-time accounting for a fixed list of guest functions that the
// pregame menu loop calls every frame. Inclusive time double counts nesting on purpose: the point
// is to see how much of a 40 ms frame sits under each call, including host waits inside HLE stubs.
// Only listed target PCs pay an rdtsc pair; unset = a pointer compare on the dispatch fast path.
namespace
{
    struct MokInclEntry
    {
        uint32_t pc;
        uint32_t calls;
        uint64_t ticks;
        const char *name;
    };

    MokInclEntry g_inclTable[] = {
        {0x002E0958u, 0u, 0u, "engBeginFrame"},
        {0x002E0E10u, 0u, 0u, "engEndFrame"},
        {0x00101718u, 0u, 0u, "PregameMenu"},
        {0x0024BE10u, 0u, 0u, "ProcFog::Update"},
        {0x0024BE20u, 0u, 0u, "ProcFog::Draw"},
        {0x0024BC50u, 0u, 0u, "ProcFog::CreateTexture"},
        {0x00352708u, 0u, 0u, "sysStatus::Draw"},
        {0x00352F50u, 0u, 0u, "sysStatus::Status"},
        {0x00161D68u, 0u, 0u, "menu_update"},
        {0x00162660u, 0u, 0u, "menu_draw"},
        {0x00356668u, 0u, 0u, "sysDisplayEnv::EndFrame2"},
        {0x00377460u, 0u, 0u, "floorf"},
        {0x00377440u, 0u, 0u, "fabsf"},
        {0x00368A68u, 0u, 0u, "sceDevConsPrintf"},
        {0x00369B08u, 0u, 0u, "sceDevFont"},
        {0x00368680u, 0u, 0u, "sceDevConsDraw"},
        {0x00349E70u, 0u, 0u, "gnoise"},
        {0x0034A220u, 0u, 0u, "turbulence"},
        {0x00366128u, 0u, 0u, "sceGsSyncPath"},
        {0x00381598u, 0u, 0u, "func_381598"},
        {0x00162F70u, 0u, 0u, "?"},
        {0x00351EE8u, 0u, 0u, "sysConsole::Draw"},
    };
    constexpr size_t kInclCount = sizeof(g_inclTable) / sizeof(g_inclTable[0]);
    const bool g_inclEnabled = []()
    {
        const char *v = std::getenv("PS2X_INCL_PROF");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();

    inline int inclFind(uint32_t pc)
    {
        for (size_t i = 0; i < kInclCount; ++i)
        {
            if (g_inclTable[i].pc == pc)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // PS2X_SELF_PROF=1: self-time profile. Two rdtsc per dispatch and a 16-probe hash insert are
    // cheap at the observed ~300k dispatches/s, and self time (elapsed minus nested dispatch time)
    // adds up to exactly the time inside generated code, so the ranking is real work, not counts.
    struct MokSelfEntry
    {
        uint32_t pc = 0u;
        uint32_t calls = 0u;
        uint64_t self = 0u;
        uint64_t lastSelf = 0u;
        uint32_t lastCalls = 0u;
    };
    constexpr uint32_t kSelfBins = 8192u;
    MokSelfEntry g_selfBins[kSelfBins];
    const bool g_selfProfEnabled = []()
    {
        const char *v = std::getenv("PS2X_SELF_PROF");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    thread_local uint64_t t_selfChildTicks = 0u;
    thread_local uint32_t t_selfSlicePc = 0u;
    thread_local uint64_t t_selfSliceStart = 0u;

    inline void selfAdd(uint32_t pc, uint64_t ticks)
    {
        uint32_t index = (pc * 2654435761u) & (kSelfBins - 1u);
        for (uint32_t probe = 0u; probe < 16u; ++probe)
        {
            MokSelfEntry &entry = g_selfBins[index];
            if (entry.pc == pc)
            {
                entry.self += ticks;
                ++entry.calls;
                return;
            }
            if (entry.pc == 0u)
            {
                entry.pc = pc;
                entry.self = ticks;
                entry.calls = 1u;
                return;
            }
            index = (index + 1u) & (kSelfBins - 1u);
        }
    }

    struct MokSelfScope
    {
        uint32_t pc;
        uint64_t start;
        uint64_t saved;

        explicit MokSelfScope(uint32_t targetPc) : pc(targetPc), start(0u), saved(0u)
        {
            if (g_selfProfEnabled)
            {
                start = __rdtsc();
                saved = t_selfChildTicks;
                t_selfChildTicks = 0u;
            }
        }

        ~MokSelfScope()
        {
            if (!g_selfProfEnabled)
            {
                return;
            }
            const uint64_t elapsed = __rdtsc() - start;
            const uint64_t child = t_selfChildTicks;
            selfAdd(pc, elapsed > child ? elapsed - child : 0u);
            t_selfChildTicks = saved + elapsed;
        }
    };
}

// Called by the EE scheduler around each guest slice so the slice function's own (non-called) work
// is attributed to the PC the slice started at. Without this, only callees would be visible.
void mokProfSliceEnter(uint32_t pc) noexcept
{
    if (!g_selfProfEnabled)
    {
        return;
    }
    t_selfSlicePc = pc;
    t_selfSliceStart = __rdtsc();
    t_selfChildTicks = 0u;
}

void mokProfSliceExit() noexcept
{
    if (!g_selfProfEnabled)
    {
        return;
    }
    const uint64_t elapsed = __rdtsc() - t_selfSliceStart;
    const uint64_t child = t_selfChildTicks;
    selfAdd(t_selfSlicePc, elapsed > child ? elapsed - child : 0u);
    t_selfChildTicks = 0u;
}

namespace
{
    bool mokAllocTraceEnabled()
    {
        static const bool enabled = []() {
            const char *value = std::getenv("MOK_ALLOC_TRACE");
            return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    std::atomic<uint64_t> g_mokAllocOk{0};
    std::atomic<uint64_t> g_mokAllocFail{0};
    std::atomic<uint64_t> g_mokFreeOk{0};
    std::atomic<uint64_t> g_mokFreeMiss{0};

    enum class GuestHeapPolicy
    {
        BestFit,
        FirstFit,
        LastFit,
        WorstFit
    };

    GuestHeapPolicy mokHeapPolicy()
    {
        static const GuestHeapPolicy policy = []() {
            const char *v = std::getenv("MOK_HEAP_POLICY");
            if (v == nullptr || v[0] == '\0')
                return GuestHeapPolicy::BestFit;
            if (std::strcmp(v, "first") == 0)
                return GuestHeapPolicy::FirstFit;
            if (std::strcmp(v, "last") == 0)
                return GuestHeapPolicy::LastFit;
            if (std::strcmp(v, "worst") == 0)
                return GuestHeapPolicy::WorstFit;
            return GuestHeapPolicy::BestFit;
        }();
        return policy;
    }

    bool mokHeapHighEdge()
    {
        static const bool high = []() {
            const char *v = std::getenv("MOK_HEAP_HIGH_EDGE");
            return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
        }();
        return high;
    }
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    // Mark of Kri asks for a heap running from 0x01E5D150 to 0x01FF0000 (right below its
    // 64KB main stack). The runtime still needs its small RPC/TLS helper pools and the
    // async callback stacks somewhere in EE RAM, so place those above the heap:
    //   [0x01E5D150, 0x01FD4000) guest heap (one contiguous arena)
    //   [0x01FD4000, 0x01FE1000) runtime pools (see State.h pool bases)
    //   [0x01FE1000, 0x01FF0000) async callback stacks
    //   [0x01FF0000, 0x02000000) guest main stack
    constexpr uint32_t kMarkHeapLimit = 0x01FD4000u;
    constexpr uint32_t kMarkRuntimePoolTop = 0x01FE1000u;
    // The runtime-owned low EE RAM [0x00080000, 0x00100000) is never touched by the guest
    // (the ELF starts at 0x00100000 and the syscall mirror stays below 0x00080000). Use it
    // as an auxiliary heap arena so large script buffers do not depend on one contiguous
    // hole surviving inside the main fragmented 1.5MB arena.
    constexpr uint32_t kMarkAuxHeapBase = 0x00080000u;
    constexpr uint32_t kMarkAuxHeapSize = 0x00080000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// Higher internal resolution (Graphics page): the latched frame's picture at S times the resolution.
static Texture2D s_hiTex{};
static bool s_hiShow = false;
static uint32_t s_hiW = 0u, s_hiH = 0u;
// The latched frame at the PS2 resolution, FB_WIDTH x FB_HEIGHT RGBA8 (for the Vulkan renderer), and whether it is a
// blank frame that has no high-resolution picture.
static const uint8_t *s_nativePixels = nullptr;
static bool s_nativeBlank = false;

static void UploadHiResFrame()
{
    // The Vulkan renderer takes the shared pictures itself (only one presenter may).
    if (mokvkgame::requested())
    {
        s_hiShow = false;
        return;
    }
    // Zero-copy: the picture stays on the GPU (shared textures, mok_hires_present.cpp).
    if (mokhires::update())
    {
        s_hiShow = false;
        return;
    }
    static std::vector<uint8_t> pixels;
    uint32_t w = 0u, h = 0u, scale = 1u;
    if (!gshires::takeLatched(pixels, w, h, scale) || w == 0u || h == 0u || pixels.size() < static_cast<size_t>(w) * h * 4u)
    {
        s_hiShow = false;
        return;
    }
    if (s_hiTex.id == 0 || static_cast<uint32_t>(s_hiTex.width) != w || static_cast<uint32_t>(s_hiTex.height) != h)
    {
        if (s_hiTex.id != 0)
            UnloadTexture(s_hiTex);
        Image img{};
        img.data = pixels.data();
        img.width = static_cast<int>(w);
        img.height = static_cast<int>(h);
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        s_hiTex = LoadTextureFromImage(img);
        SetTextureWrap(s_hiTex, TEXTURE_WRAP_CLAMP);
    }
    else
    {
        UpdateTexture(s_hiTex, pixels.data());
    }
    s_hiW = w;
    s_hiH = h;
    s_hiShow = true;
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    g_mokWindowLatchNs.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    // PS2X_PERF_LOG=1 prints guest vblanks/s against host frames/s every 5 s, so a
    // scripted run's log shows where the game drops below full speed. The same line counts
    // all-black frames latched for display (a black flash a player reports is one of these)
    // and the host audio ring's underruns and latency drops (audible as skips or crackle).
    static const bool s_perfLog = std::getenv("PS2X_PERF_LOG") != nullptr;
    static uint32_t s_blackFrames = 0u;
    static uint64_t s_lastBlackTick = 0u;
    static uint32_t s_lastBlackDisplayFbp = 0u;
    static uint32_t s_lastBlackSourceFbp = 0u;
    {
        if (s_perfLog)
        {
            static auto s_lastReport = std::chrono::steady_clock::now();
            static uint64_t s_lastTick = currentTick;
            static uint32_t s_hostFrames = 0u;
            // game_fps: the game's own picture flips, as the on-screen counter counts them. Can be below the vblank rate.
            static uint64_t s_lastFlips = 0u;
            const uint64_t flipsNow = mokpc::fpsFlipCount();
            const uint32_t s_gameFrames = static_cast<uint32_t>(flipsNow - s_lastFlips);
            // Vblanks since the previous window frame: 0 repeats a picture, 2 or more never showed one.
            static uint32_t s_shown[3] = {};
            static uint64_t s_shownTick = currentTick;
            ++s_shown[std::min<uint64_t>(currentTick - s_shownTick, 2u)];
            s_shownTick = currentTick;
            static uint64_t s_lastUnderruns = 0u;
            static uint64_t s_lastAudioDrops = 0u;
            static uint64_t s_lastPushDrops = 0u;
            static uint64_t s_lastPushed = 0u;
            ++s_hostFrames;
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - s_lastReport).count();
            if (elapsed >= 5.0)
            {
                const uint64_t underruns = spu2AudioUnderruns();
                const uint64_t audioDrops = spu2AudioLatencyDroppedFrames();
                const uint64_t pushDrops = spu2AudioPushDroppedFrames();
                const uint64_t pushed = spu2AudioPushedFrames();
                static uint64_t s_lastDispatchCalls = 0u;
                static uint64_t s_lastDispatchTicks = 0u;
                static uint64_t s_lastDispatchBodyTicks = 0u;
                static uint64_t s_lastSliceCalls = 0u;
                static uint64_t s_lastSliceTicks = 0u;
                static uint64_t s_lastInclTicks[kInclCount] = {};
                static uint32_t s_lastInclCalls[kInclCount] = {};
                static uint64_t s_lastCpCalls = 0u;
                static uint64_t s_lastCpTicks = 0u;
                static double s_tscPerSecond = 0.0;
                if (s_tscPerSecond == 0.0)
                {
                    const uint64_t t0 = __rdtsc();
                    const auto w0 = std::chrono::steady_clock::now();
                    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count() < 0.05)
                    {
                    }
                    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
                    s_tscPerSecond = static_cast<double>(__rdtsc() - t0) / seconds;
                }
                const uint64_t dispatchCalls = g_statDispatchCalls.load(std::memory_order_relaxed);
                const uint64_t dispatchTicks = g_statDispatchTicks.load(std::memory_order_relaxed);
                const uint64_t dispatchBodyTicks = g_statDispatchBodyTicks.load(std::memory_order_relaxed);
                const uint64_t sliceCalls = eeGuestSliceCalls();
                const uint64_t sliceTicks = eeGuestSliceTicks();
                const uint64_t cpCalls = rt->eeScheduler().debugCheckpointCalls();
                const uint64_t cpTicks = rt->eeScheduler().debugCheckpointTicks();
                const double perfElapsed = elapsed;
                const double perfTscWindow = s_tscPerSecond * perfElapsed;
                std::fprintf(stderr,
                             "[perf] vsync=%llu guest_vps=%.1f host_fps=%.1f game_fps=%.1f black_frames=%u last_black(tick=%llu dispfbp=0x%x srcfbp=0x%x) audio_rate=%.0f audio_underruns=+%llu audio_dropped_frames=+%llu audio_push_drops=+%llu\n",
                             static_cast<unsigned long long>(currentTick),
                             static_cast<double>(currentTick - s_lastTick) / elapsed,
                             static_cast<double>(s_hostFrames) / elapsed,
                             static_cast<double>(s_gameFrames) / elapsed,
                             s_blackFrames,
                             static_cast<unsigned long long>(s_lastBlackTick),
                             s_lastBlackDisplayFbp,
                             s_lastBlackSourceFbp,
                             static_cast<double>(pushed - s_lastPushed) / elapsed,
                             static_cast<unsigned long long>(underruns - s_lastUnderruns),
                             static_cast<unsigned long long>(audioDrops - s_lastAudioDrops),
                             static_cast<unsigned long long>(pushDrops - s_lastPushDrops));
                // Freeze watchdog: after the game has drawn frames, two reports in a row with no
                // new frame dump every EE thread once (status, wait reason, pc/ra) plus recent RPCs.
                {
                    static uint64_t s_framesSeen = 0u;
                    static int s_zeroReports = 0;
                    static int s_freezeDumps = 0;
                    s_framesSeen += s_gameFrames;
                    s_zeroReports = (s_gameFrames == 0u) ? s_zeroReports + 1 : 0;
                    if (s_framesSeen > 600u && s_zeroReports >= 2 && s_freezeDumps < 2)
                    {
                        ++s_freezeDumps;
                        const auto snap = rt->eeScheduler().snapshot();
                        static const char *kSt[] = {"RUN", "READY", "WAIT", "WAITSUSP", "SUSP", "DORMANT"};
                        static const char *kWt[] = {"none", "sleep", "sema", "evflag", "vsync", "external", "mpeg"};
                        std::fprintf(stderr, "[freeze:dump] vsync=%llu running=%d threads=%zu eeCycle=%llu\n",
                                     static_cast<unsigned long long>(currentTick), snap.runningThreadId,
                                     snap.threads.size(), static_cast<unsigned long long>(snap.eeCycle));
                        for (const auto &t : snap.threads)
                        {
                            const int si = static_cast<int>(t.status);
                            const int wi = static_cast<int>(t.waitReason);
                            std::fprintf(stderr,
                                         "[freeze:thread] id=%d status=%s wait=%s waitId=%d pc=0x%08x ra=0x%08x sp=0x%08x entry=0x%08x prio=%d/%d depth=%u\n",
                                         t.id, (si >= 0 && si < 6) ? kSt[si] : "?", (wi >= 0 && wi < 7) ? kWt[wi] : "?",
                                         t.waitId, t.pc, t.ra, t.sp, t.entry, t.currentPriority, t.initialPriority,
                                         t.invocationDepth);
                        }
                        {
                            uint8_t *rd = rt->memory().getRDRAM();
                            std::fprintf(stderr,
                                         "[freeze:dma] D_STAT=0x%08x D_CTRL=0x%08x D1_CHCR=0x%08x D1_MADR=0x%08x D1_QWC=0x%08x D1_TADR=0x%08x VIF1_STAT=0x%08x GIF_STAT=0x%08x flag3e6860=%u flag3e6864=%u\n",
                                         rt->memory().read32(0x1000E010u), rt->memory().read32(0x1000E000u),
                                         rt->memory().read32(0x10009000u), rt->memory().read32(0x10009010u),
                                         rt->memory().read32(0x10009020u), rt->memory().read32(0x10009030u),
                                         rt->memory().read32(0x10003C00u), rt->memory().read32(0x10003020u),
                                         rd ? *reinterpret_cast<const uint32_t *>(rd + 0x3e6860u) : 0u,
                                         rd ? *reinterpret_cast<const uint32_t *>(rd + 0x3e6864u) : 0u);
                        }
                        ps2_syscalls::DumpSifRpcHistory(4);
                        std::fflush(stderr);
                    }
                }
                // guest% is the share of wall time inside generated guest code, measured once per
                // scheduler slice (nested calls included, counted a single time). cproot% is the
                // checkpoint machinery. The remainder is the EE scheduler loop, host waits and
                // the GS/audio/present threads.
                static uint64_t s_lastDmaBusy = ps2xDmaBusyReads();
                static uint64_t s_lastDmaStalled = ps2xDmaStalledBusyReads();
                static uint64_t s_lastStallSets = ps2xDmaStallSets();
                static uint64_t s_lastStallResumes = ps2xDmaStallResumes();
                const uint64_t dmaBusy = ps2xDmaBusyReads();
                const uint64_t dmaStalled = ps2xDmaStalledBusyReads();
                const uint64_t stallSets = ps2xDmaStallSets();
                const uint64_t stallResumes = ps2xDmaStallResumes();
                std::fprintf(stderr,
                             "[perf-dma] chcr_busy/s=%.0f stalled_busy/s=%.0f stalls/s=%.0f resumes/s=%.0f\n",
                             static_cast<double>(dmaBusy - s_lastDmaBusy) / perfElapsed,
                             static_cast<double>(dmaStalled - s_lastDmaStalled) / perfElapsed,
                             static_cast<double>(stallSets - s_lastStallSets) / perfElapsed,
                             static_cast<double>(stallResumes - s_lastStallResumes) / perfElapsed);
                s_lastDmaBusy = dmaBusy;
                s_lastDmaStalled = dmaStalled;
                s_lastStallSets = stallSets;
                s_lastStallResumes = stallResumes;
                std::fprintf(stderr,
                             "[perf-ee] dispatch/s=%.0f slice/s=%.0f guest=%.1f%% cproot=%.1f%% cp/s=%.0f ns/dispatch=%.0f\n",
                             static_cast<double>(dispatchCalls - s_lastDispatchCalls) / perfElapsed,
                             static_cast<double>(sliceCalls - s_lastSliceCalls) / perfElapsed,
                             100.0 * static_cast<double>(sliceTicks - s_lastSliceTicks) / perfTscWindow,
                             100.0 * static_cast<double>(cpTicks - s_lastCpTicks) / perfTscWindow,
                             static_cast<double>(cpCalls - s_lastCpCalls) / perfElapsed,
                             perfElapsed * 1.0e9 / std::max<double>(1.0, static_cast<double>(dispatchCalls - s_lastDispatchCalls)));
                if (g_mokVuProfEnabled)
                {
                    static uint64_t s_lastVuExecTicks = 0u, s_lastVuResumeTicks = 0u;
                    static uint64_t s_lastVuExecCalls = 0u, s_lastVuResumeCalls = 0u;
                    static uint64_t s_lastVuExecCycles = 0u, s_lastVuResumeCycles = 0u;
                    const uint64_t exT = g_mokVu1ExecTicks.load(std::memory_order_relaxed);
                    const uint64_t rsT = g_mokVu1ResumeTicks.load(std::memory_order_relaxed);
                    const uint64_t exC = g_mokVu1ExecCalls.load(std::memory_order_relaxed);
                    const uint64_t rsC = g_mokVu1ResumeCalls.load(std::memory_order_relaxed);
                    const uint64_t exY = g_mokVu1ExecCycles.load(std::memory_order_relaxed);
                    const uint64_t rsY = g_mokVu1ResumeCycles.load(std::memory_order_relaxed);
                    std::fprintf(stderr,
                                 "[vu-prof] exec_pct=%.1f resume_pct=%.1f total_pct=%.1f exec_calls/s=%.0f resume_calls/s=%.0f cycles/s=%.0f exec_cycles/s=%.0f resume_cycles/s=%.0f\n",
                                 100.0 * static_cast<double>(exT - s_lastVuExecTicks) / perfTscWindow,
                                 100.0 * static_cast<double>(rsT - s_lastVuResumeTicks) / perfTscWindow,
                                 100.0 * static_cast<double>((exT - s_lastVuExecTicks) + (rsT - s_lastVuResumeTicks)) / perfTscWindow,
                                 static_cast<double>(exC - s_lastVuExecCalls) / perfElapsed,
                                 static_cast<double>(rsC - s_lastVuResumeCalls) / perfElapsed,
                                 static_cast<double>((exY - s_lastVuExecCycles) + (rsY - s_lastVuResumeCycles)) / perfElapsed,
                                 static_cast<double>(exY - s_lastVuExecCycles) / perfElapsed,
                                 static_cast<double>(rsY - s_lastVuResumeCycles) / perfElapsed);
                    s_lastVuExecTicks = exT; s_lastVuResumeTicks = rsT;
                    s_lastVuExecCalls = exC; s_lastVuResumeCalls = rsC;
                    s_lastVuExecCycles = exY; s_lastVuResumeCycles = rsY;
                    {
                        static uint64_t s_lastCount[8] = {};
                        uint64_t d[8];
                        for (int i = 0; i < 8; ++i)
                        {
                            d[i] = g_mokVuDetail[i] - s_lastCount[i];
                            s_lastCount[i] = g_mokVuDetail[i];
                        }
                        const double cyc = d[5] ? static_cast<double>(d[5]) : 1.0;
                        std::fprintf(stderr,
                                     "[vu-count] runs/s=%.0f cycles/s=%.0f pairs=%.1f%% stall=%.1f%% flush=%.1f%% xgkick=%.1f%% cycles/run=%.0f compiled=%.1f%% compiled_entries/s=%.0f\n",
                                     static_cast<double>(d[4]) / perfElapsed, static_cast<double>(d[5]) / perfElapsed,
                                     100.0 * d[0] / cyc, 100.0 * d[1] / cyc, 100.0 * d[2] / cyc, 100.0 * d[3] / cyc,
                                     d[4] ? static_cast<double>(d[5]) / static_cast<double>(d[4]) : 0.0,
                                     100.0 * d[6] / cyc, static_cast<double>(d[7]) / perfElapsed);
                    }
                    static uint64_t s_lastDetail[16] = {};
                    const double dTicks = static_cast<double>(g_mokVuDetail[15] - s_lastDetail[15]);
                    if (g_mokVuDetail[15] != s_lastDetail[15])
                    {
                        auto pct = [&](int i) {
                            return dTicks > 0.0 ? 100.0 * static_cast<double>(g_mokVuDetail[i] - s_lastDetail[i]) / dTicks : 0.0;
                        };
                        const uint64_t pairs = g_mokVuDetail[0] - s_lastDetail[0];
                        std::fprintf(stderr,
                                     "[vu-detail] pairs=%llu pct: topCommit=%.1f decode=%.1f wait=%.1f save=%.1f upper=%.1f lower=%.1f advTotal=%.1f advCommit=%.1f advXgkick=%.1f finishXgkick=%.1f cycles=%llu host_cyc_per_pair=%.0f\n",
                                     static_cast<unsigned long long>(pairs),
                                     pct(1), pct(4), pct(7), pct(9), pct(2), pct(3), pct(12), pct(5), pct(6), pct(8),
                                     static_cast<unsigned long long>(g_mokVuDetail[13] - s_lastDetail[13]),
                                     pairs ? static_cast<double>(g_mokVuDetail[14] - s_lastDetail[14]) / static_cast<double>(pairs) : 0.0);
                    }
                    for (int i = 0; i < 16; ++i) s_lastDetail[i] = g_mokVuDetail[i];
                }
                std::fflush(stderr);
                if (g_inclEnabled)
                {
                    for (size_t i = 0; i < kInclCount; ++i)
                    {
                        MokInclEntry &entry = g_inclTable[i];
                        const uint64_t delta = entry.ticks - s_lastInclTicks[i];
                        const uint32_t deltaCalls = entry.calls - s_lastInclCalls[i];
                        s_lastInclTicks[i] = entry.ticks;
                        s_lastInclCalls[i] = entry.calls;
                        if (delta == 0u && deltaCalls == 0u)
                        {
                            continue;
                        }
                        std::fprintf(stderr,
                                     "[incl] %-24s pc=0x%06x calls/s=%.0f pct=%.1f ms/s=%.1f\n",
                                     entry.name,
                                     entry.pc,
                                     static_cast<double>(deltaCalls) / perfElapsed,
                                     100.0 * static_cast<double>(delta) / perfTscWindow,
                                     static_cast<double>(delta) / (s_tscPerSecond * 1.0e6));
                    }
                    std::fflush(stderr);
                }
                if (g_selfProfEnabled)
                {
                    struct TopEntry
                    {
                        uint32_t pc;
                        uint32_t calls;
                        uint64_t self;
                    };
                    TopEntry top[15]{};
                    for (size_t i = 0; i < kSelfBins; ++i)
                    {
                        MokSelfEntry &entry = g_selfBins[i];
                        if (entry.pc == 0u || entry.self == entry.lastSelf)
                        {
                            continue;
                        }
                        const uint64_t delta = entry.self - entry.lastSelf;
                        const uint32_t callDelta = entry.calls - entry.lastCalls;
                        entry.lastSelf = entry.self;
                        entry.lastCalls = entry.calls;
                        for (int t = 0; t < 15; ++t)
                        {
                            if (delta > top[t].self)
                            {
                                for (int s = 14; s > t; --s)
                                {
                                    top[s] = top[s - 1];
                                }
                                top[t] = TopEntry{entry.pc, callDelta, delta};
                                break;
                            }
                        }
                    }
                    for (int t = 0; t < 15 && top[t].self != 0u; ++t)
                    {
                        std::fprintf(stderr,
                                     "[self] pc=0x%06x pct=%.1f calls/s=%.0f\n",
                                     top[t].pc,
                                     100.0 * static_cast<double>(top[t].self) / perfTscWindow,
                                     static_cast<double>(top[t].calls) / perfElapsed);
                    }
                    std::fflush(stderr);
                }
                s_lastDispatchCalls = dispatchCalls;
                s_lastDispatchTicks = dispatchTicks;
                s_lastDispatchBodyTicks = dispatchBodyTicks;
                s_lastSliceCalls = sliceCalls;
                s_lastSliceTicks = sliceTicks;
                s_lastCpCalls = cpCalls;
                s_lastCpTicks = cpTicks;
                s_lastReport = now;
                s_lastTick = currentTick;
                s_hostFrames = 0u;
                s_lastFlips = flipsNow;
                std::fprintf(stderr, "[shown] vblanks per window frame 0:%u 1:%u 2+:%u\n", s_shown[0], s_shown[1], s_shown[2]);
                s_shown[0] = s_shown[1] = s_shown[2] = 0u;
                s_blackFrames = 0u;
                s_lastUnderruns = underruns;
                s_lastAudioDrops = audioDrops;
                s_lastPushDrops = pushDrops;
                s_lastPushed = pushed;
            }
        }
    }
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        s_hiShow = false;
        mokhires::dropCurrent();
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        std::memcpy(s_uploadBuffer.data(), blank.data, std::min<size_t>(s_uploadBuffer.size(), static_cast<size_t>(FB_WIDTH) * FB_HEIGHT * 4u));
        UnloadImage(blank);
        s_nativePixels = s_uploadBuffer.data();
        s_nativeBlank = true;
        if (!mokvkgame::active())
            UpdateTexture(tex, s_nativePixels);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    if (s_perfLog && needsLatch && !s_scratch.empty() && width != 0u && height != 0u)
    {
        bool allBlack = true;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height && allBlack; ++y)
        {
            const uint8_t *row = s_scratch.data() + static_cast<size_t>(y) * rowBytes;
            if (static_cast<size_t>(y) * rowBytes + rowBytes > s_scratch.size())
                break;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                {
                    allBlack = false;
                    break;
                }
            }
        }
        if (allBlack)
        {
            ++s_blackFrames;
            s_lastBlackTick = currentTick;
            s_lastBlackDisplayFbp = displayFbp;
            s_lastBlackSourceFbp = sourceFbp;
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
        // The frame sits in the top-left of a larger texture that is drawn with bilinear filtering;
        // repeat its last column and row into the padding so the edge texels don't blend with black
        // (a dark 1-pixel border PCSX2 doesn't have). The texture also uses CLAMP wrap.
        if (copyWidth < FB_WIDTH)
        {
            for (uint32_t y = 0; y < copyHeight; ++y)
            {
                uint32_t *row = reinterpret_cast<uint32_t *>(s_uploadBuffer.data() + static_cast<size_t>(y) * dstRowBytes);
                row[copyWidth] = row[copyWidth - 1u];
            }
        }
        if (copyHeight < FB_HEIGHT)
        {
            std::memcpy(s_uploadBuffer.data() + static_cast<size_t>(copyHeight) * dstRowBytes,
                        s_uploadBuffer.data() + static_cast<size_t>(copyHeight - 1u) * dstRowBytes, dstRowBytes);
        }
    }

    s_nativePixels = s_uploadBuffer.data();
    s_nativeBlank = false;
    if (!mokvkgame::active())
        UpdateTexture(tex, s_nativePixels);
    UploadHiResFrame();
    // PS2X_SHOT_FILE=<file.png> (test drivers): when <file.png>.req exists, the frame just uploaded is
    // saved there (opaque) and the request file deleted. Window captures of the GL surface come out blank.
    static const char *s_shotFile = std::getenv("PS2X_SHOT_FILE");
    if (s_shotFile && width != 0u && height != 0u)
    {
        static uint32_t s_shotPoll = 0u;
        const std::string req = std::string(s_shotFile) + ".req";
        if ((++s_shotPoll % 15u) == 0u && std::filesystem::exists(req))
        {
            const int w = static_cast<int>(std::min<uint32_t>(width, FB_WIDTH));
            const int h = static_cast<int>(std::min<uint32_t>(height, FB_HEIGHT));
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
            for (int y = 0; y < h; ++y)
                std::memcpy(rgba.data() + static_cast<size_t>(y) * w * 4u,
                            s_uploadBuffer.data() + static_cast<size_t>(y) * FB_WIDTH * 4u, static_cast<size_t>(w) * 4u);
            for (size_t i = 3; i < rgba.size(); i += 4u)
                rgba[i] = 0xFFu;
            Image shot{rgba.data(), w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            ExportImage(shot, s_shotFile);
            std::error_code ec;
            std::filesystem::remove(req, ec);
        }
    }
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_markOfKriHeapMode = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

namespace
{
    // The runtime whose callbacks the VIF1 worker (ps2_mtvu.h) holds.
    std::atomic<const PS2Runtime *> g_mtvuBound{nullptr};
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        ps2mtvu::sync("shutdown"); // the worker feeds m_gs and the GIF arbiter: let it finish first
        const PS2Runtime *bound = this;
        if (g_mtvuBound.compare_exchange_strong(bound, nullptr))
        {
            // The worker outlives this runtime, and these all point into it.
            ps2mtvu::setNotify({});
            ps2mtvu::setFbrstSource({});
            ps2mtvu::setVpuStatSink({});
            ps2mtvu::setGifProcess({});
        }
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            raylib_CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

int32_t PS2Runtime::findIopModuleByAddress(uint32_t iopAddress) const noexcept
{
    return m_iopSubsystem->findModuleByAddress(iopAddress);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    g_mtvuBound.store(this);
    ps2mtvu::setGifProcess([this](const uint8_t *data, uint32_t size)
                           { m_gs.processGIFPacket(data, size); });
    m_gifArbiter.setProcessPacketFn([](const uint8_t *data, uint32_t size)
                                    { ps2mtvu::processGif(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    {
        ps2mtvu::setNotify([this]()
                           {
                               if (m_eeScheduler)
                                   m_eeScheduler->postEvent(EeEvent{EeEventType::Dmac, 1u, 0u});
                           });
        ps2mtvu::setFbrstSource([this]() -> uint32_t
                                {
                                    R5900Context *ctx = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                    return (ctx ? ctx : &m_cpuContext)->vu0_fbrst;
                                });
        ps2mtvu::setVpuStatSink([this](bool d, bool t)
                                {
                                    R5900Context *ctx = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                    if (!ctx)
                                        ctx = &m_cpuContext;
                                    ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0x0600u) | (d ? 0x0200u : 0u) | (t ? 0x0400u : 0u);
                                });
    }
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     mokhud::noteVu1Program(startPC);
                                     // With PS2X_MTVU this runs on the VU1 worker: FBRST was captured when the
                                     // VIF1 DMA was kicked and the stop reason is applied to VPU_STAT on the EE.
                                     const bool onMtvu = ps2mtvu::onWorker();
                                     R5900Context *cpuContext = onMtvu ? nullptr : (m_eeScheduler ? m_eeScheduler->currentContext() : nullptr);
                                     if (!cpuContext && !onMtvu)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     const uint32_t fbrst = onMtvu ? ps2mtvu::workerFbrst() : cpuContext->vu0_fbrst;
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     const uint64_t mokVuT0 = g_mokVuProfEnabled ? __rdtsc() : 0u;
                                     const uint64_t mokVuC0 = g_mokVuProfEnabled ? m_vu1.state().cycles : 0u;
                                     MokVuCapture &vuCapture = MokVuCapture::get();
                                     if (vuCapture.file != nullptr && m_eeScheduler)
                                         vuCapture.begin(m_eeScheduler->currentVSyncTick(), m_vu1.state(), m_memory.getVU1Code(), m_memory.getVU1Data());
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     vuCapture.end(0u, startPC, top, itop, m_vu1.state(), m_memory.getVU1Data());
                                     if (g_mokVuProfEnabled)
                                     {
                                         g_mokVu1ExecTicks.fetch_add(__rdtsc() - mokVuT0, std::memory_order_relaxed);
                                         g_mokVu1ExecCalls.fetch_add(1u, std::memory_order_relaxed);
                                         g_mokVu1ExecCycles.fetch_add(m_vu1.state().cycles - mokVuC0, std::memory_order_relaxed);
                                     }
                                     if (onMtvu)
                                     {
                                         ps2mtvu::recordVu1Stop(m_vu1.state().stoppedByD, m_vu1.state().stoppedByT);
                                         return;
                                     }
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     // With PS2X_MTVU this runs on the VU1 worker: FBRST was captured when the
                                     // VIF1 DMA was kicked and the stop reason is applied to VPU_STAT on the EE.
                                     const bool onMtvu = ps2mtvu::onWorker();
                                     R5900Context *cpuContext = onMtvu ? nullptr : (m_eeScheduler ? m_eeScheduler->currentContext() : nullptr);
                                     if (!cpuContext && !onMtvu)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     const uint32_t fbrst = onMtvu ? ps2mtvu::workerFbrst() : cpuContext->vu0_fbrst;
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     const uint64_t mokVuT0 = g_mokVuProfEnabled ? __rdtsc() : 0u;
                                     const uint64_t mokVuC0 = g_mokVuProfEnabled ? m_vu1.state().cycles : 0u;
                                     MokVuCapture &vuCapture = MokVuCapture::get();
                                     if (vuCapture.file != nullptr && m_eeScheduler)
                                         vuCapture.begin(m_eeScheduler->currentVSyncTick(), m_vu1.state(), m_memory.getVU1Code(), m_memory.getVU1Data());
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     vuCapture.end(1u, m_vu1.state().pc, top, itop, m_vu1.state(), m_memory.getVU1Data());
                                     if (g_mokVuProfEnabled)
                                     {
                                         g_mokVu1ResumeTicks.fetch_add(__rdtsc() - mokVuT0, std::memory_order_relaxed);
                                         g_mokVu1ResumeCalls.fetch_add(1u, std::memory_order_relaxed);
                                         g_mokVu1ResumeCycles.fetch_add(m_vu1.state().cycles - mokVuC0, std::memory_order_relaxed);
                                     }
                                     if (onMtvu)
                                     {
                                         ps2mtvu::recordVu1Stop(m_vu1.state().stoppedByD, m_vu1.state().stoppedByT);
                                         return;
                                     }
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    // VIF0 MSCAL/MSCALF/MSCNT: run the VU0 microprogram in micro mode against the
    // EE's shared VU0 register file (COP2 macro code reads results back via
    // QMFC2/SQC2, e.g. envYCollide::EndCollide reads the ground hit from VF18/VF21).
    m_memory.setVu0MscalCallback([this](uint32_t startPC, uint32_t itop, bool resume)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     cpuContext->vu0_itop = itop;
                                     const uint32_t pc = resume ? cpuContext->vu0_pc : startPC;
                                     runVU0Microprogram(cpuContext, pc, kVu0VifMaxCycles); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        int windowWidth = HOST_WINDOW_WIDTH;
        int windowHeight = HOST_WINDOW_HEIGHT;
        bool windowVsync = false;
        mokpc::initialWindowSize(windowWidth, windowHeight, windowVsync);
        SetConfigFlags(FLAG_WINDOW_RESIZABLE | (windowVsync ? FLAG_VSYNC_HINT : 0));
        InitWindow(windowWidth, windowHeight, title);
        if (mokpc::shaderSelfCheck()) // PS2X_GFX_SELFCHECK=1: compile the picture shaders, report, exit
            std::exit(0);
        InitAudioDevice();
        if (const char *mute = std::getenv("MOK_MUTE"); mute && *mute == '1') // silent test runs: the sound is made, only not heard
        {
            SetMasterVolume(0.0f);
            std::cerr << "[audio] muted by MOK_MUTE" << std::endl;
        }
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        SetTargetFPS(60);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        m_markOfKriHeapMode = false;
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReports.store(0u, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    // One line per distinct failure is what a play log needs; a game that keeps hitting missing
    // targets after the first would otherwise hide every later one, so report the first few.
    constexpr uint32_t kMaxMissingFunctionReports = 16u;
    const uint32_t reportIndex = m_missingFunctionReports.fetch_add(1u, std::memory_order_acq_rel);
    const bool firstReport = reportIndex < kMaxMissingFunctionReports;
    const bool breakOnce = reportIndex == 0u;

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (breakOnce && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// Set by the MOK_TRAIN_TRACE watch while Rau is unfrozen with a combat lock (sword practice).
static std::atomic<bool> g_mokSwordPhase{false};

// The diagnostics around a dispatch, apart from it: their buffers made every nested guest call take a large piece
// of the host stack, used or not.
static __declspec(noinline) bool mokDispatchWithStats(PS2Runtime *runtime,
                                                      uint8_t *rdram,
                                                      R5900Context *ctx,
                                                      uint32_t targetPc,
                                                      uint32_t sourcePc,
                                                      uint32_t fallthroughPc,
                                                      PS2Runtime::GuestBranchKind kind,
                                                      const char *debugName)
{
    PS2Memory &m_memory = runtime->memory();
    MokSelfScope selfScope(targetPc);
    const int inclSlot = g_inclEnabled ? inclFind(targetPc) : -1;
    const uint64_t inclStart = (inclSlot >= 0) ? __rdtsc() : 0u;
    const uint64_t statStart = __rdtsc();
    const bool statRoot = (t_statDispatchDepth++ == 0u);
    // MOK_TRACE_RET=<hex>,<hex>,...: log v0/f0 when the listed guest functions return, plus the
    // first 12 words at entry a0/a1/a2 (first 300 returns per function). Diagnostic only.
    struct RetTrace
    {
        std::unordered_map<uint32_t, uint64_t> counts;
        bool enabled = false;
    };
    static RetTrace *s_rt = []() {
        auto *rt = new RetTrace();
        if (const char *v = std::getenv("MOK_TRACE_RET"))
        {
            std::string list(v);
            size_t pos = 0;
            while (pos < list.size())
            {
                size_t comma = list.find(',', pos);
                if (comma == std::string::npos)
                    comma = list.size();
                const std::string item = list.substr(pos, comma - pos);
                if (!item.empty())
                    rt->counts[static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 16))] = 0u;
                pos = comma + 1;
            }
            rt->enabled = !rt->counts.empty();
        }
        return rt;
    }();
    uint32_t rtArgs[3] = {0u, 0u, 0u};
    uint32_t rtDump[3][12] = {};
    uint64_t rtN = 0u;
    // MOK_TRACE_RET_PHASE=1: only count/log while the MOK_TRAIN_TRACE watch sees Rau unfrozen with a lock.
    static const bool s_rtPhaseOnly = []() { const char *v = std::getenv("MOK_TRACE_RET_PHASE"); return v && v[0] == '1'; }();
    if (s_rt->enabled && (!s_rtPhaseOnly || g_mokSwordPhase.load(std::memory_order_relaxed)))
    {
        auto it = s_rt->counts.find(targetPc);
        if (it != s_rt->counts.end() && (rtN = ++it->second) <= 300u)
        {
            for (int i = 0; i < 3; ++i)
            {
                rtArgs[i] = GPR_U32(ctx, 4 + i);
                const uint32_t base = rtArgs[i] & PS2_RAM_MASK;
                if (rtArgs[i] >= 0x100000u && rtArgs[i] < 0x02000000u && base + 48u <= PS2_RAM_SIZE)
                    std::memcpy(rtDump[i], rdram + base, 48u);
            }
        }
        else
        {
            rtN = 0u;
        }
    }
    // MOK_TC_CHECK=1: the first time EnvironmentCollisionManager::TestCylinder (0x2c04f8) reports a
    // hit while Rau stands in the training sword yard (z < -45), re-run the identical call on the
    // same live memory (with the live context, and with VU0/FPU state cleared), and save RAM,
    // scratchpad and the entry context for offline replay with MOK_ORACLE.
    static const bool s_tcCheck = []() { const char *v = std::getenv("MOK_TC_CHECK"); return v && v[0] == '1'; }();
    static bool s_tcDone = false;
    std::unique_ptr<R5900Context> tcEntry;
    if (s_tcCheck && !s_tcDone && targetPc == 0x2c04f8u)
        tcEntry = std::make_unique<R5900Context>(*ctx);
    const bool statResult = runtime->dispatchGuestBranchImpl(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
    if (s_tcCheck)
    {
        // Per collision function: [completed inline & v0==0, completed & v0!=0, deferred (dispatch returned false)].
        static const uint32_t kTc[] = {0x2c04f8u, 0x331e20u, 0x2bff30u, 0x2c0378u, 0x2eadf8u, 0x2eaf80u, 0x2eb3e8u, 0x18b6c0u};
        static uint64_t s_tcStat[8][3] = {};
        static auto s_tcLast = std::chrono::steady_clock::now();
        for (int i = 0; i < 8; ++i)
        {
            if (kTc[i] == targetPc)
            {
                ++s_tcStat[i][statResult ? (GPR_U32(ctx, 2) != 0u ? 1 : 0) : 2];
                const auto now = std::chrono::steady_clock::now();
                if (now - s_tcLast > std::chrono::seconds(5))
                {
                    s_tcLast = now;
                    std::string l;
                    char b[64];
                    for (int j = 0; j < 8; ++j)
                    {
                        std::snprintf(b, sizeof(b), " %x:%llu/%llu/%llu", kTc[j], (unsigned long long)s_tcStat[j][0],
                                      (unsigned long long)s_tcStat[j][1], (unsigned long long)s_tcStat[j][2]);
                        l += b;
                    }
                    std::fprintf(stderr, "[tc-stat] zero/nonzero/deferred%s\n", l.c_str());
                    std::memset(s_tcStat, 0, sizeof(s_tcStat));
                }
                break;
            }
        }
    }
    if (tcEntry && statResult && GPR_U32(ctx, 2) == 1u)
    {
        auto r32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + ((a & ~3u) & PS2_RAM_MASK), 4); return v; };
        const uint32_t ph = r32(0x439B70u - 0x2F4Cu);
        const uint32_t pobj = ph ? r32(ph + 0x10u) : 0u;
        float pz = 0.0f;
        if (pobj)
        {
            const uint32_t zb = r32(pobj + 0x908u);
            std::memcpy(&pz, &zb, 4);
        }
        if (pobj && pz < -45.0f)
        {
            s_tcDone = true;
            const uint32_t a1 = static_cast<uint32_t>(_mm_cvtsi128_si32(tcEntry->r[5]));
            std::string in;
            char b[16];
            for (uint32_t i = 0; i < 8; ++i)
            {
                std::snprintf(b, sizeof(b), " %08x", r32(a1 + 4u * i));
                in += b;
            }
            std::fprintf(stderr, "[tc-check] live hit from 0x%06x a0=0x%x a1=0x%x a2=0x%x input:%s\n", sourcePc,
                         static_cast<uint32_t>(_mm_cvtsi128_si32(tcEntry->r[4])), a1,
                         static_cast<uint32_t>(_mm_cvtsi128_si32(tcEntry->r[6])), in.c_str());
            if (FILE *f = std::fopen("audits/TC_RAM.bin", "wb")) { std::fwrite(rdram, 1, PS2_RAM_SIZE, f); std::fclose(f); }
            if (FILE *f = std::fopen("audits/TC_SPR.bin", "wb")) { std::fwrite(m_memory.getScratchpad(), 1, 0x4000, f); std::fclose(f); }
            if (FILE *f = std::fopen("audits/TC_CTX.bin", "wb")) { std::fwrite(tcEntry.get(), 1, sizeof(R5900Context), f); std::fclose(f); }
            // Reruns execute in the live context object itself (VIF0 MSCAL writes VU0 results there),
            // then the live state is restored.
            const R5900Context liveSaved = *ctx;
            auto rerun = [&](const R5900Context &entry) -> R5900Context
            {
                *ctx = entry;
                runtime->lookupFunction(0x2c04f8u)(rdram, ctx, runtime);
                R5900Context out = *ctx;
                *ctx = liveSaved;
                return out;
            };
            R5900Context c1 = rerun(*tcEntry);
            R5900Context e2 = *tcEntry;
            for (int i = 1; i < 32; ++i)
                e2.vu0_vf[i] = _mm_setzero_ps();
            e2.vu0_acc = _mm_setzero_ps();
            R5900Context e3 = e2;
            for (int i = 0; i < 32; ++i)
                e3.f[i] = 0.0f;
            e3.f_acc = 0.0f;
            R5900Context c2 = rerun(e2);
            R5900Context c3 = rerun(e3);
            // VU0 code memory vs the collision microprogram chain (tag 0x39cdc0: NOP+MPG 256 @0, NOP+MPG 242 @0x800).
            {
                const uint8_t *code = m_memory.getVU0Code();
                const uint8_t *src = rdram + 0x39cdc0u + 16u;
                const int d0 = std::memcmp(code, src + 8u, 2048u);
                const int d1 = std::memcmp(code + 0x800u, src + 8u + 2048u + 8u, 242u * 8u);
                std::fprintf(stderr, "[tc-check] vu0 code vs 0x1236 microprogram: block0 %s, block1 %s, loaded id=0x%x\n",
                             d0 == 0 ? "same" : "DIFFERENT", d1 == 0 ? "same" : "DIFFERENT", r32(0x3E64D8u + 0x380u));
                if (FILE *f = std::fopen("audits/TC_VU0.bin", "wb"))
                {
                    std::fwrite(code, 1, 0x1000, f);
                    std::fwrite(m_memory.getVU0Data(), 1, 0x1000, f);
                    std::fclose(f);
                }
            }
            // Force the upload path again (clear the cached "loaded program" id) and rerun.
            {
                const uint32_t zero = 0u;
                std::memcpy(rdram + 0x3E64D8u + 0x380u, &zero, 4);
                R5900Context c4 = rerun(*tcEntry);
                std::fprintf(stderr, "[tc-check] rerun with forced microprogram upload v0=%u\n",
                             static_cast<uint32_t>(_mm_cvtsi128_si32(c4.r[2])));
            }
            std::fprintf(stderr, "[tc-check] rerun live-ctx v0=%u, vu0-cleared v0=%u, vu0+fpu-cleared v0=%u (saved TC_RAM/TC_SPR/TC_CTX)\n",
                         static_cast<uint32_t>(_mm_cvtsi128_si32(c1.r[2])), static_cast<uint32_t>(_mm_cvtsi128_si32(c2.r[2])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(c3.r[2])));
        }
    }
    if (rtN != 0u)
    {
        std::string line;
        char buf[320];
        std::snprintf(buf, sizeof(buf), "[fret] 0x%06x n=%llu from 0x%06x v0=0x%x f0=%g a0=0x%x a1=0x%x a2=0x%x",
                      targetPc, static_cast<unsigned long long>(rtN), sourcePc, GPR_U32(ctx, 2), ctx->f[0],
                      rtArgs[0], rtArgs[1], rtArgs[2]);
        line += buf;
        // Collider results after the call: flags (+0x50) and wall distance (+0x120) of a0; for an
        // object argument in a1, its type words and position (+0x900).
        auto rd32 = [&](uint32_t a) -> uint32_t {
            uint32_t v = 0;
            if (a >= 0x100000u && a < 0x02000000u)
                std::memcpy(&v, rdram + ((a & ~3u) & PS2_RAM_MASK), 4);
            return v;
        };
        auto rdf = [&](uint32_t a) -> float { const uint32_t v = rd32(a); float f; std::memcpy(&f, &v, 4); return f; };
        std::snprintf(buf, sizeof(buf), " post:a0.flags=0x%x a0.wall=%g a1.type=0x%x/0x%x a1.pos=(%.2f %.2f %.2f)",
                      rd32(rtArgs[0] + 0x50u), rdf(rtArgs[0] + 0x120u), rd32(rtArgs[1] + 0x10u), rd32(rtArgs[1] + 0x14u),
                      rdf(rtArgs[1] + 0x900u), rdf(rtArgs[1] + 0x904u), rdf(rtArgs[1] + 0x908u));
        line += buf;
        for (int i = 0; i < 3; ++i)
        {
            if (rtArgs[i] < 0x100000u || rtArgs[i] >= 0x02000000u)
                continue;
            std::snprintf(buf, sizeof(buf), "\n[fret]   *a%d:", i);
            line += buf;
            for (int w = 0; w < 12; ++w)
            {
                float f;
                std::memcpy(&f, &rtDump[i][w], 4);
                if (std::fabs(f) > 1e-6f && std::fabs(f) < 1e7f)
                    std::snprintf(buf, sizeof(buf), " %g", f);
                else
                    std::snprintf(buf, sizeof(buf), " 0x%x", rtDump[i][w]);
                line += buf;
            }
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    --t_statDispatchDepth;
    const uint64_t statElapsed = __rdtsc() - statStart;
    if (inclSlot >= 0)
    {
        MokInclEntry &entry = g_inclTable[inclSlot];
        entry.ticks += __rdtsc() - inclStart;
        ++entry.calls;
    }
    g_statDispatchTicks.fetch_add(statElapsed, std::memory_order_relaxed);
    g_statDispatchCalls.fetch_add(1u, std::memory_order_relaxed);
    if (statRoot)
    {
        g_statDispatchRootTicks.fetch_add(statElapsed, std::memory_order_relaxed);
        g_statDispatchRootCalls.fetch_add(1u, std::memory_order_relaxed);
    }
    return statResult;
}

static __declspec(noinline) void mokTraceDispatch(PS2Memory &m_memory,
                                                  uint8_t *rdram,
                                                  R5900Context *ctx,
                                                  uint32_t targetPc,
                                                  uint32_t sourcePc,
                                                  PS2Runtime::GuestBranchKind kind)
{
    // MOK_TRACE_DISPATCH_V92: opt-in call trace. Set PS2X_TRACE_DISPATCH=<max events> to enable; unset = no effect.
    {
        static const long s_mokTraceLimit = []() -> long
        {
            const char *v = std::getenv("PS2X_TRACE_DISPATCH");
            return v ? std::atol(v) : 0L;
        }();
        if (s_mokTraceLimit > 0)
        {
            static std::atomic<long> s_mokTraceCount{0};
            const long n = s_mokTraceCount.fetch_add(1, std::memory_order_relaxed);
            if (n < s_mokTraceLimit)
            {
                std::fprintf(stderr, "[trace-dispatch] %ld kind=%d src=0x%x tgt=0x%x\n", n, static_cast<int>(kind), sourcePc, targetPc);
            }
        }
    }

    // MOK_ABORT_TRACE: opt-in trace of explicit guest abort/assert/exception paths.
    {
        static const bool s_abortTrace = std::getenv("MOK_ABORT_TRACE") != nullptr;
        if (s_abortTrace && (targetPc == 0x3800b0u || targetPc == 0x37ff10u))
        {
            const uint32_t allocSize = getRegU32(ctx, 4);
            if (allocSize >= 0x4000u)
            {
                static std::atomic<int> s_allocEntryCount{0};
                if (s_allocEntryCount.fetch_add(1, std::memory_order_relaxed) < 120)
                {
                    std::fprintf(stderr,
                                 "[alloc-entry] tgt=0x%06x size=0x%X (%u) src=0x%06x sp=0x%08x\n",
                                 targetPc, allocSize, allocSize, sourcePc, getRegU32(ctx, 29));
                }
            }
        }
        if (s_abortTrace && (targetPc == 0x2a24d0u || targetPc == 0x2a2148u || targetPc == 0x2c11e8u))
        {
            const uint32_t p = getRegU32(ctx, 5);
            if (p >= 0x00010000u && p < PS2_RAM_SIZE)
            {
                uint32_t len = 0;
                while (len < 0x200000u && rdram[(p + len) & PS2_RAM_MASK] != 0)
                {
                    ++len;
                }
                char sbuf[121];
                int n = 0;
                for (; n < 120; ++n)
                {
                    const char c = static_cast<char>(rdram[(p + static_cast<uint32_t>(n)) & PS2_RAM_MASK]);
                    if (c == '\0' || c == '\n' || c == '\r') { break; }
                    sbuf[n] = (c >= 0x20 && c < 0x7f) ? c : '.';
                }
                sbuf[n] = '\0';
                std::fprintf(stderr, "[script-entry] tgt=0x%06x ptr=0x%08x len=0x%X text=\"%s\"\n",
                             targetPc, p, len, sbuf);
            }
        }
        if (s_abortTrace && targetPc == 0x38b4c8u)
        {
            static std::atomic<int> s_sbrkCount{0};
            if (s_sbrkCount.fetch_add(1, std::memory_order_relaxed) < 160)
            {
                const uint32_t cur = m_memory.read32(0x003FD384u);
                std::fprintf(stderr, "[sbrk-entry] cur=0x%08x inc=0x%X new=0x%08X src=0x%06x\n",
                             cur, getRegU32(ctx, 4), cur + getRegU32(ctx, 4), sourcePc);
            }
        }
        if (s_abortTrace && (targetPc == 0x381598u || targetPc == 0x381578u || targetPc == 0x37bad0u ||
                             targetPc == 0x37bae0u || targetPc == 0x37bca0u || targetPc == 0x37c348u ||
                             targetPc == 0x37c678u || targetPc == 0x37c858u || targetPc == 0x37cd80u ||
                             targetPc == 0x37df58u || targetPc == 0x37dfd8u || targetPc == 0x37da98u ||
                             targetPc == 0x382968u || targetPc == 0x3827c0u || targetPc == 0x38b5a0u ||
                             targetPc == 0x393210u))
        {
            static std::atomic<int> s_abortTraceCount{0};
            if (s_abortTraceCount.fetch_add(1, std::memory_order_relaxed) < 200)
            {
                const uint32_t sp = getRegU32(ctx, 29);
                const uint32_t ra = getRegU32(ctx, 31);
                std::fprintf(stderr,
                             "[abort-trace] tgt=0x%06x src=0x%06x ra=0x%08x sp=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
                             targetPc, sourcePc, ra, sp, getRegU32(ctx, 4), getRegU32(ctx, 5),
                             getRegU32(ctx, 6), getRegU32(ctx, 7));
                for (uint32_t ai = 4u; ai <= 7u; ++ai)
                {
                    const uint32_t p = getRegU32(ctx, ai);
                    if (p >= 0x00010000u && p < PS2_RAM_SIZE)
                    {
                        char sbuf[81];
                        int n = 0;
                        for (; n < 80; ++n)
                        {
                            const char c = static_cast<char>(rdram[(p + static_cast<uint32_t>(n)) & PS2_RAM_MASK]);
                            if (c == '\0' || (c < 0x20 && c != '\n')) { break; }
                            sbuf[n] = c;
                        }
                        sbuf[n] = '\0';
                        if (n >= 4)
                        {
                            std::fprintf(stderr, "[abort-trace]   a%u str: %s\n", ai, sbuf);
                        }
                    }
                }
                if (sp >= 0x100u && sp < PS2_RAM_SIZE)
                {
                    const uint32_t limit = std::min<uint32_t>(PS2_RAM_SIZE - sp, 0x00000800u);
                    for (uint32_t off = 0u; off + 4u <= limit; off += 4u)
                    {
                        const uint32_t value = m_memory.read32(sp + off);
                        if (value >= 0x00100000u && value < 0x00400000u)
                        {
                            std::fprintf(stderr, "[abort-trace]   stk sp+0x%03x = 0x%08x\n", off, value);
                        }
                    }
                }
            }
        }
    }

    // MOK_MOVIE_TRACE: opt-in log of the game's movie-path entry points (diagnostic; unset = no effect).
    {
        static const bool s_movieTrace = std::getenv("MOK_MOVIE_TRACE") != nullptr;
        if (s_movieTrace)
        {
            const char *name = nullptr;
            switch (targetPc)
            {
            case 0x1043c8u: name = "PlayMovie"; break;
            case 0x1044f0u: name = "PlayPreLevelMovie"; break;
            case 0x100e80u: name = "PlayPostLevelMovie"; break;
            case 0x104850u: name = "GetPreLevelMovie"; break;
            case 0x104370u: name = "func_104370"; break;
            case 0x2c7490u: name = "MovieManager_request"; break;
            case 0x34bb50u: name = "movMoviePlayer_defMain"; break;
            case 0x34bb78u: name = "movMoviePlayer_PreInitialize"; break;
            case 0x2dcae0u: name = "ShowIntroMovie"; break;
            case 0x2dc670u: name = "ShowDemoMovie"; break;
            case 0x104688u: name = "func_104688"; break;
            case 0x2c72c0u: name = "MovieManager_playIfRequested"; break;
            case 0x345110u: name = "memGetTempBufferSize"; break;
            case 0x34a480u: name = "movMoviePlayer_ctor"; break;
            case 0x34b7c0u: name = "movMoviePlayer_GetBufferSize"; break;
            case 0x38ed90u: name = "sceOpen"; break;
            case 0x38f018u: name = "sceClose"; break;
            default: break;
            }
            // Only log playIfRequested / sceOpen / sceClose when called from the movie path.
            static int s_pirCount = 0;
            if (name && targetPc == 0x2c72c0u && ++s_pirCount > 6)
            {
                name = nullptr;
            }
            if (name && targetPc == 0x38f018u &&
                !(sourcePc >= 0x2c7000u && sourcePc < 0x2c8400u))
            {
                name = nullptr;
            }
            if (name && targetPc == 0x38ed90u)
            {
                char path[96] = {};
                const uint32_t pa = GPR_U32(ctx, 4);
                for (uint32_t i = 0; i + 1 < sizeof(path); ++i)
                {
                    const uint8_t c = m_memory.read8(pa + i);
                    if (!c) break;
                    path[i] = static_cast<char>(c);
                }
                if (std::strstr(path, "PSS") == nullptr && !(sourcePc >= 0x2c7000u && sourcePc < 0x2c8400u))
                {
                    name = nullptr;
                }
                else
                {
                    std::fprintf(stderr, "[movie] sceOpen path=\"%s\" from 0x%06x\n", path, sourcePc);
                }
            }
            if (name)
            {
                const uint32_t gp = GPR_U32(ctx, 28);
                const uint32_t cfg = m_memory.read32(gp - 0x1ff8u);
                if (targetPc == 0x2c7490u)
                {
                    std::fprintf(stderr, "[movie]   cfg=gp[-1ff8]=0x%08x cfg[0]=%u cfg[0x104]=%u\n", cfg,
                                 cfg ? m_memory.read32(cfg) : 0u, cfg ? m_memory.read32(cfg + 0x104u) : 0u);
                }
                std::fprintf(stderr,
                             "[movie] %s from 0x%06x a0=0x%x a1=0x%x a2=0x%x gp[-4bb0]=%u b3dbcb1=%u skipPre=%u\n",
                             name, sourcePc, GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6),
                             m_memory.read32(gp - 0x4bb0u), m_memory.read8(0x3dbcb1u), m_memory.read8(0x434fd4u));
            }
        }
    }

    // MOK_LEVEL_WATCH: opt-in log of changes to the runLevel exit conditions (diagnostic; unset = no effect).
    // runLevel (0x100438) leaves its loop when gp[-0x4bb4] is set, which follows from
    // levelDone (0x3eb07c), the abort byte (0x3eb08a) or the 0x3dba60 counter matching 0x3dba3c.
    // The next level comes from *(*(gp-0x2f2c)+0x170). Each change is attributed to the dispatch
    // edge on which it was first seen, so the writer is the function that ran just before.
    {
        static const bool s_levelWatch = std::getenv("MOK_LEVEL_WATCH") != nullptr;
        if (s_levelWatch)
        {
            static uint32_t s_last[6] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
            static uint32_t s_prevTarget = 0u;
            const uint32_t gp = 0x439b70u;
            const uint32_t lp = m_memory.read32(gp - 0x2f2cu);
            const uint32_t cur[6] = {
                m_memory.read32(gp - 0x4bb4u),
                m_memory.read32(0x3eb07cu),
                m_memory.read8(0x3eb08au),
                (static_cast<uint32_t>(m_memory.read16(0x3dba60u)) << 16) | (m_memory.read32(0x3dba3cu) & 0xffffu),
                (lp != 0u && lp < 0x2000000u) ? m_memory.read32(lp + 0x7cu) : 0xffffffffu,
                (lp != 0u && lp < 0x2000000u) ? m_memory.read32(lp + 0x170u) : 0xffffffffu,
            };
            static const char *kNames[6] = {"exitFlag", "levelDone", "abortByte", "ctr74d0", "level", "nextLevel"};
            for (int i = 0; i < 6; ++i)
            {
                if (cur[i] != s_last[i])
                {
                    std::fprintf(stderr, "[lvlwatch] %s 0x%x -> 0x%x seen at dispatch 0x%06x -> 0x%06x (prev target 0x%06x) ra=0x%x\n",
                                 kNames[i], s_last[i], cur[i], sourcePc, targetPc, s_prevTarget, GPR_U32(ctx, 31));
                    s_last[i] = cur[i];
                }
            }
            s_prevTarget = targetPc;
            static uint32_t s_trail[16] = {};
            static uint32_t s_trailPos = 0u;
            s_trail[s_trailPos++ & 15u] = (sourcePc & 0xffffffu);
            s_trail[s_trailPos++ & 15u] = targetPc;

            // Story progress flags (gp-0x2f10, 64-bit): LastCompletedLevel() is derived from them.
            {
                static uint64_t s_progress = ~0ull;
                const uint64_t progress = (static_cast<uint64_t>(m_memory.read32(gp - 0x2f0cu)) << 32) | m_memory.read32(gp - 0x2f10u);
                if (progress != s_progress)
                {
                    std::fprintf(stderr, "[progress] 0x%016llx -> 0x%016llx seen at dispatch 0x%06x -> 0x%06x ra=0x%x\n",
                                 static_cast<unsigned long long>(s_progress), static_cast<unsigned long long>(progress),
                                 sourcePc, targetPc, GPR_U32(ctx, 31));
                    std::fprintf(stderr, "[progress]   trail:");
                    for (uint32_t k = 0; k < 16u; ++k)
                        std::fprintf(stderr, " %06x", s_trail[(s_trailPos + k) & 15u]);
                    std::fprintf(stderr, "\n");
                    s_progress = progress;
                }
            }

            // While level 7 runs, log each function the first time it is entered.
            static std::unordered_set<uint32_t> s_seenInLevel;
            static bool s_armed = false;
            if (cur[4] == 7u)
            {
                if (!s_armed)
                {
                    s_armed = true;
                    s_seenInLevel.clear();
                }
                // Inn door (object type 0x32a in the gp[-0x2f44]+0x94 list): log its state byte (+0xc50).
                static uint32_t s_doorObj = 0u;
                static uint32_t s_doorScan = 0u;
                static uint32_t s_doorState = ~0u;
                if (s_doorObj == 0u && (++s_doorScan & 0x3ffu) == 0u)
                {
                    const uint32_t mgr = m_memory.read32(gp - 0x2f44u);
                    uint32_t obj = (mgr != 0u && mgr < 0x2000000u) ? m_memory.read32(mgr + 0x94u) : 0u;
                    for (int guard = 0; obj != 0u && obj < 0x2000000u && guard < 4096; ++guard)
                    {
                        const uint32_t info = m_memory.read32(obj + 0x890u);
                        if (info != 0u && info < 0x2000000u && m_memory.read32(info) == 0x32au)
                        {
                            s_doorObj = obj;
                            std::fprintf(stderr, "[door] inn door obj=0x%x\n", obj);
                            break;
                        }
                        obj = m_memory.read32(obj + 4u);
                    }
                }
                if (s_doorObj != 0u)
                {
                    const uint32_t st = m_memory.read8(s_doorObj + 0xc50u);
                    if (st != s_doorState)
                    {
                        std::fprintf(stderr, "[door] state %u -> %u seen at dispatch 0x%06x -> 0x%06x (prev target 0x%06x) ra=0x%x\n",
                                     s_doorState, st, sourcePc, targetPc, s_prevTarget, GPR_U32(ctx, 31));
                        s_doorState = st;
                        std::fprintf(stderr, "[door]   trail:");
                        for (uint32_t k = 0; k < 16u; ++k)
                            std::fprintf(stderr, " %06x", s_trail[(s_trailPos + k) & 15u]);
                        std::fprintf(stderr, "\n");
                    }
                }

                // Front-end script commands are dispatched from fe_process_command+0x23c; a1 points at
                // the command's text. Log each command (consecutive repeats collapsed).
                static uint64_t s_lastCmd = 0;
                if (sourcePc == 0x2a067cu)
                {
                    const uint32_t textAddr = GPR_U32(ctx, 5);
                    const uint64_t key = (static_cast<uint64_t>(targetPc) << 32) | textAddr;
                    if (key != s_lastCmd)
                    {
                        s_lastCmd = key;
                        char text[72] = {};
                        for (uint32_t i = 0; i + 1 < sizeof(text); ++i)
                        {
                            const uint8_t c = m_memory.read8(textAddr + i);
                            if (c == 0 || c == '\n' || c == '\r') break;
                            text[i] = static_cast<char>(c);
                        }
                        std::fprintf(stderr, "[fecmd] 0x%06x \"%s\" a0=0x%x\n", targetPc, text, GPR_U32(ctx, 4));
                    }
                }
                if (s_seenInLevel.insert(targetPc).second)
                {
                    std::fprintf(stderr, "[lvlnew] 0x%06x from 0x%06x a0=0x%x a1=0x%x\n",
                                 targetPc, sourcePc, GPR_U32(ctx, 4), GPR_U32(ctx, 5));
                }
            }
        }
    }

    // MOK_TRAIN_TRACE=1: log Mark of Kri training state changes (state byte at
    // *(gp-0x3D40)+0x36, read by every trainer practice thread) and the calls that drive them.
    {
        static const bool s_trainTrace = []() { const char *v = std::getenv("MOK_TRAIN_TRACE"); return v && v[0] == '1'; }();
        if (s_trainTrace && targetPc >= 0x1ab000u && targetPc < 0x1b5000u)
        {
            static uint32_t s_lastState = 0xFFFFFFFFu;
            static uint32_t s_lastTarget = 0u;
            const uint32_t gp = GPR_U32(ctx, 28);
            uint32_t state = 0xFFu;
            if (gp >= 0x3D40u)
            {
                const uint32_t obj = *reinterpret_cast<const uint32_t *>(rdram + ((gp - 0x3D40u) & PS2_RAM_MASK));
                if (obj != 0u && (obj & PS2_RAM_MASK) + 0x40u < PS2_RAM_SIZE)
                    state = rdram[(obj + 0x36u) & PS2_RAM_MASK];
            }
            if (state != s_lastState || targetPc != s_lastTarget)
            {
                if (state != s_lastState || (targetPc != 0x1ac838u && targetPc != 0x1ac208u && targetPc != 0x1ac380u))
                    std::fprintf(stderr, "[train] t=%llums target=0x%06x state=%u\n",
                                 static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count() % 10000000ull),
                                 targetPc, state);
                s_lastState = state;
                s_lastTarget = targetPc;
            }
        }
        // Player/lock watch, same fields as audits/pine_sword_watch.py reads from PCSX2.
        if (s_trainTrace)
        {
            static auto s_nextWatch = std::chrono::steady_clock::now();
            const auto nowW = std::chrono::steady_clock::now();
            if (nowW >= s_nextWatch)
            {
                s_nextWatch = nowW + std::chrono::milliseconds(200);
                auto r32 = [&](uint32_t a) -> uint32_t {
                    uint32_t v;
                    std::memcpy(&v, rdram + ((a & ~3u) & PS2_RAM_MASK), 4);
                    return v;
                };
                auto f32 = [&](uint32_t a) -> float {
                    const uint32_t v = r32(a);
                    float f;
                    std::memcpy(&f, &v, 4);
                    return f;
                };
                constexpr uint32_t kGp = 0x439B70u;
                const uint32_t tobj = r32(kGp - 0x3D40u);
                const int state = tobj ? static_cast<int>((r32(tobj + 0x34u) >> 16) & 0xFFu) : -1;
                const uint32_t ph = r32(kGp - 0x2F4Cu);
                const uint32_t obj = ph ? r32(ph + 0x10u) : 0u;
                std::string line;
                char buf[256];
                std::snprintf(buf, sizeof(buf), "state=%d obj=0x%x", state, obj);
                line += buf;
                // MOK_TELEPORT_FILE=<path> (test drivers only): when the file exists and holds "x y z", Rau is
                // moved there once and the file is deleted, so a driver can stand him next to the trainer
                // instead of steering through the tavern.
                static const char *s_teleportFile = std::getenv("MOK_TELEPORT_FILE");
                if (s_teleportFile && obj)
                {
                    if (FILE *tf = std::fopen(s_teleportFile, "rb"))
                    {
                        float tp[3] = {0.0f, 0.0f, 0.0f};
                        const int got = std::fscanf(tf, "%f %f %f", &tp[0], &tp[1], &tp[2]);
                        std::fclose(tf);
                        std::remove(s_teleportFile);
                        const float fx = got == 3 ? f32(obj + 0x900u) - tp[0] : 0.0f;
                        const float fz = got == 3 ? f32(obj + 0x908u) - tp[2] : 0.0f;
                        // Only from the room the target is in: elsewhere the same triplet also matched other data
                        // (YBF1 rewrote 7 copies from z=-56) and Rau vanished from the screen.
                        if (got == 3 && fx * fx + fz * fz > 40.0f * 40.0f)
                            std::fprintf(stderr, "[teleport] skipped: obj=0x%x at (%.2f %.2f %.2f) is too far from the target\n", obj,
                                         f32(obj + 0x900u), f32(obj + 0x904u), f32(obj + 0x908u));
                        else if (got == 3)
                        {
                            // The position lives in several copies (0x900 is rebuilt from another each frame):
                            // every x,y,z triplet in the object equal to the current one is replaced.
                            const float cur[3] = {f32(obj + 0x900u), f32(obj + 0x904u), f32(obj + 0x908u)};
                            std::string hits;
                            // Searched through all of EE RAM: the physics copy lives outside the object.
                            for (uint32_t addr = 0x100000u; addr + 12u <= 0x2000000u; addr += 4u)
                            {
                                bool same = true;
                                for (uint32_t k = 0; k < 3u && same; ++k)
                                    same = std::fabs(f32(addr + 4u * k) - cur[k]) < 1.0e-3f;
                                if (!same)
                                    continue;
                                for (uint32_t k = 0; k < 3u; ++k)
                                    std::memcpy(rdram + ((addr + 4u * k) & PS2_RAM_MASK), &tp[k], 4);
                                char hb[16];
                                std::snprintf(hb, sizeof(hb), " 0x%x", addr);
                                hits += hb;
                            }
                            std::fprintf(stderr, "[teleport] obj=0x%x (%.2f %.2f %.2f) -> (%.2f %.2f %.2f) at%s\n", obj, cur[0], cur[1],
                                         cur[2], tp[0], tp[1], tp[2], hits.c_str());
                        }
                    }
                }
                if (obj)
                {
                    const float px = f32(obj + 0x900u), py = f32(obj + 0x904u), pz = f32(obj + 0x908u);
                    const uint32_t locks = r32(obj + 0x1820u) & 0xFFu;
                    std::snprintf(buf, sizeof(buf), " pos=(%.2f %.2f %.2f) freeze=%u locks=%u", px, py, pz,
                                  r32(obj + 0x1D70u), locks);
                    line += buf;
                    for (uint32_t k = 0; k < locks && k < 3u; ++k)
                    {
                        const uint32_t h = r32(obj + 0x17F0u + 4u * k);
                        if (!h)
                            continue;
                        const uint32_t tob = r32(h + 0x10u);
                        const float tx = f32(tob + 0x900u), ty = f32(tob + 0x904u), tz = f32(tob + 0x908u);
                        const float dx = tx - px, dz = tz - pz;
                        std::snprintf(buf, sizeof(buf), " | L%u obj=0x%x type=0x%x pos=(%.2f %.2f %.2f) dist=%.2f hits=%u",
                                      k, tob, r32(tob + 0x14u), tx, ty, tz, std::sqrt(dx * dx + dz * dz), r32(tob + 0x1854u));
                        line += buf;
                    }
                }
                // MOK_RAM_DUMP=1: full 32 MB EE RAM dumps for offline diffing against PCSX2 (MOK_ORACLE):
                // audits/PORT_RAM_LEVEL.bin 5 s after the trainer object and player exist,
                // audits/PORT_RAM_SWORD.bin once Rau has stood in the sword-practice yard (z < -45) for 3 s.
                {
                    static const bool s_ramDump = []() { const char *v = std::getenv("MOK_RAM_DUMP"); return v && v[0] == '1'; }();
                    static int s_ramDumps = 0;
                    static std::chrono::steady_clock::time_point s_since{};
                    static int s_cond = -1;
                    if (s_ramDump && s_ramDumps < 2 && obj)
                    {
                        const int cond = (s_ramDumps == 0) ? (tobj != 0u ? 0 : -1) : (f32(obj + 0x908u) < -45.0f ? 1 : -1);
                        if (cond != s_cond)
                        {
                            s_cond = cond;
                            s_since = nowW;
                        }
                        const auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(nowW - s_since).count();
                        if (cond >= 0 && heldMs >= (cond == 0 ? 5000 : 3000))
                        {
                            const char *path = (cond == 0) ? "audits/PORT_RAM_LEVEL.bin" : "audits/PORT_RAM_SWORD.bin";
                            if (FILE *rf = std::fopen(path, "wb"))
                            {
                                std::fwrite(rdram, 1, PS2_RAM_SIZE, rf);
                                std::fclose(rf);
                                std::fprintf(stderr, "[watch] RAM dumped to %s\n", path);
                            }
                            ++s_ramDumps;
                            s_cond = -1;
                        }
                    }
                }
                // Snapshot the memory the movement code reads once Rau is unfrozen with a lock held
                // (3 s and 10 s into that phase), for diffing against audits/pine_sword_watch.py dumps.
                {
                    static int s_dumpsDone = 0;
                    static std::chrono::steady_clock::time_point s_phaseStart{};
                    static bool s_inPhase = false;
                    const bool phase = obj && r32(obj + 0x1D70u) == 0u && (r32(obj + 0x1820u) & 0xFFu) >= 1u;
                    if (phase && !s_inPhase)
                        s_phaseStart = nowW;
                    s_inPhase = phase;
                    g_mokSwordPhase.store(phase, std::memory_order_relaxed);
                    const auto inPhaseMs = std::chrono::duration_cast<std::chrono::milliseconds>(nowW - s_phaseStart).count();
                    if (phase && s_dumpsDone < 2 && inPhaseMs >= (s_dumpsDone == 0 ? 3000 : 10000))
                    {
                        const uint32_t p2f38 = r32(kGp - 0x2F38u);
                        const uint32_t regions[][2] = {
                            {obj, 0x2000u},
                            {0x3C4590u, 0x400u},
                            {0x3DBA90u, 0x200u},
                            {p2f38, 0x800u},
                            {p2f38 ? r32(p2f38 + 0x6F0u) : 0u, 0x400u},
                            {tobj, 0x100u},
                            {kGp - 0x4000u, 0x5000u},
                        };
                        char path[128];
                        std::snprintf(path, sizeof(path), "audits/PORT_SWORD_DUMP_%d.bin", s_dumpsDone);
                        if (FILE *df = std::fopen(path, "wb"))
                        {
                            for (const auto &rg : regions)
                            {
                                const uint32_t a = rg[0] & PS2_RAM_MASK;
                                const uint32_t n = (rg[0] && a + rg[1] <= PS2_RAM_SIZE) ? rg[1] : 0u;
                                std::fwrite(&rg[0], 4, 1, df);
                                std::fwrite(&n, 4, 1, df);
                                if (n)
                                    std::fwrite(rdram + a, 1, n, df);
                            }
                            std::fclose(df);
                            std::fprintf(stderr, "[watch] dumped %s\n", path);
                        }
                        ++s_dumpsDone;
                    }
                }
                static std::string s_lastWatch;
                if (line != s_lastWatch)
                {
                    std::fprintf(stderr, "[watch] %s\n", line.c_str());
                    s_lastWatch = line;
                }
            }
        }
        if (s_trainTrace && (targetPc == 0x222020u || targetPc == 0x166940u || targetPc == 0x218ce8u ||
                             targetPc == 0x166980u || targetPc == 0x218ba0u || targetPc == 0x1abe10u))
        {
            std::fprintf(stderr, "[train] call 0x%06x from 0x%06x a0=0x%x a1=0x%x a2=0x%x\n", targetPc, sourcePc,
                         GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6));
        }
    }

    // MOK_TRACE_FUNCS=<hex>,<hex>,...: log entries into the listed guest functions (first 400 per
    // function, with caller and a0-a3) plus a count summary every 5 s while any of them run.
    {
        struct FuncTrace
        {
            std::unordered_map<uint32_t, uint64_t> counts;
            bool enabled = false;
        };
        static FuncTrace *s_ft = []() {
            auto *ft = new FuncTrace();
            if (const char *v = std::getenv("MOK_TRACE_FUNCS"))
            {
                std::string list(v);
                size_t pos = 0;
                while (pos < list.size())
                {
                    size_t comma = list.find(',', pos);
                    if (comma == std::string::npos)
                        comma = list.size();
                    const std::string item = list.substr(pos, comma - pos);
                    if (!item.empty())
                        ft->counts[static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 16))] = 0u;
                    pos = comma + 1;
                }
                ft->enabled = !ft->counts.empty();
            }
            return ft;
        }();
        if (s_ft->enabled)
        {
            auto it = s_ft->counts.find(targetPc);
            if (it != s_ft->counts.end())
            {
                const uint64_t n = ++it->second;
                if (n <= 400u)
                    std::fprintf(stderr, "[ftrace] 0x%06x n=%llu from 0x%06x a0=0x%x a1=0x%x a2=0x%x a3=0x%x\n", targetPc,
                                 static_cast<unsigned long long>(n), sourcePc, GPR_U32(ctx, 4), GPR_U32(ctx, 5),
                                 GPR_U32(ctx, 6), GPR_U32(ctx, 7));
                static auto s_next = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                const auto now = std::chrono::steady_clock::now();
                if (now >= s_next)
                {
                    s_next = now + std::chrono::seconds(5);
                    std::string line;
                    char buf[48];
                    for (const auto &kv : s_ft->counts)
                    {
                        std::snprintf(buf, sizeof(buf), " %06x=%llu", kv.first, static_cast<unsigned long long>(kv.second));
                        line += buf;
                    }
                    std::fprintf(stderr, "[ftrace-sum]%s\n", line.c_str());
                }
            }
        }
    }

    // MOK_CALL_HIST: opt-in per-target entry histogram (diagnostic; unset = no effect).
    // Counts every inter-function dispatch (calls, tail jumps, indirect jumps) and
    // records first/last entry time so silent phases can be correlated in time.
    {
        struct HistEntry
        {
            uint64_t count = 0;
            uint64_t firstMs = 0;
            uint64_t lastMs = 0;
        };
        static const bool s_histEnabled = std::getenv("MOK_CALL_HIST") != nullptr;
        static std::unordered_map<uint32_t, HistEntry> s_hist;
        static std::atomic<uint64_t> s_histTotal{0};
        static const auto s_histOrigin = std::chrono::steady_clock::now();
        if (s_histEnabled)
        {
            const uint64_t nowMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - s_histOrigin)
                    .count());
            HistEntry &e = s_hist[targetPc];
            if (e.count == 0)
            {
                e.firstMs = nowMs;
            }
            e.lastMs = nowMs;
            ++e.count;
            // Caller attribution for the two root sound-entry points.
            static std::unordered_map<uint32_t, uint64_t> s_mgrCallers;
            static std::unordered_map<uint32_t, uint64_t> s_sysCallers;
            if (targetPc == 0x21e2c0u) { ++s_mgrCallers[sourcePc]; }
            else if (targetPc == 0x358f20u) { ++s_sysCallers[sourcePc]; }
            // Per-5s deltas for a fixed watch list, so the exact second at which
            // each sound-path entry stops being reached is visible.
            static uint64_t s_hbNextMs = 5000ull;
            if (nowMs >= s_hbNextMs)
            {
                s_hbNextMs = nowMs + 5000ull;
                static const uint32_t kHb[] = {
                    0x21e2c0u, 0x358f20u, 0x359360u, 0x21f408u, 0x21eca8u, 0x35a348u,
                    0x35bfc8u, 0x35c758u, 0x359ea8u, 0x2c6f78u, 0x2c7028u, 0x35a988u,
                    0x35b368u, 0x35b638u, 0x35cb50u, 0x35cc10u, 0x2af788u, 0x2d2330u,
                    0x2d7358u, 0x2da0a8u, 0x21f7f0u, 0x222520u, 0x222540u, 0x2c6b08u};
                constexpr size_t kHbCount = sizeof(kHb) / sizeof(kHb[0]);
                static uint64_t s_hbPrev[kHbCount] = {0};
                char buf[1200];
                int off = 0;
                for (size_t i = 0; i < kHbCount; ++i)
                {
                    auto it = s_hist.find(kHb[i]);
                    const uint64_t c = (it == s_hist.end()) ? 0ull : it->second.count;
                    const uint64_t d = c - s_hbPrev[i];
                    s_hbPrev[i] = c;
                    off += std::snprintf(buf + off, sizeof(buf) - static_cast<size_t>(off),
                                         " %06x=%llu", kHb[i], static_cast<unsigned long long>(d));
                    if (off > static_cast<int>(sizeof(buf)) - 40) { break; }
                }
                std::fprintf(stderr, "[call-hb] t=%llums%s\n",
                             static_cast<unsigned long long>(nowMs), buf);
                auto dumpCallers = [](const char *what, std::unordered_map<uint32_t, uint64_t> &m) {
                    std::vector<std::pair<uint32_t, uint64_t>> v(m.begin(), m.end());
                    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                    for (size_t i = 0; i < v.size() && i < 6; ++i)
                    {
                        std::fprintf(stderr, "[call-hb] %s caller 0x%06x src=%llu\n", what, v[i].first,
                                     static_cast<unsigned long long>(v[i].second));
                    }
                };
                dumpCallers("mgr", s_mgrCallers);
                dumpCallers("sys", s_sysCallers);
            }
            const uint64_t total = s_histTotal.fetch_add(1, std::memory_order_relaxed) + 1;
            static const uint64_t s_dumpEvery = []() {
                const char *v = std::getenv("MOK_CALL_HIST_EVERY");
                const unsigned long long n = v ? std::strtoull(v, nullptr, 10) : 0ull;
                return n != 0ull ? static_cast<uint64_t>(n) : 4000000ull;
            }();
            if (total % s_dumpEvery == 0ull)
            {
                auto dump = [&](const char *label) {
                    std::vector<std::pair<uint32_t, HistEntry>> v(s_hist.begin(), s_hist.end());
                    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.count > b.second.count; });
                    std::fprintf(stderr, "[call-hist] total=%llu targets=%zu section=%s\n",
                                 static_cast<unsigned long long>(total), v.size(), label);
                    size_t shown = 0;
                    for (const auto &kv : v)
                    {
                        // MOK_CALL_HIST_RANGE=<lo>-<hi> (hex guest addresses) adds a range of interest.
                        static const std::pair<uint32_t, uint32_t> s_extra = []() {
                            const char *v = std::getenv("MOK_CALL_HIST_RANGE");
                            uint32_t lo = 0u, hi = 0u;
                            if (v && std::sscanf(v, "%x-%x", &lo, &hi) == 2)
                                return std::make_pair(lo, hi);
                            return std::make_pair(1u, 0u);
                        }();
                        const bool interesting =
                            (kv.first >= s_extra.first && kv.first <= s_extra.second) ||
                            (kv.first >= 0x1e0000u && kv.first < 0x230000u) ||
                            (kv.first >= 0x2c0000u && kv.first < 0x2d0000u) ||
                            (kv.first >= 0x350000u && kv.first < 0x362000u);
                        if (shown < 60 || interesting)
                        {
                            std::fprintf(stderr, "[call-hist] 0x%06x %llu %llu %llu\n", kv.first,
                                         static_cast<unsigned long long>(kv.second.count),
                                         static_cast<unsigned long long>(kv.second.firstMs),
                                         static_cast<unsigned long long>(kv.second.lastMs));
                        }
                        ++shown;
                    }
                };
                dump("top+snd");
            }
        }
    }

}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    if (g_dispatchStats)
        return mokDispatchWithStats(this, rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
    return dispatchGuestBranchImpl(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
}

// What to do about a call to an address without a function. Rare, so not in the way of the others.
static __declspec(noinline) bool mokMissingCall(PS2Runtime *runtime,
                                                uint8_t *rdram,
                                                R5900Context *ctx,
                                                uint32_t targetPc,
                                                uint32_t sourcePc,
                                                uint32_t fallthroughPc,
                                                PS2Runtime::GuestBranchKind kind,
                                                const char *debugName)
{
    runtime->reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

    const PS2Runtime::MissingFunctionPolicy policy = runtime->missingFunctionPolicy();

    if (policy == PS2Runtime::MissingFunctionPolicy::SkipCallDebug)
    {
        ctx->pc = fallthroughPc;
        return true;
    }

    if (policy == PS2Runtime::MissingFunctionPolicy::ContinueToTarget)
    {
        ctx->pc = targetPc;
        // if you need the app to keep open to open debug pannel change this to false
        return false;
    }

    return false;
}

static __declspec(noinline) void mokReportNestedYield(R5900Context *ctx, uint32_t sourcePc, uint32_t targetPc)
{
    static uint32_t s_reports = 0u;
    if (s_reports < 8u)
    {
        ++s_reports;
        std::fprintf(stderr, "[guest-branch:nested-yield] call 0x%x -> 0x%x interrupted at 0x%x, sp=0x%x; not a return\n",
                     sourcePc, targetPc, ctx->pc, getRegU32(ctx, 29));
    }
}

static __declspec(noinline) void mokReportSpMismatch(R5900Context *ctx, uint32_t sourcePc, uint32_t targetPc,
                                                     uint32_t fallthroughPc, uint32_t entrySp)
{
    static uint32_t s_reports = 0u;
    if (s_reports < 8u)
    {
        ++s_reports;
        std::fprintf(stderr, "[guest-branch:sp-mismatch] call 0x%x -> 0x%x returned to 0x%x with sp=0x%x, was 0x%x trace=%s\n",
                     sourcePc, targetPc, fallthroughPc, getRegU32(ctx, 29), entrySp, formatDispatchHistory().c_str());
    }
}

__forceinline bool PS2Runtime::dispatchGuestBranchImpl(uint8_t *rdram,
                                                       R5900Context *ctx,
                                                       uint32_t targetPc,
                                                       uint32_t sourcePc,
                                                       uint32_t fallthroughPc,
                                                       GuestBranchKind kind,
                                                       const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    if (g_dispatchTraces)
        mokTraceDispatch(m_memory, rdram, ctx, targetPc, sourcePc, kind);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        ++g_guestJumpsToScheduler;
        return false;
    }

    uint32_t slot = 0u;
    const RecompiledFunction targetFn =
        generatedFunctionTableSlot(targetPc, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
    if (targetFn == nullptr)
        return mokMissingCall(this, rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
    pushDispatchPc(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t entrySp = getRegU32(ctx, 29);
    const uint64_t yieldsBefore = g_eeCheckpointYields;
    const uint64_t jumpsBefore = g_guestJumpsToScheduler;
    if (g_dispatchStats)
    {
        const uint64_t statBodyStart = __rdtsc();
        targetFn(rdram, ctx, this);
        g_statDispatchBodyTicks.fetch_add(__rdtsc() - statBodyStart, std::memory_order_relaxed);
    }
    else
    {
        targetFn(rdram, ctx, this);
    }

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // A checkpoint below this call asked for control back: ctx->pc is where the guest must resume, not a
    // return. With recursion that address can equal this call's own entry or return address (Mark of Kri:
    // snd_StreamSafeCdSync -> snd_FlushSoundCommands -> snd_StreamSafeCdSync), and carrying on here would
    // run the caller with the inner function's stack pointer and registers.
    if (g_eeCheckpointYields != yieldsBefore)
    {
        if (ctx->pc == entryPc || ctx->pc == fallthroughPc)
            mokReportNestedYield(ctx, sourcePc, targetPc);
        return false;
    }

    // A host-side function that left the pc alone has returned.
    if (ctx->pc == entryPc && g_guestJumpsToScheduler == jumpsBefore)
    {
        ctx->pc = fallthroughPc;
    }

    // A guest function gives the stack pointer back as it got it. If not, the caller is about to restore
    // its registers from the wrong place; say so here, long before the damage shows somewhere else.
    if (ctx->pc == fallthroughPc && getRegU32(ctx, 29) != entrySp)
        mokReportSpMismatch(ctx, sourcePc, targetPc, fallthroughPc, entrySp);

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;
    runVU0Microprogram(ctx, address, 4096);
}

void PS2Runtime::runVU0Microprogram(R5900Context *ctx, uint32_t address, uint32_t maxCycles)
{
    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    // MOK_VU0_TRACE=<n>: log the first n VU0 microprogram runs (entry PC, VI regs, VF10/VF11
    // before and after) and append VU0 data memory at entry to audits/VU0_TRACE_DATA.bin.
    static const long s_vu0TraceLimit = []() { const char *v = std::getenv("MOK_VU0_TRACE"); return v ? std::atol(v) : 0L; }();
    static long s_vu0TraceCount = 0;
    const bool vu0Trace = s_vu0TraceCount < s_vu0TraceLimit;
    float vf11Before[4] = {};
    if (vu0Trace)
    {
        _mm_storeu_ps(vf11Before, ctx->vu0_vf[11]);
        if (FILE *f = std::fopen("audits/VU0_TRACE_DATA.bin", s_vu0TraceCount == 0 ? "wb" : "ab"))
        {
            std::fwrite(vu0Data, 1, PS2_VU0_DATA_SIZE, f);
            std::fwrite(ctx->vu0_vf, 1, sizeof(ctx->vu0_vf), f);
            std::fwrite(ctx->vi, 1, sizeof(ctx->vi), f);
            std::fclose(f);
        }
    }
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, maxCycles);
    copyVu0StateToContext(m_vu0.state(), ctx);
    if (vu0Trace)
    {
        float a[4], b[4];
        _mm_storeu_ps(a, ctx->vu0_vf[10]);
        _mm_storeu_ps(b, ctx->vu0_vf[11]);
        std::string vis;
        char t[24];
        for (int i = 1; i < 16; ++i)
        {
            std::snprintf(t, sizeof(t), " %x", ctx->vi[i]);
            vis += t;
        }
        std::fprintf(stderr, "[vu0] #%ld pc=0x%x itop=%u endpc=0x%x vi:%s | vf11 %g %g %g %g -> %g %g %g %g | vf10 %g %g %g %g\n",
                     s_vu0TraceCount, startPC, ctx->vu0_itop, m_vu0.state().pc, vis.c_str(),
                     vf11Before[0], vf11Before[1], vf11Before[2], vf11Before[3], b[0], b[1], b[2], b[3], a[0], a[1], a[2], a[3]);
        ++s_vu0TraceCount;
    }
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = m_markOfKriHeapMode
                                   ? std::min(kMarkHeapLimit, PS2_RAM_SIZE)
                                   : std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (m_markOfKriHeapMode && base == 0x01E5D150u)
    {
        // The game's arena is one contiguous block; the runtime pools sit above it.
        const uint32_t markHeapEnd = std::min(std::max(base, limit), kMarkHeapLimit);
        m_guestHeapBlocks.push_back({kMarkAuxHeapBase, kMarkAuxHeapSize, true});
        m_guestHeapBlocks.push_back({base, markHeapEnd - base, true});
        limit = markHeapEnd;
    }
    else if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    const bool traceAlloc = mokAllocTraceEnabled();
    if (traceAlloc)
    {
        std::fprintf(stderr,
                     "[MOK_ALLOC] request size=%u (0x%X) align=%u normAlign=%u allocSize=%u "
                     "base=0x%08X end=0x%08X limit=0x%08X blocks=%zu markMode=%d\n",
                     size, size, alignment, normalizedAlignment, allocSize,
                     m_guestHeapBase, m_guestHeapEnd, m_guestHeapLimit,
                     m_guestHeapBlocks.size(), m_markOfKriHeapMode ? 1 : 0);
        for (size_t bi = 0; bi < m_guestHeapBlocks.size(); ++bi)
        {
            const GuestHeapBlock &block = m_guestHeapBlocks[bi];
            std::fprintf(stderr,
                         "[MOK_ALLOC]   block[%zu] addr=0x%08X size=%u (0x%X) end=0x%08X free=%d\n",
                         bi, block.addr, block.size, block.size,
                         static_cast<uint32_t>(static_cast<uint64_t>(block.addr) + block.size),
                         block.free ? 1 : 0);
        }
    }

    size_t selectedIndex = std::numeric_limits<size_t>::max();
    uint32_t selectedAddr = 0u;
    uint64_t bestWaste = std::numeric_limits<uint64_t>::max();
    const GuestHeapPolicy policy = mokHeapPolicy();
    const bool highEdge = mokHeapHighEdge();

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &candidate = m_guestHeapBlocks[i];
        if (!candidate.free)
        {
            continue;
        }

        const uint64_t candidateStart = candidate.addr;
        const uint64_t candidateEnd = candidateStart + static_cast<uint64_t>(candidate.size);
        uint64_t alignedStart = 0u;
        if (highEdge)
        {
            if (candidateEnd < allocSize)
            {
                if (traceAlloc)
                {
                    std::fprintf(stderr,
                                 "[MOK_ALLOC]   cand[%zu] free=%d candEnd=0x%08X highEdge=too_small\n",
                                 i, candidate.free ? 1 : 0, static_cast<uint32_t>(candidateEnd));
                }
                continue;
            }
            const uint64_t rawStart = candidateEnd - allocSize;
            const uint64_t aligned = rawStart & ~static_cast<uint64_t>(normalizedAlignment - 1u);
            if (aligned < candidateStart)
                continue;
            alignedStart = aligned;
        }
        else
        {
            alignedStart = alignGuestHeapValue(candidate.addr, normalizedAlignment);
            if (alignedStart < candidateStart)
            {
                continue;
            }
        }

        const uint64_t alignedEnd = alignedStart + static_cast<uint64_t>(allocSize);
        const bool fits = !(alignedStart > candidateEnd || alignedEnd > candidateEnd);
        const uint64_t waste = candidate.size >= allocSize ? candidate.size - allocSize : 0u;
        if (traceAlloc)
        {
            std::fprintf(stderr,
                         "[MOK_ALLOC]   cand[%zu] free=%d aligned=0x%08X allocEnd=0x%08X "
                         "candEnd=0x%08X waste=%llu fits=%d\n",
                         i, candidate.free ? 1 : 0, static_cast<uint32_t>(alignedStart),
                         static_cast<uint32_t>(alignedEnd), static_cast<uint32_t>(candidateEnd),
                         static_cast<unsigned long long>(waste),
                         fits ? 1 : 0);
        }
        if (!fits)
        {
            continue;
        }

        if (!m_markOfKriHeapMode || policy == GuestHeapPolicy::FirstFit)
        {
            selectedIndex = i;
            selectedAddr = static_cast<uint32_t>(alignedStart);
            break;
        }
        if (policy == GuestHeapPolicy::LastFit)
        {
            selectedIndex = i;
            selectedAddr = static_cast<uint32_t>(alignedStart);
            continue;
        }

        if (policy == GuestHeapPolicy::WorstFit)
        {
            if (selectedIndex == std::numeric_limits<size_t>::max() || waste > bestWaste)
            {
                bestWaste = waste;
                selectedIndex = i;
                selectedAddr = static_cast<uint32_t>(alignedStart);
            }
        }
        else
        {
            if (waste < bestWaste)
            {
                bestWaste = waste;
                selectedIndex = i;
                selectedAddr = static_cast<uint32_t>(alignedStart);
            }
        }
    }

    if (selectedIndex == std::numeric_limits<size_t>::max())
    {
        g_mokAllocFail.fetch_add(1, std::memory_order_relaxed);
        {
            // A failed guest allocation is always worth one concise line: it explains the guest
            // heap state at the moment malloc returned null (and thus why the guest may throw).
            static const bool failLog = []() {
                const char *value = std::getenv("MOK_HEAP_FAIL_LOG");
                return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
            }();
            if (failLog)
            {
                uint64_t freeTotal = 0u;
                uint64_t largestFree = 0u;
                size_t freeBlocks = 0u;
                for (const GuestHeapBlock &b : m_guestHeapBlocks)
                {
                    if (b.free)
                    {
                        freeTotal += b.size;
                        largestFree = std::max<uint64_t>(largestFree, b.size);
                        ++freeBlocks;
                    }
                }
                std::fprintf(stderr,
                             "[mok:heap-fail] size=%u allocSize=%u align=%u base=0x%08X end=0x%08X "
                             "limit=0x%08X blocks=%zu freeBlocks=%zu freeTotal=%llu largestFree=%llu "
                             "allocOk=%llu allocFail=%llu freeOk=%llu freeMiss=%llu\n",
                             size, allocSize, normalizedAlignment, m_guestHeapBase, m_guestHeapEnd,
                             m_guestHeapLimit, m_guestHeapBlocks.size(), freeBlocks,
                             static_cast<unsigned long long>(freeTotal),
                             static_cast<unsigned long long>(largestFree),
                             static_cast<unsigned long long>(g_mokAllocOk.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(g_mokAllocFail.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(g_mokFreeOk.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(g_mokFreeMiss.load(std::memory_order_relaxed)));
                for (size_t bi = 0; bi < m_guestHeapBlocks.size(); ++bi)
                {
                    const GuestHeapBlock &block = m_guestHeapBlocks[bi];
                    std::fprintf(stderr,
                                 "[mok:heap-block] idx=%zu addr=0x%08X end=0x%08X size=%u free=%d\n",
                                 bi, block.addr,
                                 static_cast<uint32_t>(block.addr + block.size),
                                 block.size, block.free ? 1 : 0);
                }
            }
        }
        if (traceAlloc)
        {
            std::fprintf(stderr,
                         "[MOK_ALLOC] result=FAIL reason=no_fit size=%u allocSize=%u "
                         "base=0x%08X limit=0x%08X blocks=%zu "
                         "allocOk=%llu allocFail=%llu freeOk=%llu freeMiss=%llu\n",
                         size, allocSize, m_guestHeapBase, m_guestHeapLimit, m_guestHeapBlocks.size(),
                         static_cast<unsigned long long>(g_mokAllocOk.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_mokAllocFail.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_mokFreeOk.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_mokFreeMiss.load(std::memory_order_relaxed)));
        }
        return 0u;
    }

    const GuestHeapBlock block = m_guestHeapBlocks[selectedIndex];
    const uint64_t blockStart = block.addr;
    const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
    const uint32_t alignedAddr = selectedAddr;
    const uint64_t alignedStart = alignedAddr;
    const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);

    const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
    const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

    if (traceAlloc)
    {
        std::fprintf(stderr,
                     "[MOK_ALLOC] result=OK selected=%zu addr=0x%08X allocSize=%u "
                     "blockStart=0x%08X blockEnd=0x%08X prefix=%u suffix=%u\n",
                     selectedIndex, alignedAddr, allocSize, static_cast<uint32_t>(blockStart),
                     static_cast<uint32_t>(blockEnd), prefixSize, suffixSize);
    }

    std::vector<GuestHeapBlock> replacement;
    replacement.reserve(3);
    if (prefixSize > 0u)
    {
        replacement.push_back({block.addr, prefixSize, true});
    }
    replacement.push_back({alignedAddr, allocSize, false});
    if (suffixSize > 0u)
    {
        replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
    }

    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(selectedIndex));
    m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(selectedIndex),
                             replacement.begin(),
                             replacement.end());

    m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
    g_mokAllocOk.fetch_add(1, std::memory_order_relaxed);
    return alignedAddr;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    const bool traceFree = mokAllocTraceEnabled();
    if (index < 0)
    {
        g_mokFreeMiss.fetch_add(1, std::memory_order_relaxed);
        if (traceFree)
        {
            std::fprintf(stderr,
                         "[MOK_FREE] miss addr=0x%08X (no exact live block; ignored) "
                         "allocOk=%llu freeOk=%llu freeMiss=%llu\n",
                         guestAddr,
                         static_cast<unsigned long long>(g_mokAllocOk.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_mokFreeOk.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_mokFreeMiss.load(std::memory_order_relaxed)));
        }
        return;
    }

    const uint32_t freedAddr = m_guestHeapBlocks[static_cast<size_t>(index)].addr;
    const uint32_t freedSize = m_guestHeapBlocks[static_cast<size_t>(index)].size;
    g_mokFreeOk.fetch_add(1, std::memory_order_relaxed);
    if (traceFree)
    {
        std::fprintf(stderr,
                     "[MOK_FREE] ok addr=0x%08X size=%u (0x%X) allocOk=%llu freeOk=%llu freeMiss=%llu\n",
                     freedAddr, freedSize, freedSize,
                     static_cast<unsigned long long>(g_mokAllocOk.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_mokFreeOk.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_mokFreeMiss.load(std::memory_order_relaxed)));
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    bool markOfKri = false;
    uint32_t asyncFloor = 0u;
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
        if (normalizedBase == 0u)
        {
            normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        }

        markOfKri = (normalizedBase == 0x01E5D150u);
        m_markOfKriHeapMode = markOfKri;
        m_guestHeapSuggestedBase = normalizedBase;
        resetGuestHeapLocked(normalizedBase, guestLimit);
        asyncFloor = m_guestHeapLimit;
    }

    if (markOfKri)
    {
        // Keep async callback stacks strictly above the runtime pools and the guest heap.
        std::lock_guard<std::mutex> stackLock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackFloor = std::max(asyncFloor, std::min(kMarkRuntimePoolTop, PS2_RAM_SIZE));
    }
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapReportedLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    // Report the real end of the configured arena. The game's sbrk (0x38b4c8) rejects any
    // break above this value, so under-reporting it shrinks the guest malloc heap and makes
    // heavy frontend loads throw std::bad_alloc even though the arena has room.
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        std::cerr << "[async-stack-reserve] event=failure reason=zero_size"
                  << " requested=0" << std::endl;
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        std::cerr << "[async-stack-reserve] event=failure reason=aligned_size_zero"
                  << " requested=0x" << std::hex << size << std::dec
                  << std::endl;
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    const uint32_t floor = m_asyncCallbackStackFloor;
    const uint32_t remainingBefore = top > floor ? top - floor : 0u;

    if (top <= allocSize)
    {
        std::cerr << "[async-stack-reserve] event=failure reason=top_not_above_allocation"
                  << " requested=0x" << std::hex << allocSize
                  << " floor=0x" << floor
                  << " old_top=0x" << top
                  << " remaining=0x" << remainingBefore << std::dec
                  << std::endl;
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < floor || base >= top)
    {
        std::cerr << "[async-stack-reserve] event=failure"
                  << " reason=" << (base < floor ? "below_floor" : "invalid_base")
                  << " requested=0x" << std::hex << allocSize
                  << " floor=0x" << floor
                  << " old_top=0x" << top
                  << " candidate_base=0x" << base
                  << " remaining=0x" << remainingBefore << std::dec
                  << std::endl;
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    const uint32_t returnedSp = top - 0x10u;
    const uint32_t remainingAfter = base > floor ? base - floor : 0u;

    std::cerr << "[async-stack-reserve] event=success"
              << " requested=0x" << std::hex << size
              << " allocated=0x" << allocSize
              << " floor=0x" << floor
              << " old_top=0x" << top
              << " base=0x" << base
              << " returned_sp=0x" << returnedSp
              << " new_top=0x" << m_asyncCallbackStackTop
              << " remaining_before=0x" << remainingBefore
              << " remaining_after=0x" << remainingAfter << std::dec
              << std::endl;

    return returnedSp;
}

void PS2Runtime::excludeAsyncCallbackStackRange(uint32_t base, uint32_t end)
{
    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    const uint32_t oldTop = m_asyncCallbackStackTop;
    const uint32_t floor = m_asyncCallbackStackFloor;

    if (end <= floor || base >= m_asyncCallbackStackTop)
    {
        std::cerr << "[async-stack-exclude] event=no_overlap"
                  << " range_base=0x" << std::hex << base
                  << " range_end=0x" << end
                  << " floor=0x" << floor
                  << " old_top=0x" << oldTop
                  << " new_top=0x" << m_asyncCallbackStackTop << std::dec
                  << std::endl;
        return;
    }
    if (base < floor)
    {
        std::cerr << "[runtime] stack range 0x" << std::hex << base << "-0x" << end
                  << " covers the async callback stack area starting at 0x" << floor
                  << std::dec << "; callbacks may corrupt it" << std::endl;

        std::cerr << "[async-stack-exclude] event=warning_crosses_floor"
                  << " range_base=0x" << std::hex << base
                  << " range_end=0x" << end
                  << " floor=0x" << floor
                  << " old_top=0x" << oldTop
                  << " new_top=0x" << m_asyncCallbackStackTop << std::dec
                  << std::endl;
    }

    m_asyncCallbackStackTop = base & ~(kGuestHeapDefaultAlignment - 1u);

    std::cerr << "[async-stack-exclude] event=applied"
              << " range_base=0x" << std::hex << base
              << " range_end=0x" << end
              << " floor=0x" << floor
              << " old_top=0x" << oldTop
              << " new_top=0x" << m_asyncCallbackStackTop
              << " remaining=0x"
              << (m_asyncCallbackStackTop > floor ? m_asyncCallbackStackTop - floor : 0u)
              << std::dec << std::endl;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    // The shortcuts below write to the GS at once, ahead of what the VU1 worker still has queued.
    const bool shortcuts = !ps2mtvu::eager();
    if (shortcuts && m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (shortcuts && m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

// MOK_ORACLE=<script>: run recompiled guest functions against a RAM image (for example one dumped
// from PCSX2 with audits/pine_dump_ram.py) instead of booting the game, then exit. Script lines:
//   ram <file>                      load a 32 MB EE RAM image
//   w <addr> <hexword>...           write 32-bit words
//   f <addr> <float>...             write floats
//   call <func> <a0> [a1 a2 a3]     call a guest function (hex), print v0 and f0
//   dump <addr> <nwords>            print words (hex and float)
// Combine with MOK_TRACE_RET / MOK_TRACE_FUNCS to see the calls made inside.
// Start skips every movie. MovieManager::play (0x2c7490) already ends a movie when Start
// (or another skip button) is pressed, but for story movies played with mode 2 it only allows that
// once the movie has been seen (MovieManager::movieSeen, 0x2c8080, called from 0x2c78c0). This
// answers "seen" to that one call site, so every movie can be skipped; other callers (the
// extras menu) still get the real answer. PS2X_MOVIE_SKIP_ALL=0 restores the original rule.
static PS2Runtime::RecompiledFunction g_mokMovieSeenOriginal = nullptr;
static void mokMovieSeenForSkip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (GPR_U32(ctx, 31) == 0x2c78c8u)
    {
        std::fprintf(stderr, "[movie] start t=%lld ms (Start can skip it)\n",
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()).count()));
        SET_GPR_U32(ctx, 2, 1u);
        ctx->pc = GPR_U32(ctx, 31);
        return;
    }
    g_mokMovieSeenOriginal(rdram, ctx, runtime);
}
// MovieManager::restoreTextures (0x2c7ec8) runs once when MovieManager::play finishes a movie.
static PS2Runtime::RecompiledFunction g_mokMovieEndOriginal = nullptr;
// Test runs only, PS2X_TEST_SKIP_INTROS=1: when a movie began (steady clock, ms), 0 = none runs, -1 = the title menu
// was reached: no more taps in this run.
// scePadRead then taps Start as a player would. Nothing of this is installed otherwise.
std::atomic<int64_t> g_mokIntroStartedMs{0};
static PS2Runtime::RecompiledFunction g_mokMoviePlayOriginal = nullptr;
static int64_t mokNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void mokMoviePlayForTests(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (g_mokIntroStartedMs.load() >= 0)
        g_mokIntroStartedMs.store(mokNowMs());
    g_mokMoviePlayOriginal(rdram, ctx, runtime);
}
static void mokMovieEndLog(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    std::fprintf(stderr, "[movie] end t=%lld ms\n",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch()).count()));
    if (g_mokIntroStartedMs.load() > 0)
        g_mokIntroStartedMs.store(0);
    g_mokMovieEndOriginal(rdram, ctx, runtime);
}
// The retail game still draws its debug console every frame (sysStatus::Draw -> sysConsole::Draw -> sceDevConsDrawS,
// 0x368848): 75 x 26 spaces, in pieces of four characters. Each piece resets a packet, looks up four empty glyphs,
// ends the packet, waits for the GS and sends a DMA chain without a single byte: nothing is drawn, for some 5400
// calls a frame, a third of all calls the game makes. This runs the first two and the last two pieces as they are
// and, for those between, only what can be noticed from outside: every checkpoint with its cycles and pc, the wait
// and the empty transfer. If a checkpoint asks for control back, the piece is run by the game's own code up to it
// (g_eeCheckpointReplay). Used only where every character is a space with an empty glyph; any text is drawn by the
// original. PS2X_CONSOLE_SKIP=0 turns it off.
extern uint32_t g_eeCheckpointReplay; // EeScheduler.cpp
extern uint32_t g_eeSliceEntry;       // EeScheduler.cpp
static PS2Runtime::RecompiledFunction g_mokGifPkResetOriginal = nullptr;
static PS2Runtime::RecompiledFunction g_mokConsoleSyncPath = nullptr;
static PS2Runtime::RecompiledFunction g_mokConsoleDmaSend = nullptr;

static void mokSkipBlankConsole(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    constexpr uint32_t kPiece = 4u, kFirstSkipped = 2u; // pieces 0 and 1 fill the two packet buffers
    constexpr uint32_t kFont = 0x42E4B8u, kSpace = 0x20u;
    const uint32_t sp = GPR_U32(ctx, 29), width = GPR_U32(ctx, 22);
    const uint32_t atLine = GPR_U32(ctx, 20), atColumn = GPR_U32(ctx, 19);
    const uint32_t cells = GPR_U32(ctx, 21) - (atLine * width + atColumn) * 2u;
    const auto ram32 = [rdram](uint32_t address) {
        uint32_t v;
        std::memcpy(&v, rdram + address, 4u);
        return v;
    };
    const auto setRam32 = [rdram](uint32_t address, uint32_t v) { std::memcpy(rdram + address, &v, 4u); };
    const auto inRam = [](uint32_t address, uint32_t bytes) {
        return address >= 0x100000u && address < PS2_RAM_SIZE && bytes <= PS2_RAM_SIZE - address;
    };
    const auto pass = [&]() { g_mokGifPkResetOriginal(rdram, ctx, runtime); };

    // Called by the scheduler itself, after an interrupt right at this call: it has to get control back at the
    // return address, where it counts cycles once more.
    if (g_eeSliceEntry == 0x369C58u)
    {
        g_eeSliceEntry = 0u;
        return pass();
    }
    // The third piece of the first line, or the start of another one when an interrupt has cut the last run short.
    // Nothing else that resets a packet.
    if (GPR_U32(ctx, 31) != 0x36891Cu || (atLine == 0u ? atColumn != kFirstSkipped * kPiece : atColumn != 0u) ||
        g_eeCheckpointReplay != 0u || width <= kFirstSkipped * kPiece || width > 256u || (sp & 15u) != 0u || !inRam(sp, 0xE0u))
        return pass();
    const uint32_t height = ram32(sp + 0x28u), console = ram32(sp + 0x20u);
    if (height == 0u || height > 256u || (cells & 1u) != 0u || !inRam(cells, width * height * 2u) || !inRam(console, 0x40u))
        return pass();
    if (ram32(kFont + kSpace * 8u) != 0u || ram32(kFont + kSpace * 8u + 4u) != 0u)
        return pass();
    uint32_t other = 0u;
    for (uint32_t i = 0u; i < width * height; ++i)
        other |= rdram[cells + i * 2u] ^ kSpace;
    const uint32_t perLine = (width + kPiece - 1u) / kPiece, pieces = perLine * height;
    uint32_t piece = atLine * perLine + atColumn / kPiece;
    if (other != 0u || atLine >= height || piece + 2u >= pieces)
        return pass();

    // What the multiplication for a line's height leaves behind.
    const auto glyphRow = [&](uint32_t line) {
        const int64_t product = static_cast<int64_t>(static_cast<int32_t>(line)) * static_cast<int32_t>(ram32(console + 0x24u));
        ctx->lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(product)));
        ctx->hi = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(product >> 32)));
        SET_GPR_S32(ctx, 10, static_cast<int32_t>(product));
    };
    // The registers and the one stack word that differ between pieces, as they are when a piece resets its packet.
    const auto enter = [&](uint32_t at) {
        const uint32_t line = at / perLine, column = (at % perLine) * kPiece, buffer = at & 1u;
        const bool last = width - column < 5u;
        SET_GPR_S32(ctx, 2, last ? 1 : 0);
        SET_GPR_S32(ctx, 3, 4);
        SET_GPR_S32(ctx, 4, static_cast<int32_t>(sp + buffer * 16u));
        if (last)
            SET_GPR_S32(ctx, 16, static_cast<int32_t>(width - column));
        else
            ctx->r[16] = ctx->r[3]; // the game's movz copies the whole register
        SET_GPR_S32(ctx, 17, static_cast<int32_t>(sp + buffer * 16u));
        SET_GPR_S32(ctx, 18, static_cast<int32_t>(buffer * 16u));
        SET_GPR_S32(ctx, 19, static_cast<int32_t>(column));
        SET_GPR_S32(ctx, 20, static_cast<int32_t>(line));
        SET_GPR_S32(ctx, 21, static_cast<int32_t>(cells + (line * width + column) * 2u));
        SET_GPR_S32(ctx, 23, static_cast<int32_t>(line + 1u));
        SET_GPR_U32(ctx, 31, 0x36891Cu);
        setRam32(sp + 0x2Cu, buffer);
        ctx->pc = 0x369C58u;
    };
    // A checkpoint as the game's code makes it. On true the game's code repeats this piece up to here.
    uint32_t count = 0u;
    const auto due = [&](uint32_t pc, uint32_t cycles) {
        ctx->pc = pc;
        ++count;
        return runtime->eeCheckpointDue(cycles);
    };
    constexpr uint32_t kCall = EeScheduler::kGuestDispatchCycles, kLoop = EeScheduler::kGeneratedCheckpointCycles;

    for (; piece + 2u < pieces; ++piece)
    {
        const uint32_t line = piece / perLine, column = (piece % perLine) * kPiece, buffer = piece & 1u;
        const uint32_t characters = std::min(width - column, kPiece);
        count = 0u;
        bool stop = due(0x3695B8u, kCall) || due(0x369CC0u, kCall);
        for (uint32_t i = 0u; !stop && i < characters; ++i)
            stop = (i != 0u && due(0x369660u, kLoop)) || due(0x369430u, kCall);
        stop = stop || due(0x369D38u, kCall) || due(0x369C68u, kCall) || due(0x366128u, kCall);
        if (!stop)
        {
            SET_GPR_U32(ctx, 4, 0u);
            SET_GPR_U32(ctx, 5, 0u);
            SET_GPR_U32(ctx, 31, 0x368970u);
            g_mokConsoleSyncPath(rdram, ctx, runtime);
            stop = due(0x3678F8u, kCall);
        }
        if (stop)
        {
            g_eeCheckpointReplay = count;
            --g_eeCheckpointYields; // counted again when the game's code gets there
            break;
        }
        const uint32_t tag = ram32(sp + buffer * 16u + 4u);
        SET_GPR_S32(ctx, 3, static_cast<int32_t>(0x80000000u));
        SET_GPR_U32(ctx, 4, ram32(sp + 0x24u));
        SET_GPR_S32(ctx, 5, static_cast<int32_t>((tag & 0x3FFFu) | 0x80000000u));
        SET_GPR_U32(ctx, 6, 0u);
        SET_GPR_U32(ctx, 7, 0u);
        SET_GPR_U32(ctx, 31, 0x36898Cu);
        g_mokConsoleDmaSend(rdram, ctx, runtime);
        // The transfer is out: from here on a stop leaves for good, with the registers the game's code has there.
        const uint32_t next = column + characters;
        const bool lineEnds = next >= width;
        SET_GPR_S32(ctx, 2, 1);
        SET_GPR_S32(ctx, 16, static_cast<int32_t>(characters * 2u));
        SET_GPR_S32(ctx, 18, static_cast<int32_t>(sp + buffer * 16u + 4u));
        SET_GPR_S32(ctx, 19, static_cast<int32_t>(next));
        SET_GPR_S32(ctx, 21, static_cast<int32_t>(cells + (line * width + next) * 2u));
        setRam32(sp + 0x2Cu, buffer ^ 1u);
        glyphRow(line);
        if (lineEnds)
        {
            SET_GPR_S32(ctx, 3, static_cast<int32_t>(height));
            SET_GPR_U32(ctx, 4, 0u);
            SET_GPR_S32(ctx, 20, static_cast<int32_t>(line + 1u));
        }
        if (due(lineEnds ? 0x3688D8u : 0x3688F8u, kLoop))
            return; // dispatchGuestBranch sees the checkpoint and unwinds
        enter(piece + 1u);
        if (due(0x369C58u, kCall))
            return;
    }
    enter(piece);
    pass();
}

static void mokInstallConsoleSkip(PS2Runtime *rt)
{
    const char *v = std::getenv("PS2X_CONSOLE_SKIP");
    // The calls this relies on, as they are in the retail game (SCUS_971.40).
    static constexpr uint32_t kCode[][2] = {
        {0x368914u, 0x0C0DA716u}, {0x368940u, 0x0C0DA56Eu}, {0x368968u, 0x0C0D984Au}, {0x368984u, 0x0C0D9E3Eu}, {0x3696B0u, 0x0C0DA50Cu}};
    if ((v && v[0] == '0') || g_dispatchTraces)
        return;
    for (const auto &[address, code] : kCode)
        if (rt->memory().read32(address) != code)
            return;
    for (const uint32_t address : {0x369C58u, 0x366128u, 0x3678F8u})
        if (!rt->hasFunction(address))
            return;
    g_mokGifPkResetOriginal = rt->lookupFunction(0x369C58u);
    g_mokConsoleSyncPath = rt->lookupFunction(0x366128u);
    g_mokConsoleDmaSend = rt->lookupFunction(0x3678F8u);
    rt->registerFunction(0x369C58u, &mokSkipBlankConsole);
}

static void mokInstallMovieSkipAll(PS2Runtime *rt)
{
    const char *test = std::getenv("PS2X_TEST_SKIP_INTROS");
    if (test && test[0] == '1' && rt->hasFunction(0x2c7490u) && rt->hasFunction(0x2c7ec8u)) // MovieManager::play
    {
        g_mokMoviePlayOriginal = rt->lookupFunction(0x2c7490u);
        if (g_mokMoviePlayOriginal && rt->registerFunction(0x2c7490u, &mokMoviePlayForTests))
            std::fprintf(stderr, "[movie] test run: Start is tapped during the intro movies\n");
    }
    if (rt->hasFunction(0x2c7ec8u))
    {
        g_mokMovieEndOriginal = rt->lookupFunction(0x2c7ec8u);
        if (g_mokMovieEndOriginal)
            rt->registerFunction(0x2c7ec8u, &mokMovieEndLog);
    }
    const char *v = std::getenv("PS2X_MOVIE_SKIP_ALL");
    if ((v && v[0] == '0') || !rt->hasFunction(0x2c8080u))
        return;
    g_mokMovieSeenOriginal = rt->lookupFunction(0x2c8080u);
    if (g_mokMovieSeenOriginal && rt->registerFunction(0x2c8080u, &mokMovieSeenForSkip))
        std::fprintf(stderr, "[movie] Start skips every movie (PS2X_MOVIE_SKIP_ALL=0 to disable)\n");
}

static bool mokRunOracleScript(PS2Runtime *rt)
{
    const char *path = std::getenv("MOK_ORACLE");
    if (!path || !path[0])
        return false;
    std::ifstream in(path);
    if (!in)
    {
        std::fprintf(stderr, "[oracle] cannot open %s\n", path);
        return true;
    }
    uint8_t *rdram = rt->memory().getRDRAM();
    auto setReg = [&](R5900Context &c, int r, uint32_t v) {
        c.r[r] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(v)));
    };
    std::string line;
    while (std::getline(in, line))
    {
        std::istringstream ss(line);
        std::string op;
        if (!(ss >> op) || op[0] == '#')
            continue;
        if (op == "ram")
        {
            std::string file;
            ss >> file;
            std::ifstream rf(file, std::ios::binary);
            rf.read(reinterpret_cast<char *>(rdram), PS2_RAM_SIZE);
            std::fprintf(stderr, "[oracle] loaded %lld bytes from %s\n", static_cast<long long>(rf.gcount()), file.c_str());
        }
        else if (op == "w" || op == "f")
        {
            std::string tok;
            ss >> tok;
            uint32_t addr = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16));
            while (ss >> tok)
            {
                uint32_t v;
                if (op == "w")
                    v = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16));
                else
                {
                    const float f = std::strtof(tok.c_str(), nullptr);
                    std::memcpy(&v, &f, 4);
                }
                std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, 4);
                addr += 4;
            }
        }
        else if (op == "call")
        {
            std::string tok;
            ss >> tok;
            const uint32_t fn = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16));
            // VIF0 MSCAL runs VU0 programs against the scheduler's current context, so the call has
            // to run in that context itself (a copy would never see the VU0 results).
            R5900Context *cur = rt->eeScheduler().currentContext();
            R5900Context &c = cur ? *cur : rt->cpu();
            for (int r = 1; r < 32; ++r)
                c.r[r] = _mm_setzero_si128();
            for (int i = 0; i < 4 && (ss >> tok); ++i)
                setReg(c, 4 + i, static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16)));
            setReg(c, 28, 0x439B70u);
            setReg(c, 29, 0x01FFE000u);
            setReg(c, 31, 0u);
            c.pc = fn;
            if (!rt->hasFunction(fn))
            {
                std::fprintf(stderr, "[oracle] no function at 0x%x\n", fn);
                continue;
            }
            rt->lookupFunction(fn)(rdram, &c, rt);
            std::fprintf(stderr, "[oracle] call 0x%x -> v0=0x%x f0=%g pc=0x%x\n", fn,
                         static_cast<uint32_t>(_mm_cvtsi128_si32(c.r[2])), c.f[0], c.pc);
        }
        else if (op == "dump")
        {
            std::string tok;
            ss >> tok;
            const uint32_t addr = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16));
            ss >> tok;
            const uint32_t n = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 0));
            std::string out;
            char buf[48];
            for (uint32_t i = 0; i < n; ++i)
            {
                uint32_t v;
                std::memcpy(&v, rdram + ((addr + 4 * i) & PS2_RAM_MASK), 4);
                float f;
                std::memcpy(&f, &v, 4);
                std::snprintf(buf, sizeof(buf), " %08x(%g)", v, f);
                out += buf;
            }
            std::fprintf(stderr, "[oracle] dump 0x%x:%s\n", addr, out.c_str());
        }
    }
    return true;
}

namespace mokpc
{
    void crashSettings(char *out, size_t size); // mok_pc_settings.cpp
}

// For crash reports (mok_crash_report.h). They run while the program is broken: plain reads, no locks, no memory taken.
namespace
{
    struct CrashView
    {
        const uint8_t *rdram;
        const std::atomic<uint32_t> *pc, *ra, *sp;
    };
    uint32_t crashRead32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        if (rdram && address <= PS2_RAM_SIZE - 4u)
            std::memcpy(&v, rdram + address, 4u);
        return v;
    }
    void crashDescribe(void *user, char *out, size_t size)
    {
        const CrashView &v = *static_cast<const CrashView *>(user);
        const uint32_t level = crashRead32(v.rdram, 0x436C44u); // gp - 0x2F2C: the level's settings, +0x7C its number
        char levelText[32] = "none";
        if (level)
            std::snprintf(levelText, sizeof(levelText), "%u", crashRead32(v.rdram, level + 0x7Cu));
        int n = std::snprintf(out, size, "Renderer: %s, window %dx%d, drawing %dx%d%s\nGame: level %s, pictures shown %llu\n"
                                         "Game program: pc 0x%08X, ra 0x%08X, sp 0x%08X\n",
                              mokvkgame::active() ? "Vulkan" : mokvkgame::requested() ? "Vulkan (starting)" : "OpenGL", GetScreenWidth(),
                              GetScreenHeight(), GetRenderWidth(), GetRenderHeight(), IsWindowFocused() ? "" : ", in the background", levelText,
                              static_cast<unsigned long long>(mokpc::fpsFlipCount()), v.pc->load(std::memory_order_relaxed),
                              v.ra->load(std::memory_order_relaxed), v.sp->load(std::memory_order_relaxed));
        if (n > 0 && static_cast<size_t>(n) < size)
            mokpc::crashSettings(out + n, size - static_cast<size_t>(n));
    }
    uint32_t crashGuestAddress(void *, uintptr_t function)
    {
        for (uint32_t slot = 0u; slot < g_ps2RecompiledFunctionTableSlotCount; ++slot)
            if (reinterpret_cast<uintptr_t>(g_ps2RecompiledFunctionTable[slot]) == function)
                return g_ps2RecompiledFunctionTableBase + slot * 4u;
        return 0u;
    }
}

void PS2Runtime::run()
{
    if (mokRunOracleScript(this))
        return;
    static CrashView s_crashView;
    s_crashView = {m_memory.getRDRAM(), &m_debugPc, &m_debugRa, &m_debugSp};
    {
        mokcrash::Probe probe;
        probe.user = &s_crashView;
        probe.gameProgress = [](void *) -> uint64_t { return mokpc::fpsFlipCount(); };
        probe.describe = &crashDescribe;
        probe.guestAddress = &crashGuestAddress;
        mokcrash::setProbe(probe);
    }
    mokInstallMovieSkipAll(this);
    mokpc::install(this);
    mokInstallConsoleSkip(this);
    // VIF1 and VU1 on their own thread, eagerly (ps2_mtvu.h): the levels need it for 60 fps. Not worth it without
    // a core each for the game, VU1 and GS threads and the window. PS2X_MTVU, when set, wins.
    if (std::thread::hardware_concurrency() >= 4u)
        ps2mtvu::enableByDefault();
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    SetTextureWrap(frameTex, TEXTURE_WRAP_CLAMP);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    // Rasterize on a GS thread so the EE keeps running while primitives are drawn; PS2X_GS_ASYNC=0 keeps
    // drawing on the game thread.
    {
        const char *asyncSetting = std::getenv("PS2X_GS_ASYNC");
        if (!asyncSetting || asyncSetting[0] != '0')
        {
            gsvk::setPreferred(mokvkgame::requested()); // one API end to end; PS2X_GS_RASTER=d3d11|vulkan overrides it
            auto backend = std::make_unique<GSCpuBackend>();
            backend->SetGpuDefault(true);
            backend->SetAsync(true);
            backend->SetDisplayRegisters(&m_memory.gs());
            m_gs.setRasterBackend(std::move(backend));
        }
    }

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            if (isStopRequested()) // the window was closed before this thread got here: reset() has cleared it
                m_eeScheduler->requestStop();
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
            if (!isStopRequested())
                mokcrash::caughtException("the game", e.what());
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
            if (!isStopRequested())
                mokcrash::caughtException("the game", "unknown exception");
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        mokcrash::beat(mokcrash::kWindow);
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);
            }
        });

        // MOK_STALL_DUMP: opt-in one-shot EE kernel snapshot at/after a host tick,
        // to characterise a guest-side idle/stall. Unset or 0 = no effect.
        static const long s_mokStallTick = []() -> long
        {
            const char *v = std::getenv("MOK_STALL_DUMP");
            return v ? std::atol(v) : 0L;
        }();
        static int s_mokStallDumps = 0;
        if (s_mokStallTick > 0 && s_mokStallDumps < 16 &&
            static_cast<long>(tick) >= s_mokStallTick && (tick % 150u) == 0u)
        {
            ++s_mokStallDumps;
            const auto eeSnapshot = m_eeScheduler->snapshot();
            static const char *kStatusNames[] = {"RUN", "READY", "WAIT", "WAITSUSP", "SUSP", "DORMANT"};
            static const char *kWaitNames[] = {"none", "sleep", "sema", "evflag", "vsync", "external", "mpeg"};
            std::fprintf(stderr,
                         "[stall:dump] tick=%llu running=%d threads=%zu semas=%zu evflags=%zu eeCycle=%llu nextEvent=%llu\n",
                         static_cast<unsigned long long>(tick),
                         eeSnapshot.runningThreadId,
                         eeSnapshot.threads.size(),
                         eeSnapshot.semaphores.size(),
                         eeSnapshot.eventFlags.size(),
                         static_cast<unsigned long long>(eeSnapshot.eeCycle),
                         static_cast<unsigned long long>(eeSnapshot.nextEventCycle));
            {
                // Does the guest touch the low 1MB (EE kernel area on real hardware)? If it
                // stays zero, the runtime can park helper pools there.
                uint8_t *lowRdram = m_memory.getRDRAM();
                if (lowRdram)
                {
                    for (uint32_t seg = 0u; seg < 0x00100000u; seg += 0x00010000u)
                    {
                        size_t nonzero = 0u;
                        for (uint32_t i = 0u; i < 0x00010000u; ++i)
                        {
                            if (lowRdram[seg + i] != 0u)
                            {
                                ++nonzero;
                            }
                        }
                        std::fprintf(stderr, "[stall:lowmem] seg=0x%06x nonzero=%zu\n", seg, nonzero);
                    }
                }
            }
            for (const auto &t : eeSnapshot.threads)
            {
                const int si = static_cast<int>(t.status);
                const int wi = static_cast<int>(t.waitReason);
                std::fprintf(stderr,
                             "[stall:thread] id=%d status=%s wait=%s waitId=%d pc=0x%08x ra=0x%08x sp=0x%08x entry=0x%08x stack=0x%08x gp=0x%08x prio=%d/%d suspend=%d wake=%u depth=%u\n",
                             t.id,
                             (si >= 0 && si < 6) ? kStatusNames[si] : "?",
                             (wi >= 0 && wi < 7) ? kWaitNames[wi] : "?",
                             t.waitId,
                             t.pc, t.ra, t.sp, t.entry, t.stack, t.gp,
                             t.currentPriority, t.initialPriority,
                             t.suspendCount, t.wakeupCount, t.invocationDepth);
            }
            uint32_t displayEnv = 0xFFFFFFFFu;
            uint32_t displayVblanks = 0xFFFFFFFFu;
            for (const auto &t : eeSnapshot.threads)
            {
                if (t.id != eeSnapshot.runningThreadId || t.gp < 0x2004u)
                    continue;
                displayEnv = m_memory.read32(t.gp - 0x2004u);
                if (displayEnv <= PS2_RAM_SIZE - 0x5A8u)
                    displayVblanks = m_memory.read32(displayEnv + 0x5A4u);
                break;
            }
            std::fprintf(stderr,
                         "[stall:vsync] tick=%llu displayEnv=0x%08x displayVblanks=0x%08x\n",
                         static_cast<unsigned long long>(m_eeScheduler->currentVSyncTick()),
                         displayEnv,
                         displayVblanks);
            for (const auto &s : eeSnapshot.semaphores)
            {
                std::fprintf(stderr, "[stall:sema] id=%d count=%d max=%d waiters=%u\n",
                             s.id, s.count, s.maxCount, s.waiters);
            }
            {
                // Scan the running thread's stack for values that look like EE text pointers, so
                // the returning call chain can be reconstructed offline from the generated table.
                for (const auto &t : eeSnapshot.threads)
                {
                    if (t.id != eeSnapshot.runningThreadId)
                        continue;
                    if (t.sp < 0x100u || t.sp >= PS2_RAM_SIZE)
                        break;
                    const uint32_t limit = std::min<uint32_t>(PS2_RAM_SIZE - t.sp, 0x00010000u);
                    for (uint32_t off = 0u; off + 4u <= limit; off += 4u)
                    {
                        const uint32_t value = m_memory.read32(t.sp + off);
                        if (value >= 0x00100000u && value < 0x00400000u)
                        {
                            std::fprintf(stderr, "[stall:stack] sp+0x%04x = 0x%08x\n", off, value);
                        }
                    }
                    break;
                }
            }
            for (const auto &e : eeSnapshot.eventFlags)
            {
                std::fprintf(stderr, "[stall:evflag] id=%d bits=0x%08x init=0x%08x attr=0x%08x waiters=%u\n",
                             e.id, e.bits, e.initBits, e.attr, e.waiters);
            }
            // Read-only IOP service / metric snapshot.
            if (m_iopSubsystem)
            {
                const ps2x::iop::DebugSnapshot iop = iopDebugSnapshot();
                std::fprintf(stderr,
                             "[stall:iop] emuCycles=%llu emuInstr=%llu modules=%u threads=%u rpcServers=%u services=%zu diag=%zu\n",
                             static_cast<unsigned long long>(iop.emulatorCycles),
                             static_cast<unsigned long long>(iop.emulatorInstructions),
                             iop.emulatorLoadedModules,
                             iop.emulatorThreads,
                             iop.emulatorRpcServers,
                             iop.services.size(),
                             iop.diagnostics.size());
                for (const auto &svc : iop.services)
                {
                    std::fprintf(stderr, "[stall:iop-svc] name=%s active=%d sids=", svc.name.c_str(), svc.active ? 1 : 0);
                    for (uint32_t sid : svc.sids)
                        std::fprintf(stderr, "0x%x,", sid);
                    std::fprintf(stderr, "\n");
                    for (const auto &metric : svc.metrics)
                        std::fprintf(stderr, "[stall:iop-metric] svc=%s name=%s value=%llu hex=%d\n",
                                     svc.name.c_str(), metric.name.c_str(),
                                     static_cast<unsigned long long>(metric.value),
                                     metric.hexadecimal ? 1 : 0);
                }
                for (const auto &diag : iop.diagnostics)
                    std::fprintf(stderr, "[stall:iop-diag] %s\n", diag.c_str());
            }
            else
            {
                std::fprintf(stderr, "[stall:iop] subsystem=null\n");
            }
            // Read-only CD streaming state.
            {
                const ps2_stubs::CdDebugSnapshot cd = ps2_stubs::getCdDebugSnapshot();
                std::fprintf(stderr,
                             "[stall:cd] init=%d err=%d mode=0x%x streamLbn=%u streamEnd=%u nextPseudo=%u imgSize=%llu imgValid=%d files=%zu leafCount=%zu leafBuilt=%d\n",
                             cd.initialized ? 1 : 0, cd.lastError, cd.mode,
                             cd.streamingLbn, cd.streamingEndLbn, cd.nextPseudoLbn,
                             static_cast<unsigned long long>(cd.imageSizeBytes),
                             cd.imageSizeValid ? 1 : 0,
                             cd.files.size(), cd.leafIndexCount, cd.leafIndexBuilt ? 1 : 0);
            }
            // Read-only 989snd shared-state words (bank status + command/return globals).
            std::fprintf(stderr,
                         "[stall:snd] bankStatus=0x%08x send0=0x%08x send1=0x%08x retbuf=0x%08x retcnt=0x%08x batch=0x%08x pending=0x%08x cb=0x%08x cbArg=0x%08x cb2=0x%08x cb2Arg=0x%08x\n",
                         m_memory.read32(0x3ECBC0u), m_memory.read32(0x3ECC00u), m_memory.read32(0x3ECC04u),
                         m_memory.read32(0x3E9480u), m_memory.read32(0x3E9484u), m_memory.read32(0x3E94B8u),
                         m_memory.read32(0x3E94C0u), m_memory.read32(0x3E94C8u), m_memory.read32(0x3E94D0u),
                         m_memory.read32(0x3E94D8u), m_memory.read32(0x3E94E0u));
            // Read-only recent SIF RPC traffic (oldest first).
            ps2_syscalls::DumpSifRpcHistory(16);
            std::fflush(stderr);
        }
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        UploadFrame(frameTex, this, presentWidth, presentHeight);
        mokpc::memLogStart(); // once, and only with PS2X_PC_DEBUG=1

        mokpc::presenterApply(frameTex);
        // F9 with PS2X_GS_RECORD_KEY=<prefix>: record the next second of drawing, to replay a glitch exactly.
        {
            static const bool s_recordKey = std::getenv("PS2X_GS_RECORD_KEY") != nullptr;
            if (s_recordKey && IsKeyPressed(KEY_F9))
            {
                std::fprintf(stderr, "[gs-record] F9 pressed\n");
                gsRequestRecording();
            }
        }
        // renderer=vulkan: the Vulkan presenter draws the window. If it fails it has shut itself down, and OpenGL
        // draws from the next pass on, starting with the frame Vulkan could not show.
        if (mokvkgame::update() && s_nativePixels)
        {
            if (!mokvkgame::frame(s_nativePixels, FB_WIDTH, FB_HEIGHT, presentWidth, presentHeight, s_nativeBlank,
                                  m_eeScheduler->currentVSyncTick()))
                UpdateTexture(frameTex, s_nativePixels);
            if (WindowShouldClose() || mokpc::quitNow())
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }
            continue;
        }
        BeginDrawing();
        mokpc::hdrFrameBegin(); // HDR on: draw into an SDR composite that hdrFrameEnd maps to HDR
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        // The real drawable size (in fullscreen it can differ from the size that was asked for).
        const float screenWidth = static_cast<float>(GetRenderWidth());
        const float screenHeight = static_cast<float>(GetRenderHeight());
        // The PS2 shows its picture at 4:3 whatever its pixel size; 16:9 when widescreen is on.
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect = mokpc::presentRect(screenWidth, screenHeight);
        mokpc::presenterInput(dstRect);
        // Graphics page: higher internal resolution / supersampling, AA, sharpening, upscaling.
        unsigned hiGl = 0u;
        int hiW = 0, hiH = 0, hiTexW = 0, hiTexH = 0;
        if (mokhires::current(hiGl, hiW, hiH, hiTexW, hiTexH) && mokhires::beginDraw())
        {
            Texture2D hiTex{hiGl, hiTexW, hiTexH, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            mokpc::presentFrame(hiTex, Rectangle{0.0f, 0.0f, static_cast<float>(hiW), static_cast<float>(hiH)}, dstRect);
            rlDrawRenderBatchActive(); // every read of the shared texture is issued before it is unlocked
            mokhires::endDraw();
        }
        else if (s_hiShow && s_hiTex.id != 0)
            mokpc::presentFrame(s_hiTex, Rectangle{0.0f, 0.0f, static_cast<float>(s_hiW), static_cast<float>(s_hiH)}, dstRect);
        else
            mokpc::presentFrame(frameTex, srcRect, dstRect);
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        // The FPS counter goes over the finished picture, after the window capture below (Vulkan: mokvkgame::frame).
        const uint64_t fpsTick = m_eeScheduler->currentVSyncTick();
        if (mokpc::fpsInShots())
            mokpc::fpsDrawGl(dstRect, screenWidth, screenHeight, fpsTick);
        // PS2X_SHOT_FILE test drivers: <file>.win.req saves the whole window picture to <file>.win.png.
        {
            static const char *s_winShot = std::getenv("PS2X_SHOT_FILE");
            static uint32_t s_winPoll = 0u;
            if (s_winShot && (++s_winPoll % 15u) == 0u)
            {
                const std::string req = std::string(s_winShot) + ".win.req";
                if (std::filesystem::exists(req))
                {
                    // Draw what raylib has batched so far (the debug UI used to flush it): Begin/EndMode2D flush.
                    Camera2D flushCam{};
                    flushCam.zoom = 1.0f;
                    BeginMode2D(flushCam);
                    EndMode2D();
                    Image shot = LoadImageFromScreen();
                    ExportImage(shot, (std::string(s_winShot) + ".win.png").c_str());
                    UnloadImage(shot);
                    std::error_code ec;
                    std::filesystem::remove(req, ec);
                }
            }
        }
        if (!mokpc::fpsInShots())
            mokpc::fpsDrawGl(dstRect, screenWidth, screenHeight, fpsTick);
        {
            // PS2X_PC_DEBUG: where the window thread's frame time goes (HDR output, GL swap + pacing, rest).
            static const bool s_frameLog = [] { const char *e = std::getenv("PS2X_PC_DEBUG"); return e && e[0] == '1'; }();
            static auto s_lastEnd = std::chrono::steady_clock::now();
            static double s_hdrMs = 0.0, s_swapMs = 0.0, s_restMs = 0.0;
            static uint32_t s_frames = 0u;
            const auto t0 = std::chrono::steady_clock::now();
            mokpc::hdrFrameEnd(IsWindowState(FLAG_VSYNC_HINT) || mokpc::vsyncSetting());
            const auto t1 = std::chrono::steady_clock::now();
            EndDrawing();
            const auto t2 = std::chrono::steady_clock::now();
            if (s_frameLog)
            {
                s_restMs += std::chrono::duration<double, std::milli>(t0 - s_lastEnd).count();
                s_hdrMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
                s_swapMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
                if (++s_frames >= 300u)
                {
                    std::fprintf(stderr, "[frame] ms per frame: work %.2f, hdr output %.2f, swap+pacing %.2f (gl vsync %d)\n",
                                 s_restMs / s_frames, s_hdrMs / s_frames, s_swapMs / s_frames, IsWindowState(FLAG_VSYNC_HINT) ? 1 : 0);
                    s_restMs = s_hdrMs = s_swapMs = 0.0;
                    s_frames = 0u;
                }
            }
            s_lastEnd = t2;
        }

        if (WindowShouldClose() || mokpc::quitNow())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    mokvkgame::shutdown(); // saves the pipeline cache; its child window goes before the game window
    UnloadTexture(frameTex);
    raylib_CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
