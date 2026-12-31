// High frame rates: see runtime/mok_high_fps.h.
//
// Threads: the GS thread records (tap*), the worker matches and draws, the window thread schedules (loop*, source()).
// g_mutex guards what they share and is never held while drawing or waiting for the GPU.
//
//   PS2X_HFPS=<hz>|display|0   overrides the setting
//   PS2X_HFPS_FORCE=1          ignores the display's refresh rate (measuring on a 60 Hz screen, vsync off)
//   PS2X_HFPS_LOG=1            a report every 5 s
//   PS2X_HFPS_CHECK=1          makes no extra pictures; replays every picture unchanged and compares the second
//                              renderer's GS memory with the game's once a second (must be identical)
//   PS2X_HFPS_TOGETHER=<1-3>   how many extra pictures are drawn from one pass over the commands (1: one after the other; default: 3; with
//                              PS2X_HFPS_MOVE=0 unless the scene is light enough that one after the other brings the first sooner and the last in time)

#include "runtime/mok_auto_steps.h"
#include "runtime/mok_high_fps.h"

#include "mok_frame_gen.h"
#include "mok_high_fps_jobs.h"
#include "mok_high_fps_match.h"
#include "mok_high_fps_pacing.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_raster.h"
#include "runtime/gs/gs_hires.h"
#include "vk/vk_presenter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <dxgi.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

extern std::atomic<int64_t> g_mokWindowLeadNs; // EeScheduler.cpp: how long before the window looks a vblank comes,
extern std::atomic<int64_t> g_mokWindowJitterNs; // and how unevenly the window may look (with extra pictures: a refresh)

void gsRequestRecording(); // gs_cpu_backend.cpp

namespace mokhfps
{
namespace
{
    using Clock = std::chrono::steady_clock;
    constexpr double kVblank = 1.0 / 60.0;
    constexpr uint32_t kPrimBytes = static_cast<uint32_t>(sizeof(GSPrimitiveBatch));
    constexpr uint32_t kRing = gshires::kShareSlots;
    static_assert(kRing == GSGpuRaster::kShareSlots && kRing * 2u <= mokvk::kMaxShareSlots, "both rings must fit the presenter's");

