#include "../ps2_mtvu.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ee_frame_rate.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>

// When the window last looked for a new picture (steady clock, ns); set in ps2_runtime.cpp.
std::atomic<int64_t> g_mokWindowLatchNs{0};
std::atomic<int64_t> g_mokWindowLeadNs{5'000'000}; // vblank to latch; mok_high_fps.cpp raises it when it needs longer
std::atomic<int64_t> g_mokWindowJitterNs{3'000'000}; // how unevenly the window may look and still be followed
#endif

// PS2X_PERF_LOG diagnostics: every guest slice starts here, so this is the only place that can
// measure total time inside generated code without double counting nested calls. Declared as
// free functions so ps2_runtime.cpp can read it without touching a widely included header.
static std::atomic<uint64_t> g_statGuestSliceTicks{0u};
static std::atomic<uint64_t> g_statGuestSliceCalls{0u};

uint64_t eeGuestSliceTicks() noexcept { return g_statGuestSliceTicks.load(std::memory_order_relaxed); }
uint64_t eeGuestSliceCalls() noexcept { return g_statGuestSliceCalls.load(std::memory_order_relaxed); }

// PS2X_SELF_PROF hooks (ps2_runtime.cpp). Declared here so this widely built translation unit
// needs no header change; both calls are no-ops unless the env var is set.
void mokProfSliceEnter(uint32_t pc) noexcept;
void mokProfSliceExit() noexcept;
void ps2xHostSamplerRegisterEeThread() noexcept; // Kernel/HostSampler.cpp (PS2X_HOST_SAMPLE)
void ps2xHostTuneHotThread() noexcept;          // Kernel/HostSampler.cpp (PS2X_THREAD_PRIORITY)