    double secondsNow() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }
    bool envOn(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] == '1';
    }
    bool logOn()
    {
        static const bool on = envOn("PS2X_HFPS_LOG") || envOn("PS2X_PC_DEBUG");
        return on;
    }
    bool checkMode()
    {
        static const bool on = envOn("PS2X_HFPS_CHECK");
        return on;
    }

    // PS2X_HFPS_CORES=ab: takes turns, one report each, between helper threads on the efficiency cores, none, and
    // helpers on the game's cores, so that one play session compares them. The report says which it was.
    bool compareCores()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_HFPS_CORES"); return v && v[0] == 'a'; }();
        return on;
    }
    std::atomic<uint32_t> g_coresTurn{0u};
    const char *const kCoresNames[3] = {"efficiency", "none", "fast"};

    // ------------------------------------------------------------------------------------------------------
    // Recorded pictures
    // ------------------------------------------------------------------------------------------------------
    struct Command
    {
        enum class Kind : uint8_t
        {
            Prims,
            LoadClut,
            Transfer,
            Upload,
            TextureFlush,
            Clear,
            WriteVram,
        };
        Kind kind = Kind::Prims;
        std::vector<uint8_t> data; // GSPrimitiveBatch records, image bytes, or a GSContext
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
        uint32_t args[6]{};
        uint32_t prims() const { return static_cast<uint32_t>(data.size() / kPrimBytes); }
        const GSPrimitiveBatch *records() const { return reinterpret_cast<const GSPrimitiveBatch *>(data.data()); }
    };
    // Everything the GS received for one picture, up to the first primitive of the next one.
    struct Segment
    {
        uint64_t id = 0;
        uint32_t fbp = ~0u;        // the display buffer it draws, ~0 none yet
        bool continues = false;    // same buffer as the picture before: not a new picture
        std::vector<Command> commands;
        std::unique_ptr<Picture> picture; // worker: made when first needed
        std::vector<const GSPrimitiveBatch *> prims; // worker: those of all commands, in order
    };
    using SegmentPtr = std::shared_ptr<Segment>;

    struct Job
    {
        enum class Kind : uint8_t
        {
            State,   // take over the game renderer's state
            Compare, // check mode: compare with it instead
            Draw,
            Prepare, // make the second renderer (frame generation does without)
        };
        Kind kind = Kind::Draw;
        uint32_t epoch = 0;
        GSSecondaryState state;
        SegmentPtr segment;
        uint64_t tick = 0;           // the vblank that shows it
        std::vector<double> phases;  // extra pictures between the picture before and this one
        GSPresentationRequest display{};
        uint32_t mainFbp[2] = {~0u, ~0u};
        uint32_t scale = 1, aniso = 1;
    };

    // The time between two vblanks, ending with the picture of vblank `tick`.
    struct Extra
    {
        double phase = 0.0;
        int slot = -1;
        uint32_t ringGen = 0;
        uint64_t fence = 0;
        uint32_t width = 0, height = 0;
    };
    struct Interval
    {
        uint64_t tick = ~0ull;
        bool planned = false; // the worker was asked for extra pictures and has not given up
        bool startsReal = true;
        // Why it is not planned (for the log): t not from the start, m not blended, w worker without the picture before,
        // q queue full, o over, s resolution not there.
        char why = 't';
        std::vector<Extra> extras;
        std::shared_ptr<mokvk::FrameMotion> motion; // frame generation: instead of pictures
    };

    enum class SlotUse : uint8_t
    {
        Free,
        Drawing,
        Ready,
        Shown,
    };

    // ------------------------------------------------------------------------------------------------------
    // Shared state
    // ------------------------------------------------------------------------------------------------------
    std::atomic<int> g_target{0};
    std::atomic<int> g_refresh{0};
    std::atomic<bool> g_window{false};
    std::atomic<bool> g_gameReady{false}; // the game's GPU renderer exists: the second one must be of the same kind
    std::atomic<bool> g_supported{true};
    std::atomic<bool> g_broken{false}; // no second renderer: off for this run
    std::atomic<int> g_rate{0};        // extra + real pictures per second being made, 0 = none
    std::atomic<uint32_t> g_epoch{1u}; // bumped to drop everything recorded and queued
    std::atomic<uint64_t> g_latchedTick{~0ull};
    std::atomic<uint64_t> g_captureTick{0u};
    std::atomic<uint32_t> g_slowVblanks{0u};
    std::atomic<double> g_shown{0.0};
    std::atomic<void *> g_monitor{nullptr};
    std::atomic<GSGpuRaster *> g_raster{nullptr}; // the second renderer's; never destroyed once made
    std::atomic<uint32_t> g_failedScale{0u};      // the second renderer could not have this resolution (GPU memory)
    std::atomic<bool> g_fgWanted{false};          // the frame generation setting
    std::atomic<bool> g_generating{false};        // extra pictures come from the presenter (frame generation), not from replays
    std::atomic<const char *> g_fgBlocked{nullptr}; // the presenter's reason why it cannot
    Generator *g_generator = nullptr;             // window thread
    std::atomic<uint32_t> g_unusable{0u};         // pairs in a row that could not be blended (movies, 2D screens)

    // References to objects that are never destroyed: std::exit() without windowReady(false) runs static destructors
    // while the worker still uses these.
    std::mutex &g_mutex = *new std::mutex;
    std::condition_variable &g_jobReady = *new std::condition_variable; // worker
    std::condition_variable &g_changed = *new std::condition_variable;  // window (a picture is ready) and worker (a slot is free)
    std::deque<Job> &g_jobs = *new std::deque<Job>;
    Grid g_grid; // under g_mutex
    std::array<Interval, 8> &g_intervals = *new std::array<Interval, 8>;
    SlotUse g_slots[kRing] = {};
    uint32_t g_slotGen = 0;
    bool g_stop = false;
    std::thread *g_worker = nullptr; // leaked if the process exits without windowReady(false)

    void freeExtrasLocked(Interval &i)
    {
        for (Extra &e : i.extras)
        {
            if (e.slot >= 0 && e.ringGen == g_slotGen && g_slots[e.slot] == SlotUse::Ready)
                g_slots[e.slot] = SlotUse::Free;
            e.slot = -1;
        }
    }

    struct Report
    {
        uint32_t captures = 0, pairs = 0, cuts = 0, replays = 0, noSlot = 0, checks = 0, checkFailures = 0;
        uint64_t prims = 0, matched = 0;
        uint32_t motions = 0, fitted = 0, unknown = 0;
        double motionMs = 0.0, inliers = 0.0;
        double matchMs = 0.0, replayMs = 0.0, nativeGpuMs = 0.0, sharpGpuMs = 0.0, waitMs = 0.0;
        double prepareMs = 0.0, submitMs = 0.0, otherMs = 0.0, showMs = 0.0, restoreMs = 0.0; // parts of replayMs
        uint32_t passes = 0; // over the commands of a picture: `replays` counts the pictures drawn from them
        float worstUnmatched = 0.0f;
        uint32_t withCamera = 0;   // pairs whose camera movement was worked out
        float carriedArea = 0.0f;  // screens moved with it, of all pairs
    } g_report; // under g_mutex

    // ------------------------------------------------------------------------------------------------------
    // Which rate
    // ------------------------------------------------------------------------------------------------------
    bool fgWanted()
    {
        static const bool s_env = envOn("PS2X_FRAME_GEN");
        return s_env || g_fgWanted.load();
    }
    int wantedRate()
    {
        static const int s_env = [] {
            const char *e = std::getenv("PS2X_HFPS");
            if (!e || !e[0])
                return -2;
            return std::strcmp(e, "display") == 0 ? kDisplayRate : std::atoi(e);
        }();
        static const bool s_force = envOn("PS2X_HFPS_FORCE");
        int hz = s_env != -2 ? s_env : g_target.load();
        const int refresh = g_refresh.load();
        if (fgWanted() && !frameGenerationBlocked())
            hz = 120;
        if (hz == kDisplayRate)
            hz = refresh > 0 ? refresh : 120;
        if (!s_force && refresh > 0)
            hz = std::min(hz, refresh); // pictures the display cannot show would only cost the game's own ones
        return hz > 62 ? std::min(hz, 480) : 0;
    }

    void workerMain();
    void queueJob(Job &&job);

    std::atomic<bool> g_canLower{false}, g_lowerWanted{false}; // see setCanLowerResolution
    // Steps by which the extra pictures' resolution is below the real ones', and whether it can go lower still. When the GPU
    // cannot draw both kinds in time these give way first: the game's own pictures keep the resolution that was chosen.
    std::atomic<uint32_t> g_extraLower{0u};
    std::atomic<bool> g_easy{false}, g_gpuBehind{false}; // see holdsEasily, gpuBehind
    std::atomic<uint32_t> g_realScale{0u};
    // GPU ms that the extra pictures of one vblank take together, over the last few (worker), and the resolution they had. Both
    // renderers share the GPU, so this is stretched by the game's own picture: measured in levels, they start to come late at 12 to 14.
    std::atomic<float> g_extraGpuMs{0.0f};
    std::atomic<uint32_t> g_extraGpuScale{0u};
    constexpr float kGpuFull = 13.5f, kGpuFar = 17.0f, kGpuRoom = 10.5f, kGpuNotIt = 8.0f;
    bool gpuHasRoom(uint32_t at) // for extra pictures one resolution higher than `at`
    {
        const float ms = g_extraGpuMs.load();
        return g_extraGpuScale.load() == at && ms > 0.0f && ms * static_cast<float>(at + 1u) / static_cast<float>(at) < kGpuRoom;
    }
    // The lowest resolution of the extra pictures. One step below the real ones looks like them; at two steps (2x beside 4x)
    // edges get stairs and textures another sharpness, and as both kinds take turns the whole screen seems to flicker.
    // PS2X_HFPS_MOST_LOWER=2: two steps, more pictures.
    uint32_t extraFloor(uint32_t real)
    {
        static const uint32_t s_most = [] { const char *e = std::getenv("PS2X_HFPS_MOST_LOWER"); return e ? static_cast<uint32_t>(std::clamp(std::atoi(e), 0, 2)) : 1u; }();
        return real > 2u ? std::max(2u, real - std::min(s_most, real - 2u)) : real;
    }
    uint32_t extraScale(uint32_t real)
    {
        static const int s_fixed = [] { const char *e = std::getenv("PS2X_HFPS_LOWER"); return e ? std::atoi(e) : -1; }(); // tests
        const uint32_t lower = s_fixed >= 0 ? static_cast<uint32_t>(s_fixed) : g_extraLower.load();
        return s_fixed >= 0 ? (real > 2u ? std::max(2u, real - std::min(lower, real - 2u)) : real) : std::max(extraFloor(real), real - std::min(lower, real));
    }
    // Steps the rate down when extra pictures come too late or the game's own frames slip, and up again later.
    // Window thread only.
    constexpr int64_t kLead = 5'000'000, kMostLead = 9'000'000; // see g_mokWindowLeadNs
    constexpr int64_t kJitter = 3'000'000, kLooseJitter = 5'000'000;
    struct Governor
    {
        int step = 0;         // 0 the wanted rate, then 120 where that is lower, then none. Not 90: it needs as many extra pictures as 120
        bool settled = false; // the first second after a start is not judged: everything is being made
        int wanted = 0;
        uint32_t planned = 0, missed = 0, hopelessFor = 0, lowerFor = 0;
        double windowStart = 0.0;
        // Each rate remembers its own failures. One that fails soon after every try is tried less and less often: a try
        // costs a second or two of late pictures, and the rate below it, which works, should be left in peace.
        struct Rate
        {
            double tried = -1000.0, next = 0.0, hold = 5.0;
        };
        Rate rates[4];
        Rate sharper; // the same for a higher resolution of the extra pictures
        int64_t lead = kLead;
        double calm = 0.0; // nothing is judged until then: a resolution is changing
        double quickStart = 0.0;
        uint32_t quickPlanned = 0, quickMissed = 0; // planned and missed at quickStart

        // Resolution of the extra pictures down, within a quarter of a second: a heavy scene comes from one picture to the next.
        bool quickly(double now)
        {
            const uint32_t real = g_realScale.load(), at = extraScale(real);
            if (now - quickStart < 0.25)
                return false;
            const uint32_t p = planned - std::min(planned, quickPlanned), m = missed - std::min(missed, quickMissed);
            quickStart = now;
            quickPlanned = planned;
            quickMissed = missed;
            if (at <= extraFloor(real) || !g_canLower.load() || g_generating.load() || g_extraGpuScale.load() != at)
                return false;
            const float ms = g_extraGpuMs.load();
            const bool late = m >= 3u && m * 5u > p && ms > kGpuNotIt;
            if (!late && ms < kGpuFull)
                return false;
            const uint32_t down = ms > kGpuFar && at > 3u ? 2u : 1u;
            lowerExtras(now, down, real, m, p, ms);
            return true;
        }
        void lowerExtras(double now, uint32_t down, uint32_t real, uint32_t m, uint32_t p, float ms)
        {
            sharper.hold = now - sharper.tried < 30.0 ? std::min(sharper.hold * 3.0, 300.0) : std::max(sharper.hold, 20.0);
            sharper.next = now + sharper.hold;
            g_extraLower.store(std::min(real - extraScale(real) + down, real - extraFloor(real)));
            std::fprintf(stderr, "[hfps] extra pictures at %ux, the real ones stay at %ux: %u of %u late, %.1f ms of the GPU per vblank\n", extraScale(real), real, m, p, ms);
            rest(now);
        }
        void rest(double now)
        {
            calm = now + 0.4;
            planned = missed = quickPlanned = quickMissed = 0;
            windowStart = quickStart = calm;
            g_slowVblanks.store(0u);
        }

        int rate() const
        {
            int left = step;
            if (left == 0 || wanted == 0)
                return wanted;
            if (g_generating.load())
                return 0;
            return wanted > 120 && left == 1 ? 120 : 0;
        }
        void apply()
        {
            const int r = rate();
            if (g_rate.exchange(r) != r && r == 0)
                g_epoch.fetch_add(1u);
        }
        void update(double now)
        {
            const int w = g_window.load() && g_gameReady.load() && g_supported.load() && !g_broken.load() ? wantedRate() : 0;
            const bool generate = w != 0 && fgWanted() && !frameGenerationBlocked();
            if (w != wanted || generate != g_generating.load())
            {
                std::fprintf(stderr, "[hfps] %s", w ? "on: " : "off\n");
                if (w)
                    std::fprintf(stderr, "%d pictures a second%s (setting %d, display %d Hz)\n", w, generate ? " by FSR frame generation" : "", g_target.load(), g_refresh.load());
                if (generate != g_generating.exchange(generate))
                {
                    g_epoch.fetch_add(1u);
                    if (w && !generate && g_worker && !g_raster.load())
                    {
                        Job prepare;
                        prepare.kind = Job::Kind::Prepare;
                        queueJob(std::move(prepare));
                    }
                }
                *this = Governor{};
                wanted = w;
                if (w > 120 && !generate && !asBefore() && lead < 7'000'000) // every level needed this; learning it cost the first seconds
                    lead = 7'000'000;
                g_failedScale.store(0u);
                g_extraLower.store(0u);
                g_mokWindowLeadNs.store(lead);
                g_mokWindowJitterNs.store(w ? kLooseJitter : kJitter);
                if (w && !g_worker)
                {
                    g_stop = false;
                    g_worker = new std::thread(workerMain);
                }
                windowStart = now;
                g_slowVblanks.store(0u);
                apply();
                return;
            }
            if (wanted == 0)
                return;
            if (step > 0 && now >= rates[step - 1].next)
            {
                --step;
                rates[step].tried = now;
                if (step > 0) // the one above waits until this one has shown that it holds
                    rates[step - 1].next = std::max(rates[step - 1].next, now + 3.0);
                settled = false;
                planned = missed = 0;
                windowStart = now;
                g_slowVblanks.store(0u);
                if (!g_generating.load() && g_canLower.load() && g_realScale.load() > 2u) // the best chance first; sharper once it holds
                {
                    g_extraLower.store(g_realScale.load() - extraFloor(g_realScale.load()));
                    sharper.next = now + 20.0;
                }
                std::fprintf(stderr, "[hfps] trying %d a second again\n", rate());
                apply();
                return;
            }
            if (now < calm)
            {
                planned = missed = 0;
                return;
            }
            if (settled && quickly(now))
                return;
            if (now - windowStart < 1.0)
                return;
            quickStart = now;
            quickPlanned = quickMissed = 0; // `planned` and `missed` start again below
            const uint32_t slow = g_slowVblanks.exchange(0u);
            if (!settled)
            {
                settled = planned >= 20u;
                planned = missed = 0;
                windowStart = now;
                return;
            }
            // Late pictures cost less than none at all: before the rate gives way, half of them must be.
            const bool late = planned >= 20u && missed * 5u > planned, hopeless = missed * 2u > planned;
            const bool gpuIsIt = g_extraGpuMs.load() > kGpuNotIt; // else a lower resolution would not help
            const bool behind = planned >= 20u && (g_gpuBehind.exchange(false) || (slow > 9u && missed * 10u > planned)); // of 60: the game's own pictures come first.
            // Slow with every extra picture in time is the game itself (loading, a heavy fight): fewer of them would not help.
            g_easy.store(planned >= 20u && missed * 20u <= planned && slow <= 2u && (g_generating.load() || g_extraGpuMs.load() < kGpuRoom));
            if (!behind && planned >= 20u && missed * 20u > planned && lead < kMostLead)
            {
                // Late, but the PC keeps up: give the worker more of the time between the vblank and the window's look
                // at it. That costs as much input delay. The vblanks move there by 0.1 ms each, so wait for it.
                lead += 2'000'000;
                g_mokWindowLeadNs.store(lead);
                std::fprintf(stderr, "[hfps] %u of %u extra pictures late: vblanks now %.0f ms ahead of the window\n", missed, planned, lead / 1.0e6);
                planned = missed = 0;
                windowStart = now + 0.5;
                return;
            }
            // What gives way, in this order: the resolution of the extra pictures, one step of the real ones' (4x to 3x is hard to
            // see, half as many pictures is not), a rate above 120, more of the resolution, and then the rest of the rate.
            const uint32_t real = g_realScale.load(), lower = g_extraLower.load();
            const bool redrawn = !g_generating.load(); // generated pictures cost the same at any internal resolution
            if (redrawn && (behind || (late && gpuIsIt)) && g_canLower.load() && extraScale(real) > extraFloor(real))
            {
                lowerExtras(now, 1u, real, missed, planned, g_extraGpuMs.load());
                return;
            }
            if (redrawn && lower > 0u && planned >= 20u && missed == 0u && slow == 0u && now >= sharper.next && gpuHasRoom(extraScale(real)))
            {
                sharper.tried = now;
                sharper.next = now + 20.0;
                const uint32_t below = real - extraScale(real);
                g_extraLower.store(below > 0u ? below - 1u : 0u);
                std::fprintf(stderr, "[hfps] trying extra pictures at %ux again\n", extraScale(real));
                rest(now);
                return;
            }
            const bool lowerReal = (behind || (late && gpuIsIt)) && g_canLower.load() && (rate() <= 120 || (redrawn && real > 3u && !asBefore()));
            lowerFor = lowerReal ? lowerFor + 1u : 0u;
            if (lowerReal && !behind && lowerFor < 2u) // one bad second passes; a change of resolution stays for half a minute
            {
                planned = missed = 0;
                windowStart = now;
                return;
            }
            if (lowerReal)
            {
                lowerFor = 0u;
                g_lowerWanted.store(true);
                planned = missed = 0;
                windowStart = now + 1.0; // time for the resolution to change
                return;
            }
            // Above 120, only when more than half are late for two seconds in a row: with a third of them late 240 still shows
            // some 180 to 200 pictures. Cutting that to 120 made the worst drops of the first level (user_vk20).
            hopelessFor = late && hopeless ? hopelessFor + 1u : 0u;
            if (behind || (asBefore() ? late && (hopeless || rate() > 120) : late && hopeless && (rate() <= 120 || hopelessFor >= 2u)))
            {
                hopelessFor = 0u;
                const int before = rate();
                Rate &failed = rates[step];
                // Held for a good while: only this place was too much. Else the waits grow quickly (3, 12, 48 s ... 5 minutes):
                // a rate that keeps changing is worse to look at than a lower one that stays.
                failed.hold = now - failed.tried < 30.0 ? std::min(failed.hold * 4.0, 300.0) : (now - failed.tried > 45.0 ? 3.0 : failed.hold);
                failed.next = now + failed.hold;
                for (int above = 0; above < step; ++above)
                    rates[above].next = std::max(rates[above].next, failed.next + 3.0);
                const double hold = failed.hold;
                ++step;
                g_extraLower.store(0u); // fewer of them: there may be room again
                std::fprintf(stderr, "[hfps] %d -> %d a second for %.0f s: %u of %u extra pictures late, %u slow frames\n", before, std::max(rate(), 60), hold,
                             missed, planned, slow);
                apply();
            }
            planned = missed = 0;
            windowStart = now;
        }
    } g_governor;

    // ------------------------------------------------------------------------------------------------------
    // Recorder (GS thread)
    // ------------------------------------------------------------------------------------------------------
    constexpr uint32_t kStartStreak = 15u, kMostStreak = 240u, kStopUnpaired = 30u;
    struct Recorder
    {
        uint32_t epoch = 0;
        bool running = false; // the worker has, or was sent, the state the recording starts from
        uint64_t nextId = 1;
        SegmentPtr open;
        std::vector<SegmentPtr> closed; // not handed over yet
        uint32_t lastClosedFbp = ~0u;
        uint64_t lastShownId = 0;
        uint64_t lastTick = ~0ull;
        uint64_t lastDisplay[2] = {};
        uint32_t mainFbp[2] = {~0u, ~0u}; // newest first
        uint32_t captures = 0;
        // Recording, and drawing every picture a second time, only pays while the game shows a new picture every
        // vblank. It starts after `need` such vblanks in a row and stops after half a second without a pair; when
        // that comes soon after a start (this was too much for the PC), the next start waits longer.
        uint32_t streak = 0, need = kStartStreak, unpaired = 0, runFor = 0;

        void newOpen()
        {
            open = std::make_shared<Segment>();
            open->id = nextId++;
        }
        void restart()
        {
            closed.clear();
            newOpen();
            lastClosedFbp = ~0u;
            lastShownId = 0;
            g_unusable.store(0u);
        }
        void close()
        {
            lastClosedFbp = open->fbp;
            closed.push_back(std::move(open));
            newOpen();
        }
        bool isMain(uint32_t fbp) const { return fbp == mainFbp[0] || fbp == mainFbp[1]; }
        // True: the next command starts a new picture.
        bool target(uint32_t fbp)
        {
            if (fbp == open->fbp || !isMain(fbp))
                return false;
            const bool split = open->fbp != ~0u;
            if (split)
                close();
            open->fbp = fbp;
            open->continues = fbp == lastClosedFbp;
            return split;
        }
        Command &add(Command::Kind kind)
        {
            open->commands.emplace_back();
            open->commands.back().kind = kind;
            return open->commands.back();
        }
    } g_rec;

    bool recording() { return g_rec.running && g_rec.epoch == g_epoch.load(std::memory_order_relaxed); }

    void queueJob(Job &&job)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_jobs.push_back(std::move(job));
        }
        g_jobReady.notify_one();
    }

    // ------------------------------------------------------------------------------------------------------
    // Worker
    // ------------------------------------------------------------------------------------------------------
    struct Worker
    {
        GSCpuBackend *backend = nullptr;
        std::vector<uint64_t> vram; // 8-byte aligned storage
        SegmentPtr before;          // the picture drawn last
        uint32_t epoch = 0;
        bool ready = false;
        std::vector<Partner> partners;
        Camera camera; // of the picture before, for what has no partner
        // Matching, moving corners and setting up triangles is spread over a few threads; only the drawing itself has
        // to be in order. On the cores the game uses, they made the extra pictures faster and the game slower, so they
        // take the efficiency cores where there are any, and otherwise only what a CPU with many cores has to spare.
        // PS2X_HFPS_THREADS=<n> overrides the number, PS2X_HFPS_CORES=p keeps them with the game (ab: compareCores()).
        Helpers *helpers = nullptr, *turns[3] = {};
        // A pass over a picture's commands can draw it at several phases at once: the renderer then has a body for each
        // (GSGpuRaster::SetBodies), and each has its list of primitives here.
        static constexpr uint32_t kTogether = GSGpuRaster::kMaxBodies;
        std::vector<GSPreparedPrim> prepared[kTogether];
        std::vector<GSOlderPrim> older; // how those got there that the GPU moves
        std::vector<GSPrimitiveBatch> moved; // the first one's, which the renderer looks at; the others' are gone once prepared
        // A step without extra pictures though nearly all of it was found again is no cut: the log says what stood in the way.
        // PS2X_HFPS_RECORD=<n>: such scenes are recorded, up to n of them (tests; needs PS2X_GS_RECORD_KEY).
        uint32_t refusals = 0, recordings = 0;
        void refused(const MatchStats &st)
        {
            if (!logOn() || st.prims < 64u || st.matched * 10u < st.prims * 9u)
                return;
            if (++refusals <= 400u)
                std::fprintf(stderr, "[hfps:cut] %u of %u found, %u by the camera, moved %.1f pixels, left %.2f (camera %.2f), camera %s: %u of %u corners\n", st.matched, st.prims,
                             st.carried, st.medianMove, st.unmatchedArea, st.carriedArea, st.camera ? "yes" : "no", camera.agree, camera.samples);
            static const uint32_t s_most = [] { const char *e = std::getenv("PS2X_HFPS_RECORD"); return e ? static_cast<uint32_t>(std::clamp(std::atoi(e), 0, 10)) : 0u; }();
            if (recordings < s_most && refusals % 25u == 5u)
            {
                ++recordings;
                gsRequestRecording();
            }
        }
        double prepareMs = 0.0, submitMs = 0.0, otherMs = 0.0, showMs = 0.0, restoreMs = 0.0;
        double onePassNs = 160.0; // for each primitive, when a pass draws one picture
        bool light = false;
        static bool moveOnGpu() // PS2X_HFPS_MOVE=0: each picture's corners are moved here instead
        {
            static const bool s_move = [] { const char *e = std::getenv("PS2X_HFPS_MOVE"); return !e || e[0] != '0'; }();
            return s_move;
        }
        uint32_t together(size_t prims, size_t pictures, double matchMs)
        {
            static const uint32_t s_fixed = [] { const char *e = std::getenv("PS2X_HFPS_TOGETHER"); return e ? static_cast<uint32_t>(std::clamp(std::atoi(e), 1, static_cast<int>(kTogether))) : 0u; }();
            if (s_fixed != 0u)
                return s_fixed;
            if (moveOnGpu())
                return kTogether; // hardly more work than one
            light = matchMs + static_cast<double>(prims * pictures) * onePassNs * 1.0e-6 < (light ? 9.0 : 8.0);
            return light ? 1u : kTogether;
        }

        static Helpers *makeHelpers()
        {
            const char *where = std::getenv("PS2X_HFPS_CORES");
            const std::vector<unsigned long> cores = where && where[0] == 'p' ? std::vector<unsigned long>{} : efficiencyCores();
            uint32_t n = !cores.empty() ? std::min<uint32_t>(static_cast<uint32_t>(cores.size()), 6u) : std::thread::hardware_concurrency() >= 24u ? 3u : 0u;
            if (const char *v = std::getenv("PS2X_HFPS_THREADS"))
                n = static_cast<uint32_t>(std::clamp(std::atoi(v), 0, 8));
            if (logOn())
                std::fprintf(stderr, "[hfps] %u helper threads on %s\n", n, cores.empty() ? "the game's cores" : "the efficiency cores");
            return new Helpers(n, cores);
        }

        bool start()
        {
            if (backend)
                return true;
            vram.assign(4u * 1024u * 1024u / 8u, 0u);
            backend = new GSCpuBackend();
            if (!backend->StartSecondary(reinterpret_cast<uint8_t *>(vram.data()), 4u * 1024u * 1024u))
            {
                delete backend;
                backend = nullptr;
                std::fprintf(stderr, "[hfps] no second GPU renderer: high frame rates are off\n");
                g_broken.store(true);
                return false;
            }
            g_raster.store(backend->SecondaryRaster());
            helpers = makeHelpers(); // like the backend, kept until the process ends
            backend->SecondaryRaster()->parallel = [this](uint32_t count, const std::function<void(uint32_t)> &work) { (*helpers)(count, work); };
            if (compareCores())
            {
                turns[0] = helpers;
                turns[1] = new Helpers(0u, {});
                turns[2] = new Helpers(3u, {});
            }
            return true;
        }

        static const std::vector<const GSPrimitiveBatch *> &primsOf(Segment &s)
        {
            if (s.prims.empty())
            {
                size_t n = 0;
                for (const Command &c : s.commands)
                    n += c.kind == Command::Kind::Prims ? c.prims() : 0u;
                s.prims.reserve(n);
                for (const Command &c : s.commands)
                    if (c.kind == Command::Kind::Prims)
                        for (uint32_t i = 0; i < c.prims(); ++i)
                            s.prims.push_back(c.records() + i);
            }
            return s.prims;
        }

        Picture &picture(Segment &s, const uint32_t (&mainFbp)[2])
        {
            if (!s.picture)
            {
                s.picture = std::make_unique<Picture>();
                makePicture(*s.picture, primsOf(s), mainFbp, *helpers);
            }
            return *s.picture;
        }

        // at: 1 draws the picture as the game sent it; below that, `partners` says where each primitive came from.
        // transfersOnly: just what changes textures, to put them back as they were when the picture began.
        // Where the first of the pictures drawn together has a primitive that the GPU moves.
        float leadAt = 1.0f;
        static const GSPrimitiveBatch *leadPlace(const GSPreparedPrim &p);
        // With `list` the renderer draws one picture for each of its phases.
        void replay(Segment &s, float at, bool transfersOnly) { replay(s, &at, 1u, transfersOnly); }
        void replay(Segment &s, const float *list, uint32_t count, bool transfersOnly)
        {
            const auto begin = Clock::now();
            double waited = 0.0, submitted = 0.0;
            const std::vector<const GSPrimitiveBatch *> &prims = primsOf(s);
            const uint32_t n = transfersOnly ? 0u : static_cast<uint32_t>(prims.size());
            for (uint32_t k = 0; k < count; ++k)
                room(k, n);
            const uint32_t scale = backend->SecondaryRaster()->Scale();
            // One list for all the pictures, and the GPU moves the triangles.
            const bool onGpu = count > 1u && moveOnGpu() && !transfersOnly && *std::max_element(list, list + count) < 1.0f;
            if (onGpu && older.size() < n)
                older.resize(n);
            const bool move = backend->SecondaryRaster()->SetMoving(onGpu ? list : nullptr, prepared[0].data(), older.data()) && onGpu;
            leadAt = list[0];
            Helpers::Batch work(*helpers, pieces(n), [&](uint32_t piece) {
                const uint32_t first = piece * kPiece, last = std::min(n, (piece + 1u) * kPiece);
                const bool between = *std::min_element(list, list + count) < 1.0f; // else nothing was matched
                GSPrimitiveBatch other;
                for (uint32_t i = first; i < last; ++i)
                {
                    const GSPrimitiveBatch &real = *prims[i];
                    const bool blend = between && partners[i].prim && !samePlace(*partners[i].prim, real);
                    const bool carry = between && !partners[i].prim && camera.found && ofTheWorld(s.picture->prims[i]);
                    if (move && !carry)
                    {
                        const GSPrimitiveBatch *const last = i != 0u ? prims[i - 1u] : nullptr;
                        if (!blend)
                            GSCpuBackend::PreparePrim(prepared[0][i], real, last, scale);
                        if (!blend || GSCpuBackend::PrepareMoving(prepared[0][i], older[i], real, *partners[i].prim, partners[i].sameTexels, last, scale))
                        {
                            prepared[0][i].index = i;
                            prepared[0][i].inPlace = blend ? leadPlace : nullptr;
                            continue;
                        }
                    }
                    for (uint32_t k = 0; k < count; ++k)
                    {
                        const float at = list[k];
                        const GSPrimitiveBatch *p = &real;
                        if (at < 1.0f && (blend || carry))
                        {
                            GSPrimitiveBatch &to = k == 0u ? moved[i] : other;
                            if (k <= 1u)
                                to = real;
                            else
                                to.vertices = real.vertices; // the rest is there already
                            if (blend)
                                blendPrim(to, partners[i], at);
                            if (blend || carryBack(to, camera, at))
                                p = &to;
                        }
                        // The state is the same in both copies of a primitive, so the original stands for the one before.
                        GSCpuBackend::PreparePrim(prepared[k][i], *p, i != 0u && k == 0u ? prims[i - 1u] : nullptr, scale);
                        prepared[k][i].index = i;
                    }
                    if (count > 1u)
                        inAll(i, count);
                    if (move)
                        prepared[0][i].prim.hdr[3] |= GSGpuRaster::kEachReady;
                }
            });
            uint32_t index = 0;
            for (const Command &c : s.commands)
            {
                switch (c.kind)
                {
                case Command::Kind::Prims:
                    if (transfersOnly)
                        break;
                    for (const uint32_t end = index + c.prims(); index < end;)
                    {
                        const uint32_t piece = index / kPiece, to = std::min(end, (piece + 1u) * kPiece);
                        const auto t0 = Clock::now();
                        work.wait(piece);
                        const auto t1 = Clock::now();
                        backend->SubmitPrepared(&prepared[0][index], to - index);
                        waited += std::chrono::duration<double, std::milli>(t1 - t0).count();
                        submitted += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
                        index = to;
                    }
                    break;
                case Command::Kind::LoadClut:
                    backend->LoadClut(c.tex0, c.texclut);
                    break;
                case Command::Kind::Transfer:
                    if (c.transfer.direction != 1u) // reading GS memory back is the game's business
                        backend->BeginTransfer(c.transfer);
                    break;
                case Command::Kind::Upload:
                    backend->UploadImage(c.data.data(), static_cast<uint32_t>(c.data.size()));
                    break;
                case Command::Kind::TextureFlush:
                    backend->TextureFlush();
                    break;
                case Command::Kind::Clear:
                    if (!transfersOnly)
                    {
                        GSContext context;
                        std::memcpy(&context, c.data.data(), sizeof(context));
                        (void)backend->ClearFramebuffer(context, c.args[0]);
                    }
                    break;
                case Command::Kind::WriteVram:
                    backend->WriteVram(c.args[0], c.args[1], c.args[2], c.args[3], c.args[4], c.args[5]);
                    break;
                }
            }
            const double all = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
            (transfersOnly ? restoreMs : otherMs) += all - waited - submitted;
            prepareMs += waited;
            submitMs += submitted;
        }

        void room(uint32_t k, size_t n)
        {
            if (prepared[k].size() < n)
                prepared[k].resize(n);
            if (moved.size() < n)
                moved.resize(n);
        }
        // What the renderer's bookkeeping, which goes by the first list, must know of the others.
        void inAll(uint32_t i, uint32_t count)
        {
            GSPreparedPrim &lead = prepared[0][i];
            for (uint32_t k = 1; k < count; ++k)
            {
                const GSPreparedPrim &p = prepared[k][i];
                if (!p.draws)
                    continue;
                if (!lead.drawsAny)
                {
                    lead.prim = p.prim; // of the right kind, but nowhere: only the others draw it
                    lead.prim.box[0] = lead.prim.box[1] = 0, lead.prim.box[2] = lead.prim.box[3] = -1;
                    lead.drawsAny = true;
                    std::memcpy(lead.reach, p.prim.box, sizeof(lead.reach));
                    continue;
                }
                for (uint32_t c = 0; c < 2u; ++c)
                {
                    lead.reach[c] = std::min(lead.reach[c], p.prim.box[c]);
                    lead.reach[c + 2u] = std::max(lead.reach[c + 2u], p.prim.box[c + 2u]);
                }
            }
        }

        static Interval *findLocked(uint64_t tick)
        {
            Interval &i = g_intervals[tick % g_intervals.size()];
            return i.tick == tick ? &i : nullptr;
        }
        static void giveUp(uint64_t tick, char why)
        {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (Interval *i = findLocked(tick))
                {
                    i->planned = false;
                    i->why = why;
                }
            }
            g_changed.notify_all();
        }

        static int pickSlot(uint32_t ringGen)
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            if (ringGen != g_slotGen)
            {
                g_slotGen = ringGen;
                for (SlotUse &s : g_slots)
                    s = SlotUse::Free;
            }
            int found = -1;
            g_changed.wait_for(lock, std::chrono::milliseconds(10), [&] {
                for (uint32_t i = 0; i < kRing && found < 0; ++i)
                    if (g_slots[i] == SlotUse::Free)
                        found = static_cast<int>(i);
                return found >= 0 || g_stop;
            });
            if (found >= 0)
                g_slots[found] = SlotUse::Drawing;
            else
                ++g_report.noSlot;
            return found;
        }

        void show(const Job &job, double phase, uint32_t body)
        {
            const auto t0 = Clock::now();
            gshires::ShareRing ring;
            GSCpuBackend::SecondaryPicture p;
            const bool haveRing = gshires::shareRing(ring);
            const bool ok = haveRing && backend->SecondaryResolve(job.display, ring.width, ring.height, [](uint32_t gen) { return pickSlot(gen); }, p, body);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                Interval *i = findLocked(job.tick);
                Extra *extra = nullptr;
                if (i && i->planned && ok)
                    for (Extra &e : i->extras)
                        if (e.phase == phase && e.slot < 0)
                            extra = &e;
                if (extra)
                {
                    extra->fence = p.fence;
                    extra->width = p.width;
                    extra->height = p.height;
                    extra->ringGen = p.ringGen;
                    extra->slot = p.slot;
                    g_slots[p.slot] = SlotUse::Ready;
                }
                else if (p.slot >= 0)
                    g_slots[p.slot] = SlotUse::Free; // the window has moved on
            }
            g_changed.notify_all();
            showMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        }

        void compare(const Job &job)
        {
            GSSecondaryState mine;
            backend->CopySecondaryState(mine);
            uint32_t pages = 0, firstPage = ~0u;
            for (uint32_t p = 0; p < 512u && job.state.vram.size() == mine.vram.size(); ++p)
                if (std::memcmp(mine.vram.data() + p * 8192u, job.state.vram.data() + p * 8192u, 8192u) != 0)
                {
                    ++pages;
                    firstPage = std::min(firstPage, p);
                }
            const bool clut = mine.clut == job.state.clut;
            const bool same = pages == 0u && clut && mine.vram.size() == job.state.vram.size();
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                ++g_report.checks;
                g_report.checkFailures += same ? 0u : 1u;
            }
            if (!same)
                std::fprintf(stderr, "[hfps] CHECK FAILED at vblank %llu: %u of 512 GS pages differ (first %u), palette memory %s\n",
                             static_cast<unsigned long long>(job.tick), pages, firstPage, clut ? "equal" : "differs");
        }

        // Frame generation: only where everything came from; the presenter makes the picture.
        void trace(Job &job)
        {
            Segment &now = *job.segment;
            const auto t0 = Clock::now();
            if (!helpers)
                helpers = makeHelpers();
            const bool pair = before && before->id + 1u == now.id;
            std::shared_ptr<mokvk::FrameMotion> motion;
            if (!job.phases.empty() && pair)
            {
                Picture &a = picture(*before, job.mainFbp), &b = picture(now, job.mainFbp);
                Camera step; // buildMotion fits its own, for every corner
                const MatchStats st = matchPictures(a, b, 512.0f, 448.0f, partners, step, *helpers);
                const auto t1 = Clock::now();
                motion = std::make_shared<mokvk::FrameMotion>();
                const uint64_t dispfb = (job.display.pmode & 2u) ? job.display.dispfb2 : job.display.dispfb1;
                const mokfg::BuildStats bs = mokfg::buildMotion(*motion, b, partners, st, job.mainFbp, 512.0f, 448.0f, float(dispfb >> 32 & 0x7FFu), float(dispfb >> 43 & 0x7FFu));
                g_unusable.store(motion->usable ? 0u : g_unusable.load() + 1u);
                static const bool s_each = envOn("PS2X_FRAME_GEN_LOG");
                if (s_each)
                    std::fprintf(stderr, "[fg] vblank %llu: %u of %u found, move %.1f, unmatched area %.2f, camera %.2f (%u by camera), 2D %u + %u moving, refused %u\n",
                                 static_cast<unsigned long long>(job.tick), st.matched, st.prims, st.medianMove, st.unmatchedArea, bs.inliers, bs.byCamera, bs.hud, bs.moving2d, bs.refused);
                std::lock_guard<std::mutex> lock(g_mutex);
                g_report.matchMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
                g_report.motionMs += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
                ++g_report.pairs;
                g_report.cuts += motion->usable ? 0u : 1u;
                g_report.prims += st.prims;
                g_report.matched += st.matched;
                ++g_report.motions;
                g_report.fitted += bs.byCamera;
                g_report.unknown += bs.unknown;
                g_report.inliers += bs.inliers;
            }
            before = job.segment;
            if (job.phases.empty())
                return;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (Interval *i = findLocked(job.tick))
                {
                    i->motion = motion;
                    i->planned = i->planned && motion;
                }
            }
            g_changed.notify_all();
        }

        void draw(Job &job)
        {
            GSGpuRaster &raster = *g_raster.load();
            if (raster.Scale() != job.scale && raster.HiResShadersReady() && raster.SetScale(job.scale) != job.scale)
            {
                std::fprintf(stderr, "[hfps] the second renderer cannot have %ux resolution: no extra pictures at it\n", job.scale);
                g_failedScale.store(job.scale);
                g_epoch.fetch_add(1u);
                giveUp(job.tick, 's');
                return;
            }
            raster.SetAniso(job.aniso);
            if (turns[0])
                helpers = turns[g_coresTurn.load() % 3u];

            Segment &now = *job.segment;
            double matchMs = 0.0;
            bool extras = !job.phases.empty() && before && before->id + 1u == now.id && raster.Scale() == job.scale;
            if (extras)
            {
                const auto t0 = Clock::now();
                Picture &a = picture(*before, job.mainFbp), &b = picture(now, job.mainFbp);
                const MatchStats st = matchPictures(a, b, 512.0f, 448.0f, partners, camera, *helpers);
                extras = st.usable;
                if (!st.usable)
                    refused(st);
                matchMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                std::lock_guard<std::mutex> lock(g_mutex);
                g_report.matchMs += matchMs;
                ++g_report.pairs;
                g_report.cuts += st.usable ? 0u : 1u;
                g_unusable.store(st.usable ? 0u : g_unusable.load() + 1u);
                if (st.usable)
                {
                    g_report.prims += st.prims;
                    g_report.matched += st.matched;
                    g_report.worstUnmatched = std::max(g_report.worstUnmatched, st.unmatchedArea);
                    g_report.withCamera += st.camera ? 1u : 0u;
                    g_report.carriedArea += st.carriedArea;
                }
            }
            if (!job.phases.empty() && !extras)
                giveUp(job.tick, job.phases.empty() || !before || before->id + 1u != now.id ? 'w' : raster.Scale() != job.scale ? 's' : 'm');

            const auto t0 = Clock::now();
            uint32_t replays = 0, passes = 0;
            prepareMs = submitMs = otherMs = showMs = restoreMs = 0.0;
            GSPreparedPrim const *lists[kTogether - 1u] = {};
            if (!extras)
            {
                raster.SetBodies(1u, lists);
                ++passes;
                replay(now, 1.0f, false); // keeps this renderer's textures and off-screen pictures up to date
                raster.Flush();
                ++replays;
            }
            else
                for (size_t next = 0, prims = primsOf(now).size(), most = together(prims, job.phases.size(), matchMs); next < job.phases.size();)
                {
                    const auto pass = Clock::now();
                    if (replays > 0u)
                    {
                        // Behind: what is still missing would be shown too late to matter.
                        std::unique_lock<std::mutex> lock(g_mutex);
                        const bool overtaken = g_jobs.size() > 1u || epoch != g_epoch.load();
                        lock.unlock();
                        if (overtaken)
                            break;
                        // This picture may begin with textures that it replaces further on: put them back first.
                        replay(*before, 1.0f, true);
                    }
                    const uint32_t want = static_cast<uint32_t>(std::min(most, job.phases.size() - next));
                    for (uint32_t k = 1; k < want; ++k)
                    {
                        room(k, prims);
                        lists[k - 1u] = prepared[k].data();
                    }
                    const uint32_t count = raster.SetBodies(want, lists);
                    float at[kTogether] = {};
                    for (uint32_t k = 0; k < count; ++k)
                        at[k] = static_cast<float>(job.phases[next + k]);
                    replay(now, at, count, false);
                    for (uint32_t k = 0; k < count; ++k)
                        show(job, job.phases[next + k], k);
                    if (count == 1u && prims > 1000u)
                        onePassNs += (std::chrono::duration<double, std::nano>(Clock::now() - pass).count() / static_cast<double>(prims) - onePassNs) * 0.1;
                    next += count;
                    replays += count;
                    ++passes;
                }
            const GSGpuRaster::Load load = raster.TakeLoad();
            if (extras && replays > 0u)
            {
                const float ms = static_cast<float>((load.nativeMs + load.sharpMs) / replays * job.phases.size()), old = g_extraGpuMs.load();
                g_extraGpuMs.store(g_extraGpuScale.load() == job.scale && old > 0.0f ? old + (ms - old) * 0.2f : ms);
                g_extraGpuScale.store(job.scale);
            }
            before = job.segment;
            std::lock_guard<std::mutex> lock(g_mutex);
            g_report.replays += replays;
            g_report.passes += passes;
            g_report.prepareMs += prepareMs;
            g_report.submitMs += submitMs;
            g_report.otherMs += otherMs;
            g_report.showMs += showMs;
            g_report.restoreMs += restoreMs;
            g_report.replayMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            g_report.nativeGpuMs += load.nativeMs;
            g_report.sharpGpuMs += load.sharpMs;
            g_report.waitMs += load.waitMs;
        }

        void run()
        {
#if defined(_WIN32)
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // the game's own frames come first
#endif
            // Now, not at the first picture: it takes long enough for the queue to overflow.
            try
            {
                if (!g_generating.load())
                    start();
            }
            catch (const std::exception &e)
            {
                std::fprintf(stderr, "[hfps] %s: high frame rates are off\n", e.what());
                g_broken.store(true);
            }
            for (;;)
            {
                Job job;
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_jobReady.wait(lock, [] { return g_stop || !g_jobs.empty(); });
                    if (g_stop)
                        return;
                    job = std::move(g_jobs.front());
                    g_jobs.pop_front();
                }
                try
                {
                    if (job.kind == Job::Kind::Prepare)
                    {
                        start();
                        continue;
                    }
                    if (job.epoch != g_epoch.load())
                    {
                        ready = false;
                        before.reset();
                        continue;
                    }
                    if (job.kind == Job::Kind::State)
                    {
                        before.reset();
                        const bool generating = g_generating.load();
                        ready = generating || start();
                        epoch = job.epoch;
                        if (ready && !generating)
                            backend->LoadSecondaryState(job.state);
                    }
                    else if (ready && epoch == job.epoch)
                    {
                        if (job.kind == Job::Kind::Compare)
                        {
                            compare(job);
                            backend->LoadSecondaryState(job.state);
                        }
                        else if (g_generating.load())
                            trace(job);
                        else
                            draw(job);
                    }
                }
                catch (const std::exception &e)
                {
                    std::fprintf(stderr, "[hfps] %s: high frame rates are off\n", e.what());
                    g_broken.store(true);
                    ready = false;
                }
            }
        }
    };
    Worker &g_workerState = *new Worker; // never destroyed, as above
    const GSPrimitiveBatch *Worker::leadPlace(const GSPreparedPrim &p)
    {
        Worker &w = g_workerState;
        GSPrimitiveBatch &to = w.moved[p.index];
        to = *p.batch;
        blendPrim(to, w.partners[p.index], w.leadAt);
        return &to;
    }
    void workerMain() { g_workerState.run(); }
}

// ----------------------------------------------------------------------------------------------------------
// Settings
// ----------------------------------------------------------------------------------------------------------
void setTarget(int hz) { g_target.store(hz); }
void setCanLowerResolution(bool can) { g_canLower.store(can); }
bool takeLowerResolution() { return g_lowerWanted.exchange(false); }
void gpuBehind() { g_gpuBehind.store(true); }
bool holdsEasily() { return g_easy.load(); }
bool roomForScale(uint32_t real)
{
    if (g_generating.load())
        return true;
    const float ms = g_extraGpuMs.load();
    return ms > 0.0f && mokauto::costAt(ms, g_extraGpuScale.load(), extraFloor(real)) < kGpuRoom;
}
void scaleGoesUp(uint32_t real) { g_extraLower.store(real - extraFloor(real)); }
int currentRate() { return g_generating.load() ? 0 : g_rate.load(); }
void setFrameGeneration(bool on) { g_fgWanted.store(on); }
bool frameGeneration() { return g_fgWanted.load(); }
bool generating() { return g_generating.load() && g_rate.load() != 0; }
const char *frameGenerationBlocked()
{
    if (!g_window.load() || !g_supported.load())
        return "NEEDS THE VULKAN RENDERER";
    if (const char *why = g_fgBlocked.load())
        return why;
    static const bool s_force = envOn("PS2X_HFPS_FORCE");
    const int refresh = g_refresh.load();
    return !s_force && refresh > 0 && refresh < 118 ? "NEEDS A 120 HZ DISPLAY OR MORE" : nullptr;
}
void setGenerator(Generator *generator)
{
    g_generator = generator;
    g_fgBlocked.store(generator ? generator->blocked() : "NEEDS THE VULKAN RENDERER");
}
bool supported() { return g_supported.load(); }
void setSupported(bool gpuRenderer)
{
    g_supported.store(gpuRenderer);
    g_gameReady.store(gpuRenderer);
}
bool selected() { return fgWanted() || g_target.load() > 60 || g_target.load() == kDisplayRate || wantedRate() != 0; }
void setDisplay(int refreshHz, void *window)
{
    g_refresh.store(refreshHz);
#if defined(_WIN32)
    g_monitor.store(window ? MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST) : nullptr);