namespace
{
    struct MokSliceScope
    {
        uint64_t start;
        explicit MokSliceScope(uint32_t pc) : start(__rdtsc())
        {
            static thread_local bool s_samplerRegistered = false;
            if (!s_samplerRegistered)
            {
                s_samplerRegistered = true;
                ps2xHostSamplerRegisterEeThread();
                ps2xHostTuneHotThread();
            }
            mokProfSliceEnter(pc);
        }
        ~MokSliceScope()
        {
            g_statGuestSliceTicks.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
            g_statGuestSliceCalls.fetch_add(1u, std::memory_order_relaxed);
            mokProfSliceExit();
        }
    };
}

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankPeriodCycles = microsecondsToEeCycles(16667u);

    // ---- Frame rate unlock (ee_frame_rate.h) ----
    // Executed guest cycles are counted at g_cycleScale/256 (256 = a PS2's EE clock).
    std::atomic<int> g_fpsTarget{30};
    std::atomic<uint32_t> g_cycleScale{256u};
    uint32_t g_cycleRemainder = 0u; // EE thread only
    constexpr uint32_t kScale60 = 96u; // 267 % EE clock: frames costing up to ~2.6 vblanks fit in one
    float g_lateEmaMs = 0.0f;           // EE thread only: how late vblanks are on the host clock

    inline uint32_t scaleExecutedCycles(uint32_t cycles)
    {
        const uint32_t s = g_cycleScale.load(std::memory_order_relaxed);
        if (s >= 256u)
            return cycles;
        const uint64_t t = static_cast<uint64_t>(cycles) * s + g_cycleRemainder;
        g_cycleRemainder = static_cast<uint32_t>(t & 255u);
        return static_cast<uint32_t>(t >> 8);
    }

    // Called once per vblank with how late it was delivered on the host clock.
    void governFrameRate(double lateMs)
    {
        const int target = g_fpsTarget.load(std::memory_order_relaxed);
        uint32_t s = g_cycleScale.load(std::memory_order_relaxed);
        g_lateEmaMs += (static_cast<float>(lateMs) - g_lateEmaMs) * 0.1f;
        // Speeds up while vblanks arrive on time and backs off when they run late. The clock that made
        // them late becomes a limit for a while (with a margin), so it settles below it instead of
        // swinging between 100 % and the full speed-up (which showed as stutter and slowed audio).
        static uint32_t minSafe = kScale60; // smallest scale (fastest clock) allowed now
        static uint32_t hold = 0u;          // vblanks before the limit starts relaxing
        static uint32_t relax = 0u;
        static bool wasLate = false;
        uint32_t next = s;
        if (target < 60)
        {
            next = 256u;
            minSafe = kScale60;
            hold = 0u;
            wasLate = false;
        }
        else if (g_lateEmaMs > 6.0f) // below kHostLate: vblanks may come a few ms late without harm
        {
            if (!wasLate)
                minSafe = std::min<uint32_t>(256u, std::max<uint32_t>(minSafe, s + 24u));
            wasLate = true;
            hold = 1200u; // 20 s
            next = std::min<uint32_t>(256u, s + 16u); // host behind real time: give the frame back its cycles
        }
        else
        {
            wasLate = false;
            if (hold > 0u)
                --hold;
            else if (minSafe > kScale60 && ++relax >= 120u)
            {
                relax = 0u;
                minSafe = std::max<uint32_t>(kScale60, minSafe - 4u); // try a little faster every 2 s
            }
            if (g_lateEmaMs < 1.0f && s > minSafe)
                next = std::max<uint32_t>(minSafe, s - 1u);
        }
        if (next != s)
        {
            g_cycleScale.store(next, std::memory_order_relaxed);
            static uint32_t lastLogged = 256u;
            if (next == 256u || next == kScale60 || (next > lastLogged ? next - lastLogged : lastLogged - next) >= 32u)
            {
                lastLogged = next;
                std::fprintf(stderr, "[framerate] EE clock %u%% (target %d fps, vblanks late %.1f ms)\n",
                             (25600u + next / 2u) / next, target, g_lateEmaMs);
            }
        }
    }
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    // PS2X_EE_PROFILE=1: coarse guest-PC histogram over the EE text segment, printed every few
    // emulated seconds. Diagnostic only; the env var is read once and the sampler costs one
    // counter bump per checkpoint when unset.
    std::atomic<uint64_t> g_idleSkips{0u};
    std::atomic<uint64_t> g_idleSkipCycles{0u};
    std::atomic<uint64_t> g_idleSkipWallNs{0u};

    // Tells a loop that waits from a loop that works. A wait (load, compare, branch back) returns to the same
    // pc with the same registers; a copy, clear or search loop has a pointer or counter that moves.
    struct PollProof
    {
        bool valid = false;
        uint32_t pc = 0u;
        uint32_t tries = 0u;
        uint64_t hi = 0u, lo = 0u;
        __m128i r[32];
        float f[32];

        void reset() { valid = false; }
        bool check(const R5900Context &ctx)
        {
            if (valid && ctx.pc == pc && ctx.hi == hi && ctx.lo == lo &&
                std::memcmp(r, ctx.r, sizeof(r)) == 0 && std::memcmp(f, ctx.f, sizeof(f)) == 0)
            {
                valid = false;
                return true;
            }
            if (!valid || ++tries >= 64u)
            {
                valid = true;
                tries = 0u;
                pc = static_cast<uint32_t>(ctx.pc);
                hi = ctx.hi;
                lo = ctx.lo;
                std::memcpy(r, ctx.r, sizeof(r));
                std::memcpy(f, ctx.f, sizeof(f));
            }
            return false;
        }
    };

    // PS2X_VBLANK_TRACE=1: for every vblank, was the game already in its frame limiter (the spin in
    // sysDisplayEnv::EndFrame2, 0x356698) or still inside the frame, and what moved the clock there. A vblank
    // inside the frame is the one that makes it a two-vblank frame. Summed every 300 vblanks. EE thread only.
    struct VblankTrace
    {
        enum Cause : uint32_t { Cycles, IdleSkip, Blocked, HostLate };
        struct Key
        {
            uint32_t cause = 0u, pc = 0u, ra = 0u, info = 0u;
            bool operator<(const Key &o) const
            {
                return std::tie(cause, pc, ra, info) < std::tie(o.cause, o.pc, o.ra, o.info);
            }
        };
        struct Total
        {
            uint32_t count = 0u;
            double jumped = 0.0; // vblank periods skipped by the jump
        };
        PollProof shadow;
        bool shadowPoll = false;
        Key jump;
        uint64_t jumpEnd = 0u, jumpCycles = 0u;
        std::map<Key, Total> inside;
        uint32_t vblanks = 0u, limiter = 0u, lastFrames = 0u;

        // The clock is about to move from `from` to `to` without guest code running for it.
        // info: idle skip 1 = the loop only waited, 0 = it was working; blocked = EeWaitReason of the main thread.
        void noteJump(Cause cause, uint32_t pc, uint32_t ra, uint32_t info, uint64_t from, uint64_t to)
        {
            jump = Key{cause, pc, ra, info};
            jumpEnd = to;
            jumpCycles = to - from;
        }

        void vblank(uint64_t deadline, uint64_t tick, const R5900Context &main, const uint8_t *rdram, uint32_t gp)
        {
            ++vblanks;
            const uint32_t pc = static_cast<uint32_t>(main.pc);
            if (pc >= 0x356680u && pc < 0x3566B8u)
            {
                ++limiter;
            }
            else
            {
                const bool jumped = jumpEnd >= deadline;
                Total &t = inside[jumped ? jump : Key{Cycles, pc, static_cast<uint32_t>(getRegU32(&main, 31)), 0u}];
                ++t.count;
                if (jumped)
                    t.jumped += static_cast<double>(jumpCycles) / static_cast<double>(kVBlankPeriodCycles);
            }
            jumpEnd = 0u;
            if (vblanks < 300u)
                return;
            uint32_t env = 0u, frames = 0u;
            if (rdram != nullptr && gp != 0u)
            {
                const uint32_t at = (gp - 0x2004u) & 0x1FFFFFFFu;
                if (at <= PS2_RAM_SIZE - 4u)
                    std::memcpy(&env, rdram + at, 4u);
                env &= 0x1FFFFFFFu;
                if (env != 0u && env <= PS2_RAM_SIZE - 0x5A0u)
                    std::memcpy(&frames, rdram + env + 0x59Cu, 4u);
            }
            std::vector<std::pair<Key, Total>> top(inside.begin(), inside.end());
            std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second.count > b.second.count; });
            std::fprintf(stderr, "[vblank-trace] vsync=%llu vblanks=%u frames=%u in-limiter=%u inside-frame=%u sources=%zu\n",
                         static_cast<unsigned long long>(tick), vblanks, frames - lastFrames, limiter,
                         vblanks - limiter, top.size());
            static const char *const kNames[] = {"cycles", "idle-skip", "blocked", "host-late"};
            for (size_t i = 0u; i < top.size() && i < 8u; ++i)
            {
                const Key &k = top[i].first;
                const Total &t = top[i].second;
                std::fprintf(stderr, "[vblank-trace]   %u x %s pc=0x%06x ra=0x%06x %s=%u jumped=%.2f vblank\n", t.count,
                             kNames[k.cause & 3u], k.pc, k.ra,
                             k.cause == IdleSkip ? "waiting-loop" : k.cause == Blocked ? "wait-reason" : "info", k.info,
                             t.jumped / t.count);
            }
            lastFrames = frames;
            vblanks = limiter = 0u;
            inside.clear();
        }
    };

    VblankTrace *vblankTrace()
    {
        static VblankTrace *const s_trace = []() -> VblankTrace *
        {
            const char *value = std::getenv("PS2X_VBLANK_TRACE");
            return value != nullptr && value[0] == '1' ? new VblankTrace() : nullptr;
        }();
        return s_trace;
    }

    // One vblank per game frame, as on a PS2 (PS2X_VBLANK60=0: the old timing, for comparing).
    // - The idle-poll skip only fires in a loop that provably waits (PollProof), so a long working loop in the
    //   middle of a frame no longer throws the rest of the vblank away.
    // - When the PC is behind, the vblank is delivered in the middle of the frame once its host time has passed
    //   by kHostLate. The game then counts two vblanks and doubles its step, which is what a PS2 does with a
    //   frame that is too long, so a slow PC loses pictures and not speed.
    const bool g_vblank60 = []()
    {
        const char *value = std::getenv("PS2X_VBLANK60");
        return value == nullptr || value[0] != '0';
    }();
    //   The next vblanks keep their times, so a frame a few ms too long is made up for by the shorter ones after it and
    //   costs one late picture. With 2.5 ms such a frame lost a whole vblank: 1 of 10 in Level 1's fights, although the
    //   frames took 13 ms on average. PS2X_HOST_LATE_US=2500 is the old value.
    const auto kHostLate = []()
    {
        const char *value = std::getenv("PS2X_HOST_LATE_US");
        const long us = value != nullptr ? std::atol(value) : 0;
        return std::chrono::microseconds(us > 0 ? std::min(us, 16000L) : 8000L);
    }();

    // PS2X_PERF_LOG: how late the vblanks come, and how many had to come in the middle of a frame.
    uint32_t g_forcedVblanks = 0u; // EE thread only
    void noteVblankLateness(double ms)
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        if (!on)
            return;
        static uint32_t s_count = 0u, s_over[5] = {};
        constexpr double kOver[5] = {1.0, 2.5, 5.0, 8.0, 12.0};
        for (int i = 0; i < 5; ++i)
            s_over[i] += ms > kOver[i] ? 1u : 0u;
        if (++s_count < 300u)
            return;
        std::fprintf(stderr, "[late] of 300 vblanks over 1 ms %u, 2.5 ms %u, 5 ms %u, 8 ms %u, 12 ms %u | in the middle of a frame %u\n",
                     s_over[0], s_over[1], s_over[2], s_over[3], s_over[4], g_forcedVblanks);
        s_count = g_forcedVblanks = 0u;
        for (uint32_t &n : s_over)
            n = 0u;
    }
    std::chrono::steady_clock::time_point g_nextVblankHost = std::chrono::steady_clock::time_point::max(); // EE thread only

    // The window takes one picture per refresh on the display's clock, the vblanks run on the host clock. The two drift
    // past each other, and while the vblank falls about where the window looks, pictures are repeated and skipped by
    // turns (a stutter with the game at a full 60). So the vblank is steered, by at most 0.1 ms each, to come a fixed
    // time before the window looks. PS2X_VBLANK_PHASE=0 turns it off.
    std::chrono::nanoseconds windowPhaseCorrection(std::chrono::steady_clock::time_point vblank)
    {
        static const bool on = []()
        {
            const char *value = std::getenv("PS2X_VBLANK_PHASE");
            return value == nullptr || value[0] != '0';
        }();
        constexpr int64_t kPeriod = std::chrono::nanoseconds(kVBlankPeriod).count();
        constexpr int64_t kMost = 100'000;
        const int64_t target = g_mokWindowLeadNs.load(std::memory_order_relaxed);
        const int64_t loose = g_mokWindowJitterNs.load(std::memory_order_relaxed);
        static int64_t s_lastLatch = 0;
        static uint32_t s_steady = 0u; // window frames in a row about one vblank apart
        const int64_t latch = g_mokWindowLatchNs.load(std::memory_order_relaxed);
        const int64_t now = vblank.time_since_epoch().count();
        if (!on || latch == 0 || std::abs(now - latch) > 3 * kPeriod)
        {
            s_steady = 0u;
            return {};
        }
        if (latch != s_lastLatch)
        {
            const int64_t apart = latch - s_lastLatch;
            // One or two refreshes: a vblank can miss a latch or see two of them.
            const int64_t off = std::min(std::abs(apart - kPeriod), std::abs(apart - 2 * kPeriod));
            s_steady = off < loose ? std::min(s_steady + 1u, 60u) : 0u;
            s_lastLatch = latch;
        }
        if (s_steady < 30u)
            return {};
        int64_t phase = (latch - now) % kPeriod; // how long after a vblank the window looks
        if (phase < 0)
            phase += kPeriod;
        int64_t error = phase - target;
        if (error > kPeriod / 2)
            error -= kPeriod;
        return std::chrono::nanoseconds(std::clamp<int64_t>(error / 40, -kMost, kMost));
    }
    PollProof g_pollProof;                                                                                 // EE thread only

    struct EePcProfiler
    {
        static constexpr uint32_t kBase = 0x00100000u;
        static constexpr uint32_t kShift = 8u;
        static constexpr uint32_t kBins = 0x3000u;
        std::atomic<uint32_t> bins[kBins]{};
        uint32_t strideCounter = 0u;
        uint64_t samples = 0u;
        uint64_t nextDump = 8192u;
        std::chrono::steady_clock::time_point lastDumpWall = std::chrono::steady_clock::now();
        uint64_t lastIdleNs = 0u;

        void add(uint32_t pc, uint64_t eeCycle, uint64_t vsyncTick)
        {
            if ((++strideCounter & 0xFFu) != 0u)
                return;
            if (pc < kBase || pc >= kBase + (kBins << kShift))
                return;
            bins[(pc - kBase) >> kShift].fetch_add(1u, std::memory_order_relaxed);
            if (++samples < nextDump)
                return;
            nextDump = samples + 8192u;
            dump(eeCycle, vsyncTick);
        }

        void dump(uint64_t eeCycle, uint64_t vsyncTick)
        {            struct Entry
            {
                uint32_t count = 0u;
                uint32_t index = 0u;
            };
            Entry top[12]{};
            uint64_t total = 0u;
            for (uint32_t i = 0; i < kBins; ++i)
            {
                const uint32_t count = bins[i].exchange(0u, std::memory_order_relaxed);
                if (count == 0u)
                    continue;
                total += count;
                for (int t = 0; t < 12; ++t)
                {
                    if (count > top[t].count)
                    {
                        for (int s = 11; s > t; --s)
                            top[s] = top[s - 1];
                        top[t] = Entry{count, i};
                        break;
                    }
                }
            }
            if (total == 0u)
                return;
            const auto now = std::chrono::steady_clock::now();
            const double wallSeconds =
                std::chrono::duration<double>(now - lastDumpWall).count();
            lastDumpWall = now;
            const uint64_t idleNs = g_idleSkipWallNs.load(std::memory_order_relaxed);
            const double idleMs = static_cast<double>(idleNs - lastIdleNs) / 1.0e6;
            lastIdleNs = idleNs;
            std::fprintf(stderr, "[ee:prof] vsync=%llu eeCycle=%llu samples=%llu total=%llu idleSkips=%llu idleSkipCycles=%llu wall=%.2fs idleMs=%.1f\n",
                         static_cast<unsigned long long>(vsyncTick),
                         static_cast<unsigned long long>(eeCycle),
                         static_cast<unsigned long long>(samples),
                         static_cast<unsigned long long>(total),
                         static_cast<unsigned long long>(g_idleSkips.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_idleSkipCycles.load(std::memory_order_relaxed)),
                         wallSeconds, idleMs);
            for (int t = 0; t < 12 && top[t].count != 0u; ++t)
            {
                const uint32_t pc = kBase + (top[t].index << kShift);
                std::fprintf(stderr, "[ee:prof] pc=0x%06x count=%u pct=%.1f\n",
                             pc, top[t].count,
                             100.0 * static_cast<double>(top[t].count) / static_cast<double>(total));
            }
            std::fflush(stderr);
        }
    };

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