#else
    (void)window;
#endif
}
double shownPerSecond() { return g_shown.load(); }
void noteLatched(uint64_t tick) { g_latchedTick.store(tick); }

// ----------------------------------------------------------------------------------------------------------
// GS thread
// ----------------------------------------------------------------------------------------------------------
bool tapping() { return g_rate.load(std::memory_order_relaxed) != 0 || g_rec.running; }

void tapPrims(std::vector<uint8_t> &&records)
{
    if (!recording())
        return;
    const uint32_t n = static_cast<uint32_t>(records.size() / kPrimBytes);
    uint32_t from = 0u;
    const auto keep = [&](uint32_t to) {
        if (to == from)
            return;
        std::vector<uint8_t> &data = g_rec.add(Command::Kind::Prims).data;
        if (from == 0u && to == n)
            data = std::move(records);
        else
            data.assign(records.begin() + size_t(from) * kPrimBytes, records.begin() + size_t(to) * kPrimBytes);
        from = to;
    };
    const GSPrimitiveBatch *prims = reinterpret_cast<const GSPrimitiveBatch *>(records.data());
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t fbp = prims[i].state.context.frame.fbp;
        if (fbp == g_rec.open->fbp || !g_rec.isMain(fbp))
            continue;
        if (g_rec.open->fbp != ~0u) // a new picture: what came before it belongs to the old one
            keep(i);
        g_rec.target(fbp);
    }
    keep(n);
}

void tapPrim(const GSPrimitiveBatch &batch)
{
    if (!recording())
        return;
    g_rec.target(batch.state.context.frame.fbp);
    std::vector<Command> &commands = g_rec.open->commands;
    if (commands.empty() || commands.back().kind != Command::Kind::Prims || commands.back().prims() >= 256u)
        g_rec.add(Command::Kind::Prims).data.reserve(16u * kPrimBytes);
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&batch);
    std::vector<uint8_t> &data = commands.back().data;
    data.insert(data.end(), bytes, bytes + kPrimBytes);
}

void tapLoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!recording())
        return;
    Command &c = g_rec.add(Command::Kind::LoadClut);
    c.tex0 = tex0;
    c.texclut = texclut;
}
void tapTransfer(const GSTransferCommand &command)
{
    if (recording())
        g_rec.add(Command::Kind::Transfer).transfer = command;
}
void tapUpload(std::vector<uint8_t> &&bytes)
{
    if (recording() && !g_generating.load(std::memory_order_relaxed))
        g_rec.add(Command::Kind::Upload).data = std::move(bytes);
}
void tapTextureFlush()
{
    if (recording())
        g_rec.add(Command::Kind::TextureFlush);
}
void tapClear(const GSContext &context, uint32_t rgba)
{
    if (!recording())
        return;
    g_rec.target(context.frame.fbp);
    Command &c = g_rec.add(Command::Kind::Clear);
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&context);
    c.data.assign(bytes, bytes + sizeof(context));
    c.args[0] = rgba;
}
void tapWriteVram(const uint32_t (&args)[6])
{
    if (recording())
        std::memcpy(g_rec.add(Command::Kind::WriteVram).args, args, sizeof(args));
}

bool tapCapture(const GSPresentationRequest &display, uint32_t scale, uint32_t aniso)
{
    Recorder &r = g_rec;
    const int rate = g_rate.load();
    const uint32_t epoch = g_epoch.load();
    // At the PS2's own resolution the window gets its pictures from the CPU: there is no ring to add to.
    if (rate == 0 || scale < 2u || g_broken.load() || scale == g_failedScale.load())
    {
        r.running = false;
        r.closed.clear();
        r.open.reset();
        r.streak = 0u;
        return false;
    }
    const uint32_t shownFbp = static_cast<uint32_t>(((display.pmode & 2u) ? display.dispfb2 : display.dispfb1) & 0x1FFu);
    const uint64_t tick = display.vsyncTick;
    const bool next = r.lastTick != ~0ull && tick == r.lastTick + 1u;
    const uint64_t skipped = r.lastTick != ~0ull && tick > r.lastTick ? tick - r.lastTick - 1u : 0u;
    r.lastTick = tick;
    r.streak = next && shownFbp != r.mainFbp[0] ? r.streak + 1u : 0u;
    if (shownFbp != r.mainFbp[0])
    {
        r.mainFbp[1] = r.mainFbp[0];
        r.mainFbp[0] = shownFbp;
    }
    const uint64_t shownDisplay = (display.pmode & 2u) ? display.display2 : display.display1;
    g_captureTick.store(tick);
    ++r.captures;

    if (r.running && (r.epoch != epoch || ((r.unpaired > kStopUnpaired || g_unusable.load() > 2u * kStopUnpaired) && !checkMode())))
    {
        r.running = false;
        r.closed.clear();
        r.open.reset();
        r.streak = 0u;
        r.need = r.runFor < 180u ? std::min(r.need * 2u, kMostStreak) : kStartStreak;
    }
    if (!r.running && g_generating.load() && !checkMode())
    {
        if (r.streak >= r.need)
            giveState({}); // nothing is drawn again: no state needed
        return false;
    }
    if (!r.running)
        return g_raster.load() && (r.streak >= r.need || checkMode()); // giveState starts the recording
    ++r.runFor;

    bool compare = false;
    if (checkMode() && r.captures % 60u == 0u)
    {
        if (!r.open->commands.empty())
            r.close();
        compare = true;
    }
    else if (r.open->fbp == shownFbp)
        r.close(); // on screen, so complete

    size_t shown = r.closed.size();
    for (size_t i = r.closed.size(); i-- > 0u && shown == r.closed.size();)
        if (r.closed[i]->fbp == shownFbp)
            shown = i;

    const auto makeJob = [&](const SegmentPtr &segment) {
        Job job;
        job.epoch = epoch;
        job.segment = segment;
        job.tick = tick;
        job.display = display;
        job.mainFbp[0] = r.mainFbp[0];
        job.mainFbp[1] = r.mainFbp[1];
        const uint32_t was = g_realScale.exchange(scale);
        if (was > 1u && scale > was && !g_generating.load())
            g_extraLower.fetch_add(scale - was); // one thing at a time: the extra pictures keep their resolution for now
        job.scale = extraScale(scale);
        job.aniso = aniso;
        return job;
    };

    // Two pictures of consecutive vblanks, drawn one straight after the other, in turn into the two buffers.
    bool fresh = false;
    std::vector<double> phases;
    bool startsReal = true;
    if (shown < r.closed.size())
    {
        const Segment &s = *r.closed[shown];
        fresh = true;
        if (next && !compare && !checkMode() && !s.continues && s.id == r.lastShownId + 1u && shownDisplay == r.lastDisplay[0] && display.pmode == r.lastDisplay[1])
        {
            Grid grid;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                grid = g_grid;
            }
            if (g_generating.load())
                phases = {0.5}; // the only place FSR makes a picture for; both real ones are shown
            else
                phases = grid.valid ? phasesOnGrid(grid, tick, rate, startsReal) : phasesByClock(tick, rate, startsReal);
        }
        r.lastShownId = s.id;
    }
    r.unpaired = phases.empty() ? r.unpaired + 1u : 0u;
    if (skipped != 0u)
        g_slowVblanks.fetch_add(static_cast<uint32_t>(std::min<uint64_t>(skipped, 10u)));
    else if (next && !fresh && r.lastShownId != 0u)
        g_slowVblanks.fetch_add(1u); // the same picture for another vblank

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_report.captures;
        Interval &i = g_intervals[tick % g_intervals.size()];
        freeExtrasLocked(i);
        i = Interval{};
        i.tick = tick;
        i.planned = !phases.empty();
        i.startsReal = startsReal || phases.empty();
        for (const double p : phases)
        {
            Extra e;
            e.phase = p;
            i.extras.push_back(e);
        }
        if (g_jobs.size() > 6u)
        {
            // The worker is pictures behind: start over from the game's state rather than catch up.
            g_jobs.clear();
            i.planned = false;
            i.why = 'q';
            g_epoch.fetch_add(1u);
        }
    }

    const size_t hand = compare ? r.closed.size() : (shown < r.closed.size() ? shown + 1u : 0u);
    for (size_t i = 0; i < hand; ++i)
    {
        Job job = makeJob(r.closed[i]);
        if (i == shown)
            job.phases = std::move(phases);
        queueJob(std::move(job));
    }
    r.closed.erase(r.closed.begin(), r.closed.begin() + static_cast<std::ptrdiff_t>(hand));
    if (r.closed.size() > 4u) // pictures drawn but never shown
        g_epoch.fetch_add(1u);

    r.lastDisplay[0] = shownDisplay;
    r.lastDisplay[1] = display.pmode;
    return compare;
}