EeScheduler::~EeScheduler()
{
    requestStop();
}

extern uint32_t g_eeSliceEntry; // below

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_iopPendingEeCycles = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_liveContext = nullptr;
    m_idlePollWindow = 0xFFFFFFFFu;
    m_idlePollHits = 0u;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + kVBlankPeriodCycles,
                  std::chrono::steady_clock::now() + kVBlankPeriod,
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            // Returning from the entry point is a normal exit, but a null call or corrupt $ra lands here too.
            if (running->id > 0)
                std::cerr << "[EeScheduler] thread " << running->id << " reached pc=0 from branch_pc=0x" << std::hex
                      << context.branch_pc << " ra=0x" << getRegU32(&context, 31) << std::dec
                      << "; treating as thread exit" << std::endl;
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        // A thread that executed DI (Status.EIE clear) holds interrupt delivery until it runs EI,
        // as on hardware. Without this a DMAC handler could run inside a game's DI/EI critical
        // section (Mark of Kri's dmaManager VIF1 queue) and leave its busy flag stuck forever.
        // PS2X_IGNORE_DI=1 restores the old behaviour.
        static const bool s_ignoreDi = []() { const char *v = std::getenv("PS2X_IGNORE_DI"); return v && v[0] == '1'; }();
        if (!m_pendingInvocations.empty() && running->invocations.empty() &&
            (s_ignoreDi || (context.cop0_status & 0x10000u) != 0u))
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            m_guestExecuting.store(true, std::memory_order_release);
            m_liveContext = &context;
            {
                MokSliceScope sliceScope(context.pc);
                g_eeSliceEntry = context.pc;
                function(m_rdram, &context, &m_runtime);
            }
            m_liveContext = nullptr;
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            m_liveContext = nullptr;
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_liveContext = nullptr;
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    m_checkpointPending.store(true, std::memory_order_release);
    m_eventCv.notify_all();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