void giveState(GSSecondaryState &&state)
{
    Recorder &r = g_rec;
    Job job;
    job.kind = r.running ? Job::Kind::Compare : Job::Kind::State;
    job.epoch = g_epoch.load();
    job.tick = g_captureTick.load();
    job.state = std::move(state);
    if (!r.running)
    {
        r.restart();
        r.epoch = job.epoch;
        r.unpaired = r.runFor = 0u;
        r.running = true;
    }
    queueJob(std::move(job));
}

// ----------------------------------------------------------------------------------------------------------
// Window thread
// ----------------------------------------------------------------------------------------------------------
namespace
{
    // The game's ring and the second renderer's, shown to the presenter as one ring of ten.
    class Source final : public mokvk::ISharedFrameSource
    {
    public:
        enum class Next : uint8_t
        {
            Keep,   // the picture on screen
            Native, // none: the PS2-resolution picture
            Slot,
        };

        bool shareRing(mokvk::SharedRing &out) override
        {
            gshires::ShareRing game;
            if (!gshires::shareRing(game))
                return false;
            // The presenter lets go of the picture on screen when the ring changes. So it only changes for a picture
            // that needs the new one; until then the presenter's own copy of the old ring stays good.
            if (m_have && (m_next != Next::Slot || m_picture.ringGen == wantedGen()))
            {
                out = m_ring;
                return true;
            }
            GSGpuRaster::ShareInfo extra;
            GSGpuRaster *raster = g_raster.load();
            const bool both = raster && raster->GetShareInfo(extra) && !extra.vulkanOwner == !game.vulkanOwner && extra.width == game.width && extra.height == game.height;
            const Gens now{game.generation, both ? extra.generation : 0u};
            if (m_gens.empty() || !(m_gens.back().first == now.first && m_gens.back().second == now.second))
            {
                m_gens.push_back(now);
                if (m_gens.size() > 64u)
                {
                    m_gens.erase(m_gens.begin());
                    ++m_firstGen;
                }
            }
            out.generation = mergedGen();
            out.width = game.width;
            out.height = game.height;
            out.count = both ? kRing * 2u : kRing;
            out.vulkanOwner[0] = game.vulkanOwner;
            if (both)
                out.vulkanOwner[1] = extra.vulkanOwner;
            for (uint32_t i = 0; i < kRing; ++i)
            {
                out.handles[i] = game.handles[i];
                if (both)
                    out.handles[kRing + i] = extra.handles[i];
            }
            m_ring = out;
            m_have = true;
            return true;
        }

        int takeLatchedSlot(mokvk::SharedFrame &out) override
        {
            const Next next = m_next;
            m_next = Next::Keep;
            if (next == Next::Native)
                return -1;
            if (next == Next::Keep || m_gens.empty())
                return 0;
            if (m_picture.ringGen != wantedGen()) // its ring was made again
            {
                giveBack(m_picture.slot, m_picture.ringGen);
                return 0;
            }
            out = m_picture;
            out.ringGen = mergedGen();
            return 1;
        }
        bool waitSlot(const mokvk::SharedFrame &f, uint32_t ms) override
        {
            if (f.slot < static_cast<int>(kRing))
                return gshires::waitSlot(f.fence, ms);
            GSGpuRaster *raster = g_raster.load();
            return raster && raster->WaitFence(f.fence, ms);
        }
        void releaseSlot(int slot, uint32_t gen) override
        {
            const uint32_t at = (gen & 0x7FFFFFFFu) - m_firstGen;
            if (slot >= 0 && at < m_gens.size())
                giveBack(slot, slot >= static_cast<int>(kRing) ? m_gens[at].second : m_gens[at].first);
        }

        static void giveBack(int slot, uint32_t ringGen)
        {
            if (slot < static_cast<int>(kRing))
            {
                gshires::releaseSlot(slot, ringGen);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (ringGen == g_slotGen)
                    g_slots[slot - static_cast<int>(kRing)] = SlotUse::Free;
            }
            g_changed.notify_all();
        }

        // What the next drawHiRes takes. A picture the presenter never took goes back.
        void set(Next next, const mokvk::SharedFrame &picture = {})
        {
            if (m_next == Next::Slot)
                giveBack(m_picture.slot, m_picture.ringGen);
            m_next = next;
            m_picture = picture;
        }
        // `f` as the presenter knows it; false: its ring is not the one the presenter has.
        bool asHandedOut(mokvk::SharedFrame &f) const
        {
            if (!m_have || m_gens.empty() || f.ringGen != m_gens.back().first || m_ring.generation != mergedGen())
                return false;
            f.ringGen = mergedGen();
            return true;
        }
        void forgetRing() // the presenter has gone, and its copy of the ring with it
        {
            m_have = false;
            m_ring = mokvk::SharedRing{};
        }

    private:
        struct Gens
        {
            uint32_t first, second;
        };
        // The generation the ring last handed out has for the picture to be shown.
        uint32_t wantedGen() const { return m_picture.slot >= static_cast<int>(kRing) ? m_gens.back().second : m_gens.back().first; }
        uint32_t mergedGen() const { return 0x80000000u | (m_firstGen + static_cast<uint32_t>(m_gens.size()) - 1u); }

        std::vector<Gens> m_gens; // every pair of ring generations handed out, oldest first
        uint32_t m_firstGen = 1u;
        Next m_next = Next::Keep;
        mokvk::SharedFrame m_picture; // ringGen: of its own ring, not the merged one
        mokvk::SharedRing m_ring;     // as last handed out (m_have)
        bool m_have = false;
    };
    Source &g_source = *new Source; // never destroyed: it may hold pictures of a renderer that has gone

    // ---- The display's refreshes ----
    // A thread that waits for them, on the monitor the window is on, while a rate above 60 is on.
    struct RefreshWatch
    {
        std::atomic<bool> stop{false};
        std::mutex mutex;
        RefreshFit fit;
        double last = 0.0;
        void *monitor = nullptr;
    };
    std::shared_ptr<RefreshWatch> g_watch; // window thread; the thread keeps its own reference and ends by itself

#if defined(_WIN32)
    IDXGIOutput *outputOf(void *monitor)
    {
        using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
        static const HMODULE dll = LoadLibraryW(L"dxgi.dll");
        const CreateFactory create = dll ? reinterpret_cast<CreateFactory>(GetProcAddress(dll, "CreateDXGIFactory1")) : nullptr;
        IDXGIFactory1 *factory = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
            return nullptr;
        IDXGIOutput *found = nullptr;
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT a = 0; !found && factory->EnumAdapters1(a, &adapter) == S_OK; ++a)
        {
            IDXGIOutput *output = nullptr;
            for (UINT o = 0; !found && adapter->EnumOutputs(o, &output) == S_OK; ++o)
            {
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor)
                    found = output;
                else
                    output->Release();
            }
            adapter->Release();
        }
        factory->Release();
        return found;
    }

    void watchRefreshes(std::shared_ptr<RefreshWatch> w)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); // it only takes times
        IDXGIOutput *output = outputOf(w->monitor);
        while (output && !w->stop.load())
        {
            const double before = secondsNow();
            const HRESULT hr = output->WaitForVBlank();
            const double now = secondsNow();
            if (FAILED(hr) || now - before < 0.0002) // the display sleeps or was taken away
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(FAILED(hr) ? 100 : 1));
                continue;
            }
            std::lock_guard<std::mutex> lock(w->mutex);
            w->fit.add(now);
            w->last = now;
        }
        if (output)
            output->Release();
    }