// The two time-stamp reads around every checkpoint are only for PS2X_PERF_LOG's cproot/cp figures.
static const bool g_checkpointStats = std::getenv("PS2X_PERF_LOG") != nullptr;

// Counts the checkpoints that told guest code to give control back. dispatchGuestBranch compares it
// around a call to tell "the callee returned" from "something below it was interrupted".
// EE thread only.
uint64_t g_eeCheckpointYields = 0u;

// Read once at start, not behind a guard on every checkpoint.
static EePcProfiler *const g_eePcProfiler = std::getenv("PS2X_EE_PROFILE") != nullptr ? new EePcProfiler() : nullptr;
static const uint32_t g_idlePollCheckpoints = []()
{
    const char *value = std::getenv("PS2X_IDLE_POLL_SKIP");
    if (value == nullptr || *value == '\0')
        return EeScheduler::kIdlePollCheckpoints;
    const long parsed = std::atol(value);
    return parsed <= 0 ? 0u : static_cast<uint32_t>(parsed);
}();

// Set by mokSkipBlankConsole (ps2_runtime.cpp): the next N checkpoints were already counted there, and the last of
// them asked for control back. They answer the same again without counting twice. EE thread only.
uint32_t g_eeCheckpointReplay = 0u;
// Where the scheduler last entered guest code. EE thread only.
uint32_t g_eeSliceEntry = 0u;

bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
    if (g_eeCheckpointReplay != 0u)
    {
        if (--g_eeCheckpointReplay != 0u)
            return false;
        ++g_eeCheckpointYields;
        return true;
    }
    // PS2X_PERF_LOG accounting: wall-clock cost of the checkpoint machinery itself. The counters
    // are only written by the EE executor, so plain increments are enough.
    const uint64_t statStart = g_checkpointStats ? __rdtsc() : 0u;
    const bool result = checkpointDueImpl(cycles);
    g_eeCheckpointYields += result ? 1u : 0u;
    if (g_checkpointStats)
    {
        m_statCheckpointTicks += __rdtsc() - statStart;
        ++m_statCheckpointCalls;
    }
    return result;
}

__forceinline bool EeScheduler::checkpointDueImpl(uint32_t cycles) noexcept
{
    advanceGuestCycles(scaleExecutedCycles(cycles));
    if (m_iopPendingEeCycles >= kIopBatchEeCycles)
    {
        flushIopCycles();
    }

    // Sample the guest PC about once per 32K checkpoints when PS2X_EE_PROFILE is set.
    if (g_eePcProfiler != nullptr && m_liveContext != nullptr)
        g_eePcProfiler->add(static_cast<uint32_t>(m_liveContext->pc), m_eeCycle, m_vsyncTick);

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    // PS2X_VBLANK60: the host clock is past this vblank, so the frame is too long for one.
    static uint32_t s_hostClockCountdown = 0u;
    if (g_vblank60 && m_liveContext != nullptr && nextEventCycle > m_eeCycle && ++s_hostClockCountdown >= 32u)
    {
        s_hostClockCountdown = 0u;
        if (g_nextVblankHost != std::chrono::steady_clock::time_point::max() &&
            std::chrono::steady_clock::now() > g_nextVblankHost + kHostLate)
        {
            uint64_t remaining = nextEventCycle - m_eeCycle;
            ++g_forcedVblanks;
            if (VblankTrace *const trace = vblankTrace(); trace != nullptr)
                trace->noteJump(VblankTrace::HostLate, static_cast<uint32_t>(m_liveContext->pc),
                                getRegU32(m_liveContext, 31), 0u, m_eeCycle, nextEventCycle);
            while (remaining > 0u)
            {
                const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, 0x40000000ull));
                advanceGuestCycles(step);
                remaining -= step;
            }
            flushIopCycles();
            m_checkpointPending.store(true, std::memory_order_release);
            return true;
        }
    }

    // Idle-poll fast-forward. A frame limiter that waits for a vblank flag by spinning (a load,
    // a compare and a backward branch) still has to consume a full vblank of emulated cycles
    // before the scheduler will deliver the next event, because vblank deadlines are cycle-paced.
    // On real hardware that loop runs at 294 MHz; here it runs at whatever the recompiler can
    // execute, which made the whole machine crawl during 3D scenes. When the same small window
    // has repeated for a while, skip the remaining cycles and let the IOP catch up. The guest then
    // sees the event at the right host time and the polling loop is left none the wiser.
    // PS2X_IDLE_POLL_SKIP=<checkpoints> overrides the sample length (0 disables).
    if (m_liveContext != nullptr && nextEventCycle != 0u && nextEventCycle > m_eeCycle)
    {
        const uint32_t s_idlePollCheckpoints = g_idlePollCheckpoints;
        if (s_idlePollCheckpoints == 0u)
        {
            m_idlePollHits = 0u;
        }
        else
        {
            const uint32_t window = static_cast<uint32_t>(m_liveContext->pc) & ~(kIdlePollWindowBytes - 1u);
            if (window == m_idlePollWindow)
            {
                if (m_idlePollHits < s_idlePollCheckpoints)
                    ++m_idlePollHits;
            }
            else
            {
                m_idlePollWindow = window;
                m_idlePollHits = 0u;
            }

            VblankTrace *const trace = vblankTrace();
            if (trace != nullptr)
            {
                // Watch the last samples before a skip, to say whether the loop waited or worked.
                if (m_idlePollHits + 64u < s_idlePollCheckpoints)
                {
                    trace->shadow.reset();
                    trace->shadowPoll = false;
                }
                else if (!trace->shadowPoll)
                {
                    trace->shadowPoll = trace->shadow.check(*m_liveContext);
                }
            }

            bool skip = m_idlePollHits >= s_idlePollCheckpoints;
            if (g_vblank60)
            {
                if (!skip)
                    g_pollProof.reset();
                else
                    skip = g_pollProof.check(*m_liveContext);
            }
            if (skip)
            {
                m_idlePollWindow = 0xFFFFFFFFu;
                m_idlePollHits = 0u;
                // One vblank chain is the common case; cap longer waits so a genuinely blocked
                // guest never skips an arbitrary amount of time in a single step.
                const uint64_t cap = 2ull * kVBlankPeriodCycles;
                uint64_t remaining = std::min<uint64_t>(nextEventCycle - m_eeCycle, cap);
                g_idleSkips.fetch_add(1u, std::memory_order_relaxed);
                g_idleSkipCycles.fetch_add(remaining, std::memory_order_relaxed);
                if (trace != nullptr)
                    trace->noteJump(VblankTrace::IdleSkip, static_cast<uint32_t>(m_liveContext->pc),
                                    getRegU32(m_liveContext, 31), trace->shadowPoll ? 1u : 0u, m_eeCycle,
                                    m_eeCycle + remaining);
                const auto skipStart = std::chrono::steady_clock::now();
                while (remaining > 0u)
                {
                    const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, 0x40000000ull));
                    advanceGuestCycles(step);
                    remaining -= step;
                }
                flushIopCycles();
                g_idleSkipWallNs.fetch_add(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - skipStart).count()),
                    std::memory_order_relaxed);
                return true;
            }
        }
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    advanceGuestCycles(cycles);
    flushIopCycles();
}