#endif

    void stopWatch()
    {
        if (g_watch)
            g_watch->stop.store(true);
        g_watch.reset();
    }
    // The refreshes as known now; not valid while they are not, or do not come at even times (variable refresh).
    Refresh refreshNow()
    {
#if defined(_WIN32)
        void *const monitor = g_monitor.load();
        if (!g_watch || g_watch->monitor != monitor)
        {
            stopWatch();
            if (!monitor)
                return {};
            g_watch = std::make_shared<RefreshWatch>();
            g_watch->monitor = monitor;
            std::thread(watchRefreshes, g_watch).detach();
        }
        std::lock_guard<std::mutex> lock(g_watch->mutex);
        if (secondsNow() - g_watch->last < 0.5)
            return g_watch->fit.get();
#endif
        return {};
    }

    struct Loop
    {
        double start = 0.0;    // when this interval's first picture is presented; the others follow from it
        double interval = kVblank;
        double wake = 0.0;     // when the pass was to begin: `prep` before `start`, for what the window does before
        double prep = 0.002;
        uint64_t expected = 0; // vblank the next pass should find
        Refresh refresh;
        Grid grid;
        uint32_t blocked = 0;  // of the last 16 presents, a bit each: waited for the display
        uint32_t skip = 0; // extra pictures to leave out: the display is that far behind
        uint64_t lastFence = 0; // of the last real picture shown, to tell a repeated one
        int lastSlot = -1;
        bool held = false;
        mokvk::SharedFrame real; // the newest real picture, shown at the start of the next pass
        bool hasSpare = false;
        mokvk::SharedFrame spare; // a real picture this rate passes over, in case the extra one after it is missing
        uint64_t tick = ~0ull;
        std::vector<double> phases;
        size_t at = 0;
        bool generated = false;    // the picture asked for last is the generator's
        uint32_t unusableRun = 0;
        bool shownAny = false;
        uint32_t shown = 0, extrasShown = 0, realShown = 0, extrasMissed = 0;
        double logAt = 0.0, logDelay = 0.0; // the line every ten seconds, for reports of players
        uint32_t logShown = 0, logLate = 0;
        double secondStart = 0.0, reportStart = 0.0;
        uint32_t second = 0;
        // Extra pictures not shown and not late, by reason, for the log: every one must be accounted for.
        struct Lost
        {
            uint32_t noInterval = 0, notPlanned = 0, gaveUp = 0, skipped = 0, taken = 0, repeated = 0, jumps = 0, unseen = 0, passes = 0, nothingNew = 0;
            std::string why;
        } lost;
        uint64_t before = ~0ull, newest = ~0ull; // the intervals shown last, for the log
        double realAt = -1.0, spareAt = -1.0; // the vblank `real` and `spare` belong to
        double shownAt = -1.0;                // where the picture shown last lies, in vblanks: this must never go back
        uint32_t wentBack = 0;
    } g_loop;

    void sleepUntil(double when)
    {
#if defined(_WIN32)
        // To about half a millisecond without burning the CPU, then to the point.
        static const HANDLE s_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const double wait = when - secondsNow() - 0.0006;
        if (s_timer && wait > 0.0003)
        {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(wait * 1.0e7);
            if (SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(s_timer, 1000);
        }
#endif
        for (;;)
        {
            const double left = when - secondsNow();
            if (left <= 0.0)
                return;
            if (left > 0.002)
                std::this_thread::sleep_for(std::chrono::duration<double>(left - 0.0015));
            else
                std::this_thread::yield();
        }
    }

    // Measures the display and lays the vblanks out on its refreshes. A layout is kept until the display's rate has moved
    // away from it: every new one is a small jump.
    void updateGrid()
    {
        Loop &l = g_loop;
        l.refresh = refreshNow();
        const int rate = g_governor.wanted;
        bool valid = l.refresh.valid && rate * l.refresh.period < 1.03; // faster than the display (tests): by the clock
        if (valid)
        {
            const double q = refreshesPerVblank(l.refresh.period, kVblank);
            if (l.grid.valid && std::fabs(l.grid.perVblank - q) < 0.002 * q)
                return;
            l.grid = Grid{true, q, l.expected};
            std::fprintf(stderr, "[hfps] display refreshes every %.4f ms (%.2f Hz), %.3f refreshes per vblank\n", l.refresh.period * 1000.0, 1.0 / l.refresh.period, q);
        }
        else if (!l.grid.valid)
            return;
        else
            l.grid = Grid{};
        l.interval = l.grid.valid ? l.grid.perVblank * l.refresh.period : kVblank;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_grid = l.grid;
    }
    double aligned(double t, uint64_t tick)
    {
        const Loop &l = g_loop;
        return l.grid.valid ? alignToGrid(l.grid, l.refresh, tick, t, presentAhead(l.refresh)) : t;
    }
    double alignedAfter(double t, uint64_t tick)
    {
        const double a = aligned(t, tick);
        return a < t - 0.0005 ? a + g_loop.refresh.period : a;
    }
    // How far behind its place a pass may be and still keep it. The last extra picture can come just before the next
    // interval begins; that one's first picture is then a refresh later.
    // PS2X_HFPS_TRACE=1: the steps of every pass that ends too late for the next one, in ms since the time it was to wake.
    struct Mark
    {
        const char *what;
        double at, a, b, c, d, reset, take, record, ran, image;
    };
    Mark g_marks[48];
    size_t g_markCount = 0;
    bool tracing()
    {
        static const bool on = std::getenv("PS2X_HFPS_TRACE") != nullptr;
        return on;
    }
    void printMarks(double now, double next)
    {
        const Loop &l = g_loop;
        std::string s;
        char part[240];
        for (size_t i = 0; i < g_markCount; ++i)
        {
            const Mark &m = g_marks[i];
            std::snprintf(part, sizeof(part), " | %s %.1f", m.what, (m.at - l.wake) * 1000.0);
            s += part;
            if (m.d > 0.3)
            {
                std::snprintf(part, sizeof(part), " (earlier picture %.1f of it display %.1f, reset %.1f, take %.1f, this one %.1f, record %.1f, sending %.1f, all %.1f, ran %.1f)", m.a, m.image, m.reset, m.take, m.b, m.record, m.c, m.d, m.ran);
                s += part;
            }
        }
        std::fprintf(stderr, "[hfps:late] tick %llu ends at %.1f, next due %.1f, prep %.1f, first due %.1f, %u extras%s\n", static_cast<unsigned long long>(l.tick),
                     (now - l.wake) * 1000.0, (next - l.wake) * 1000.0, l.prep * 1000.0, (l.start - l.wake) * 1000.0, static_cast<uint32_t>(l.phases.size()), s.c_str());
    }
    double leeway() { return g_loop.grid.valid ? std::max(0.002, g_loop.refresh.period * 0.9) : 0.002; }

    // Every picture shown is noted here. One that lies before the last one is seen as the whole screen flickering.
    // PS2X_PICTURE_LOG=<file>: a line for each picture: seconds, kind, place in vblanks, slot, size, waited for the display (ms).
    struct ShownPicture
    {
        double when, at;
        char kind; // r real, e redrawn, g generated
        int slot;
        uint32_t width, height;
    };
    std::vector<ShownPicture> g_shownPictures; // window thread; written out with the report every 5 seconds
    const char *pictureLog()
    {
        static const char *const file = std::getenv("PS2X_PICTURE_LOG");
        return file;
    }
    void noteShown(char kind, double at, const mokvk::SharedFrame &picture)
    {
        Loop &l = g_loop;
        const bool back = at < l.shownAt - 1.0e-6 && l.shownAt - at < 8.0; // further back: a loaded state
        l.wentBack += back ? 1u : 0u;
        l.shownAt = at;
        if (pictureLog() && g_shownPictures.size() < 4096u)
            g_shownPictures.push_back({secondsNow(), at, kind, picture.slot, picture.width, picture.height});
    }
    void writeShown()
    {
        if (g_shownPictures.empty())
            return;
        if (std::FILE *f = std::fopen(pictureLog(), "a"))
        {
            double last = -1.0;
            for (const ShownPicture &p : g_shownPictures)
            {
                std::fprintf(f, "%.5f %c %.3f slot %d %ux%u%s\n", p.when, p.kind, p.at, p.slot, p.width, p.height, p.at < last - 1.0e-6 ? " BACK" : "");
                last = p.at;
            }
            std::fclose(f);
        }
        g_shownPictures.clear();
    }

    void report(double now)
    {
        Loop &l = g_loop;
        if (l.secondStart == 0.0)
            l.secondStart = l.reportStart = now;
        if (now - l.secondStart >= 1.0)
        {
            g_shown.store(g_rate.load() ? l.second / (now - l.secondStart) : 0.0);
            l.second = 0u;
            l.secondStart = now;
        }
        const double span = now - l.reportStart;
        if (span < 5.0)
            return;
        Report r;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            std::swap(r, g_report);
        }
        if ((logOn() || checkMode()) && (g_rate.load() || r.replays || r.motions))
        {
            std::fprintf(stderr, "[hfps] not shown: no interval %u, not planned %u, given up %u, left out %u, slot taken %u, never looked at %u (%s) | passes %u, nothing new %u, vblank repeated %u, other than expected %u, went back %u\n",
                         l.lost.noInterval, l.lost.notPlanned, l.lost.gaveUp, l.lost.skipped, l.lost.taken, l.lost.unseen, l.lost.why.c_str(), l.lost.passes, l.lost.nothingNew, l.lost.repeated, l.lost.jumps, l.wentBack);
            l.wentBack = 0u;
            l.lost = {};
            const double replays = std::max(1u, r.replays), pairs = std::max(1u, r.pairs);
            std::fprintf(stderr,
                         "[hfps] shown/s %.1f (real %.1f, extra %.1f, late %.1f) | rate %d, vblanks/s %.1f, pairs/s %.1f, not blended %u | found again %.2f%%, "
                         "worst area left %.2f, camera %u%%, moved with it %.2f a picture | ms: match %.2f, per replay cpu %.2f, gpu %.2f + %.2f, waited %.2f | no slot %u\n",
                         l.shown / span, l.realShown / span, l.extrasShown / span, l.extrasMissed / span, g_rate.load(), r.captures / span, r.pairs / span, r.cuts,
                         r.prims ? 100.0 * r.matched / r.prims : 0.0, r.worstUnmatched, static_cast<unsigned>(100.0 * r.withCamera / std::max(1u, r.pairs - r.cuts)),
                         r.carriedArea / std::max(1u, r.pairs - r.cuts), r.matchMs / pairs, r.replayMs / replays, r.nativeGpuMs / replays,
                         r.sharpGpuMs / replays, r.waitMs / replays, r.noSlot);
            if (r.passes)
                std::fprintf(stderr, "[hfps] %.1f pictures a pass, ms of one: waiting for prepared primitives %.2f, submitting %.2f, textures and the rest %.2f, handing over %.2f, putting textures back %.2f\n",
                             double(r.replays) / r.passes, r.prepareMs / r.passes, r.submitMs / r.passes, r.otherMs / r.passes, r.showMs / r.passes, r.restoreMs / r.passes);
            if (r.motions)
                std::fprintf(stderr, "[hfps] frame generation: motion data %.2f ms, camera step fits %.0f%%, corners by camera step %.0f a picture, unknown %.0f\n",
                             r.motionMs / r.motions, 100.0 * r.inliers / r.motions, double(r.fitted) / r.motions, double(r.unknown) / r.motions);
            if (compareCores())
                std::fprintf(stderr, "[hfps] helpers in this report: %s\n", kCoresNames[g_coresTurn.fetch_add(1u) % 3u]);
            if (checkMode())
                std::fprintf(stderr, "[hfps] check: %u comparisons, %u differed\n", r.checks, r.checkFailures);
        }
        l.shown = l.extrasShown = l.realShown = l.extrasMissed = 0u;
        l.reportStart = now;
        writeShown();
    }

    void dropSpare()
    {
        if (g_loop.hasSpare)
            Source::giveBack(g_loop.spare.slot, g_loop.spare.ringGen);
        g_loop.hasSpare = false;
    }

    void showReal(const mokvk::SharedFrame &picture, double at)
    {
        noteShown('r', at, picture);
        g_source.set(Source::Next::Slot, picture);
        g_loop.shownAny = true;
        if (picture.slot == g_loop.lastSlot && picture.fence == g_loop.lastFence)
            return; // the same one again: the game drew nothing new for this vblank
        g_loop.lastSlot = picture.slot;
        g_loop.lastFence = picture.fence;
        ++g_loop.shown;
        ++g_loop.realShown;
        ++g_loop.second;
    }
}

mokvk::ISharedFrameSource &source() { return g_source; }

// Also while a rate that is switched on has been stepped down to nothing, so that the delay does not come and go.
bool enabled() { return g_window.load() && g_governor.wanted != 0; }

void lowPriorityThread() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST); }

void windowReady(bool vulkan)
{
    if (vulkan)
    {
        g_window.store(true);
        return;
    }
    g_window.store(false);
    g_rate.store(0);
    g_epoch.fetch_add(1u);
    g_source.set(Source::Next::Native);
    dropSpare();
    if (g_loop.held)
        Source::giveBack(g_loop.real.slot, g_loop.real.ringGen);
    writeShown();
    g_source.forgetRing();
    stopWatch();
    g_loop = Loop{};
    g_governor = Governor{};
    g_mokWindowLeadNs.store(kLead);
    g_mokWindowJitterNs.store(kJitter);
    g_shown.store(0.0);
    if (g_worker)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_stop = true;
            g_jobs.clear();
            g_grid = Grid{};
            for (Interval &i : g_intervals) // pictures nobody will show
            {
                freeExtrasLocked(i);
                i.planned = false;
            }
        }
        g_jobReady.notify_all();
        g_changed.notify_all();
        g_worker->join();
        delete g_worker;
        g_worker = nullptr;
    }
}

bool loopBegin(bool nativeOnly)
{
    if (!supported())
        return true;
    Loop &l = g_loop;
    const double now = secondsNow();
    g_governor.update(now);
    if (l.logAt == 0.0 || g_governor.wanted == 0)
        l.logAt = now + 10.0;
    else if (now >= l.logAt)
    {
        if (l.logShown + l.logLate > 0u)
            std::fprintf(stderr, "[hfps] 10 s: %u extra pictures drawn, %u too late to show; longest delay of a shown one %.1f ms; %d a second, %ux, extra %ux, %.1f ms of the GPU\n",
                         l.logShown, l.logLate, l.logDelay * 1000.0, g_governor.rate(), g_realScale.load(), extraScale(g_realScale.load()), g_extraGpuMs.load());
        l.logAt = now + 10.0;
        l.logShown = l.logLate = 0u;
        l.logDelay = 0.0;
    }
    l.phases.clear();
    l.generated = false;
    l.at = 0u;
    l.shownAny = false;
    dropSpare();
    const auto toFrame = [](const gshires::LatchedSlot &in) {
        mokvk::SharedFrame f;
        f.slot = in.slot;
        f.ringGen = in.ringGen;
        f.fence = in.fence;
        f.width = in.width;
        f.height = in.height;
        return f;
    };
    gshires::LatchedSlot latched;
    if (!enabled())
    {
        // Off: what the presenter does with the game's ring alone, with no delay.
        if (l.held) // just switched off
            Source::giveBack(l.real.slot, l.real.ringGen);
        l.held = false;
        if (l.start != 0.0) // just switched off
        {
            stopWatch();
            l = Loop{};
            g_shown.store(0.0);
            std::lock_guard<std::mutex> lock(g_mutex);
            g_grid = Grid{};
        }
        if (nativeOnly)
            return true;
        const int got = gshires::takeLatchedSlot(latched);
        g_source.set(got > 0 ? Source::Next::Slot : (got < 0 ? Source::Next::Native : Source::Next::Keep), toFrame(latched));
        return true;
    }

    mark("taken");
    // What the window does between waking and here (taking the game's frame) comes off the wait, by the slowest of late.
    const double took = now - l.wake + 0.0003;
    if (took > 0.0 && took < 0.02)
        l.prep = std::clamp(std::max(took, l.prep * 0.99 + took * 0.01), 0.0005, 0.005);
    updateGrid();
    if (l.start < now - leeway())
        l.start = alignedAfter(now, l.expected);

    const int got = gshires::takeLatchedSlot(latched);
    ++l.lost.passes;
    l.lost.nothingNew += got == 0 ? 1u : 0u;
    const bool hadReal = l.held;
    const mokvk::SharedFrame earlier = l.real;
    const double earlierAt = l.realAt;
    l.held = false;
    if (nativeOnly || got < 0)
    {
        if (got > 0)
            gshires::releaseSlot(latched.slot, latched.ringGen);
        if (hadReal)
            Source::giveBack(earlier.slot, earlier.ringGen);
        g_source.set(Source::Next::Native);
        ++l.expected;
        report(now);
        return true;
    }
    bool first = true;
    if (got > 0)
    {
        l.real = toFrame(latched);
        l.held = true;
        l.tick = g_latchedTick.load();
        l.realAt = static_cast<double>(l.tick);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const Interval &mine = g_intervals[l.tick % g_intervals.size()];
            l.lost.noInterval += mine.tick != l.tick ? 1u : 0u;
            if (mine.tick == l.tick && !mine.planned)
            {
                ++l.lost.notPlanned;
                if (l.lost.why.size() < 24u)
                    l.lost.why += mine.why;
            }
            // The same vblank again: its picture is on screen now or already, so what lies before it is over (it was shown after it: the picture jumped back and forth).
            const bool again = l.tick == l.newest;
            l.before = g_loop.newest;
            l.newest = l.tick;
            l.lost.repeated += l.tick + 1u == l.expected ? 1u : 0u;
            l.lost.jumps += l.tick != l.expected ? 1u : 0u;
            for (Interval &i : g_intervals)
            {
                if (i.tick == l.tick && i.planned && !again)
                {
                    for (const Extra &e : i.extras)
                        l.phases.push_back(e.phase);
                    first = i.startsReal;
                }
                else if (i.tick < l.tick) // over: what was not shown never will be
                {
                    l.lost.unseen += i.planned && i.tick + 8u > l.tick && i.tick != l.before ? 1u : 0u;
                    if (i.planned)
                        i.why = 'o';
                    i.planned = false;
                    freeExtrasLocked(i);
                }
            }
        }
        g_changed.notify_all();
        if (l.tick != l.expected) // a vblank more or less than passes: this interval lies elsewhere on the grid
            l.start = alignedAfter(std::max(l.start, now), l.tick);
        l.expected = l.tick + 1u;
    }
    if (!first && hadReal)
    {
        l.spare = earlier;
        l.spareAt = earlierAt;
        l.hasSpare = true;
    }
    if (first && hadReal)
        showReal(earlier, earlierAt); // the picture of one vblank ago
    else
        g_source.set(Source::Next::Keep);
    report(now);
    if (first)
        sleepUntil(l.start);
    mark(first ? "real" : "no real");
    return first;
}

namespace
{
    // Frame generation: started as soon as the way between the two pictures is known, shown halfway. Too late: left out,
    // and the next real picture comes on time.
    bool nextGenerated()
    {
        Loop &l = g_loop;
        l.at = l.phases.size();
        const double due = l.start + 0.5 * l.interval, latest = due + 0.2 * l.interval;
        std::shared_ptr<mokvk::FrameMotion> motion;
        bool planned = true;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            Interval &i = g_intervals[l.tick % g_intervals.size()];
            const auto look = [&] {
                planned = i.tick == l.tick && i.planned;
                motion = planned ? i.motion : nullptr;
                return !planned || motion;
            };
            if (!look())
                g_changed.wait_for(lock, std::chrono::duration<double>(std::clamp(due - secondsNow(), 0.0, kVblank)), look);
        }
        if (!planned || !g_generator || !l.held)
            return false;
        mokvk::SharedFrame newer = l.real;
        if (motion && !motion->usable && ++l.unusableRun > 1u) // a cut makes the picture after it the new start; more of them is a film
            return false;
        if (motion && motion->usable)
            l.unusableRun = 0u;
        if (!g_source.asHandedOut(newer))
            return false;
        const bool made = motion && g_generator->generate(newer, *motion);
        if (motion && !made)
            return false; // nothing between these two
        ++g_governor.planned;
        bool ready = made && g_generator->ready(0u);
        for (double left = latest - secondsNow(); made && !ready && left > 0.0; left = latest - secondsNow())
            ready = g_generator->ready(left > 0.001 ? 1u : 0u);
        if (!ready)
        {
            ++g_governor.missed;
            ++l.extrasMissed, ++l.logLate;
            return false;
        }
        sleepUntil(due);
        const double delay = secondsNow() - due;
        noteShown('g', l.realAt - 0.5, l.real);
        l.generated = l.shownAny = true;
        ++l.shown;
        ++l.extrasShown, ++l.logShown;
        l.logDelay = std::max(l.logDelay, delay);
        ++l.second;
        return true;
    }
}

bool extraIsGenerated() { return g_loop.generated; }

bool nextExtra()
{
    Loop &l = g_loop;
    l.generated = false;
    if (g_generating.load() && l.at < l.phases.size())
        return nextGenerated();
    GSGpuRaster *raster = g_raster.load();
    while (l.at < l.phases.size())
    {
        const double phase = l.phases[l.at++];
        const double due = l.start + phase * l.interval;
        const double following = l.at < l.phases.size() ? l.phases[l.at] : 1.0;
        const double latest = due + (following - phase) * l.interval * 0.4;
        if (l.skip > 0u) // see presented()
        {
            --l.skip;
            ++l.lost.skipped;
            continue;
        }
        ++g_governor.planned;
        Extra found;
        bool gaveUp = false;
        do
        {
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                Interval &i = g_intervals[l.tick % g_intervals.size()];
                const auto look = [&] {
                    gaveUp = i.tick != l.tick || !i.planned;
                    if (!gaveUp)
                        for (const Extra &e : i.extras)
                            if (e.phase == phase && e.slot >= 0 && e.ringGen == g_slotGen)
                                found = e;
                    return gaveUp || found.slot >= 0;
                };
                if (!look())
                    g_changed.wait_for(lock, std::chrono::duration<double>(std::clamp(latest - secondsNow(), 0.0, kVblank)), look);
            }
            if (gaveUp || found.slot < 0 || !raster)
                break;
            bool drawn = raster->FenceReached(found.fence);
            for (double left = latest - secondsNow(); !drawn && left > 0.0; left = latest - secondsNow())
            {
                if (left > 0.001)
                    drawn = raster->WaitFence(found.fence, static_cast<uint32_t>(left * 1000.0));
                else
                    std::this_thread::yield();
                drawn = drawn || raster->FenceReached(found.fence);
            }
            if (!drawn)
                found.slot = -1; // the next pass frees the slot
        } while (false);
        if (gaveUp)
        {
            ++l.lost.gaveUp;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                const Interval &i = g_intervals[l.tick % g_intervals.size()];
                if (l.lost.why.size() < 24u)
                    l.lost.why += i.tick != l.tick ? 'x' : static_cast<char>(i.why - 32); // capital: while waiting for it
            }
            --g_governor.planned;
            l.at = l.phases.size();
            break;
        }
        if (found.slot < 0)
        {
            ++g_governor.missed;
            ++l.extrasMissed, ++l.logLate;
            continue;
        }
        sleepUntil(due);
        const double delay = secondsNow() - due;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (found.ringGen != g_slotGen || g_slots[found.slot] != SlotUse::Ready)
            {
                ++g_governor.missed;
                ++l.extrasMissed, ++l.logLate;
                ++l.lost.taken;
                continue;
            }
            g_slots[found.slot] = SlotUse::Shown;
            // The slot is the window's now, and soon another picture's: this interval must not free it when it is cleared.
            Interval &i = g_intervals[l.tick % g_intervals.size()];
            if (i.tick == l.tick)
                for (Extra &e : i.extras)
                    if (e.slot == found.slot)
                        e.slot = -1;
        }
        mokvk::SharedFrame picture;
        picture.slot = found.slot + static_cast<int>(kRing);
        picture.ringGen = found.ringGen;
        picture.fence = found.fence;
        picture.width = found.width;
        picture.height = found.height;
        picture.besideHeight = l.held ? l.real.height : 0u;
        g_source.set(Source::Next::Slot, picture);
        noteShown('e', l.realAt - 1.0 + phase, picture);
        dropSpare();
        mark("extra");
        l.shownAny = true;
        ++l.shown;
        ++l.extrasShown, ++l.logShown;
        l.logDelay = std::max(l.logDelay, delay);
        ++l.second;
        return true;
    }
    if (l.hasSpare && !l.shownAny) // nothing for this interval after all: the real picture, a little late
    {
        l.hasSpare = false;
        showReal(l.spare, l.spareAt);
        return true;
    }
    return false;
}

// Pictures are planned one per refresh at most, so a present that waits for the display means that earlier ones are still
// queued there: a delay that would stay for good. When that goes on, one extra picture is left out.
void mark(const char *what, double fence, double slot, double send, double all, double reset, double take, double record, double ran, double image) // waits for the GPU's work on an earlier picture and on this one
{
    if (tracing() && g_markCount < std::size(g_marks))
        g_marks[g_markCount++] = {what, secondsNow(), fence, slot, send, all, reset, take, record, ran, image};
}

void presented(double waitedMs)
{
    Loop &l = g_loop;
    if (!l.grid.valid)
        return;
    l.blocked = (l.blocked << 1u | (waitedMs > l.refresh.period * 350.0 ? 1u : 0u)) & 0xFFFFu;
    if (l.blocked == 0xFFFFu)
    {
        l.skip = std::max(l.skip, 1u);
        l.blocked = 0u;
    }
}

// Passes stay one vblank apart, as without high frame rates: EeScheduler steers the vblanks to when the window looks.
// With the display's refreshes known, a pass keeps its place among them.
void loopEnd()
{
    Loop &l = g_loop;
    const double now = secondsNow();
    double next = aligned(l.start + l.interval, l.expected);
    const bool late = now + l.prep > next + leeway(); // go on from here
    if (late && tracing())
        printMarks(now, next);
    g_markCount = 0;
    if (late)
        next = alignedAfter(now + l.prep, l.expected);
    l.start = next;
    l.wake = std::max(now, next - l.prep);
    sleepUntil(l.wake);
}
}