void EeScheduler::advanceGuestCycles(uint32_t cycles) noexcept
{
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    m_iopPendingEeCycles += elapsed;
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::flushIopCycles() noexcept
{
    if (m_iopPendingEeCycles == 0u)
    {
        return;
    }
    const uint64_t pending = m_iopPendingEeCycles;
    m_iopPendingEeCycles = 0u;
    m_runtime.advanceIopEeCycles(pending);
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 1 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    // Stacks are cached per (thread, depth) and the pool is small. Threads the game deletes
    // (e.g. the movie player's decode/read threads) leave their slots behind, so reuse a slot
    // whose owner no longer exists before reserving a new one.
    for (auto it = m_invocationStackTops.begin(); it != m_invocationStackTops.end(); ++it)
    {
        const int staleOwner = static_cast<int>(static_cast<uint32_t>(it->first >> 32u));
        if (m_threads.find(staleOwner) == m_threads.end())
        {
            const uint32_t recycled = it->second;
            m_invocationStackTops.erase(it);
            m_invocationStackTops.emplace(key, recycled);
            return recycled;
        }
    }
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        std::cerr << "[async-stack-cache] event=reservation-failed"
                  << " owner_id=" << owner->id
                  << " depth=" << depth
                  << " key=0x" << std::hex << key << std::dec
                  << std::endl;
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    const auto inserted = m_invocationStackTops.emplace(key, top);
    std::cerr << "[async-stack-cache] event=new-key"
              << " inserted=" << (inserted.second ? 1 : 0)
              << " owner_id=" << owner->id
              << " depth=" << depth
              << " key=0x" << std::hex << key
              << " stack_sp=0x" << top << std::dec
              << " cache_size=" << m_invocationStackTops.size()
              << std::endl;
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    // PS2X_TRACE_DMAC1=1: log channel-1 (VIF1) completions that are dropped or reach the handler.
    static const bool s_traceDmac1 = []() { const char *v = std::getenv("PS2X_TRACE_DMAC1"); return v && v[0] == '1'; }();
    if (s_traceDmac1 && dmac && cause == 1u)
    {
        static uint64_t s_count = 0u;
        ++s_count;
        if ((mask & 2u) == 0u || (s_count % 2000u) == 0u)
            std::fprintf(stderr, "[dmac1] n=%llu mask=0x%x handlers=%zu dstat=0x%08x chcr=0x%08x flag=%u\n",
                         static_cast<unsigned long long>(s_count), mask, m_dmacHandlers.size(),
                         m_runtime.memory().read32(0x1000E010u), m_runtime.memory().read32(0x10009000u),
                         m_rdram ? *reinterpret_cast<const uint32_t *>(m_rdram + 0x3e6860u) : 0u);
    }
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    std::deque<EeEvent> pending;
    {
        std::lock_guard lock(m_eventMutex);
        pending.swap(m_events);
    }
    for (const EeEvent &event : pending)
    {
        processEvent(event);
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        int pacingType = -1;
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                    pacingType = static_cast<int>(item.event.type);
                }
            }
            // MOK_PACE_TRACE=1: how long the EE sleeps on host-time pacing, per event type.
            static const bool s_paceTrace = std::getenv("MOK_PACE_TRACE") != nullptr;
            if (s_paceTrace && pacingType >= 0 && now < pacingDeadline)
            {
                static double s_waitMs[8] = {};
                static uint64_t s_waits[8] = {};
                static auto s_last = now;
                s_waitMs[pacingType & 7] += std::chrono::duration<double, std::milli>(pacingDeadline - now).count();
                ++s_waits[pacingType & 7];
                if (now - s_last > std::chrono::seconds(5))
                {
                    std::fprintf(stderr, "[pace] 5s waits: vbs=%llu/%.0fms vbe=%llu/%.0fms dmac=%llu/%.0fms wake=%llu/%.0fms alarm=%llu/%.0fms\n",
                                 (unsigned long long)s_waits[1], s_waitMs[1], (unsigned long long)s_waits[2], s_waitMs[2],
                                 (unsigned long long)s_waits[3], s_waitMs[3], (unsigned long long)s_waits[4], s_waitMs[4],
                                 (unsigned long long)s_waits[5], s_waitMs[5]);
                    for (int k = 0; k < 8; ++k) { s_waitMs[k] = 0.0; s_waits[k] = 0; }
                    s_last = now;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                // A late vblank keeps at most two periods of debt: the next deadlines chain from
                // the missed one (so a slow frame does not make the following, lighter vblank
                // interval sleep on host time while the game is behind real time), but never from
                // further back than two periods, so once the load drops the catch-up burst is at
                // most two frames instead of a run of back-to-back vblanks.
                const auto now = std::chrono::steady_clock::now();
                governFrameRate(std::chrono::duration<double, std::milli>(now - scheduled.hostDeadline).count());
                noteVblankLateness(std::chrono::duration<double, std::milli>(now - scheduled.hostDeadline).count());
                if (VblankTrace *const trace = vblankTrace(); trace != nullptr)
                {
                    if (const GuestThread *main = thread(kMainThreadId); main != nullptr)
                        trace->vblank(scheduled.deadlineCycle, m_vsyncTick + 1u, main->context, m_rdram,
                                      m_gsVSyncCallbackGp);
                }
                const auto debtFloor = now - 2 * kVBlankPeriod;
                const auto hostBase = (scheduled.hostDeadline < debtFloor ? debtFloor : scheduled.hostDeadline) +
                                      windowPhaseCorrection(scheduled.hostDeadline);
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              hostBase + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                g_nextVblankHost = hostBase + kVBlankPeriod;
                scheduleEvent(scheduled.deadlineCycle + kVBlankPeriodCycles,
                              hostBase + kVBlankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ps2mtvu::sync("vblank"); // frame boundary: VU1/VIF1 output for this field is in before the flip
        ++m_vsyncTick;
        if (const char *vblWatch = std::getenv("MOK_VBL_WATCH"); vblWatch != nullptr && *vblWatch != '\0')
        {
            static uint64_t s_lastHostNs = 0u;
            const auto hostNow = std::chrono::steady_clock::now();
            const uint64_t hostNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(hostNow.time_since_epoch()).count());
            if (s_lastHostNs != 0u && hostNs - s_lastHostNs > 250000000ull)
            {
                std::cerr << "[vbl:late] gap_ms=" << (hostNs - s_lastHostNs) / 1000000ull
                          << " tick=" << m_vsyncTick << std::endl;
            }
            if ((m_vsyncTick % 60u) == 0u)
            {
                uint32_t obj = 0u;
                uint32_t cnt = 0u;
                if (m_gsVSyncCallbackGp != 0u && m_rdram != nullptr)
                {
                    const uint32_t gpPhys = (m_gsVSyncCallbackGp - 0x2004u) & 0x1FFFFFFFu;
                    if (gpPhys + sizeof(uint32_t) <= PS2_RAM_SIZE)
                        std::memcpy(&obj, m_rdram + gpPhys, sizeof(obj));
                }
                if (obj != 0u && m_rdram != nullptr)
                {
                    const uint32_t cntPhys = (obj + 0x5A4u) & 0x1FFFFFFFu;
                    if (cntPhys + sizeof(uint32_t) <= PS2_RAM_SIZE)
                        std::memcpy(&cnt, m_rdram + cntPhys, sizeof(cnt));
                }
                const GuestThread *threadNow = currentThread();
                const uint32_t pcNow = threadNow != nullptr ? static_cast<uint32_t>(threadNow->activeContext().pc) : 0u;
                const size_t depthNow = threadNow != nullptr ? threadNow->invocations.size() : 0u;
                std::cerr << "[vbl:sec] tick=" << m_vsyncTick
                          << " eeCycles=" << m_eeCycle
                          << " obj=0x" << std::hex << obj
                          << " cnt=0x" << cnt
                          << " pc=0x" << pcNow
                          << " cb=0x" << m_gsVSyncCallback
                          << std::dec << " pendInv=" << m_pendingInvocations.size()
                          << " depth=" << depthNow << std::endl;
            }
            s_lastHostNs = hostNs;
        }
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        // PS2X_MTVU: the VU1 worker finished a VIF1 transfer; complete it on the EE thread and
        // run the DMAC handlers it raised.
        ps2mtvu::finishCompleted();
        for (uint32_t cause : m_runtime.memory().consumeCompletedDmacCauses())
            dispatchIrq(true, cause);
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        if (VblankTrace *const trace = vblankTrace(); trace != nullptr)
        {
            if (const GuestThread *main = thread(kMainThreadId); main != nullptr)
                trace->noteJump(VblankTrace::Blocked, static_cast<uint32_t>(main->context.pc),
                                getRegU32(&main->context, 31), static_cast<uint32_t>(main->wait.reason), m_eeCycle,
                                m_eeCycle + elapsed);
        }
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}

namespace eeframerate
{
void setTarget(int fps) { g_fpsTarget.store(fps >= 60 ? 60 : 30, std::memory_order_relaxed); }
int target() { return g_fpsTarget.load(std::memory_order_relaxed); }
uint32_t clockPercent()
{
    const uint32_t s = g_cycleScale.load(std::memory_order_relaxed);
    return (25600u + s / 2u) / s;
}
}
