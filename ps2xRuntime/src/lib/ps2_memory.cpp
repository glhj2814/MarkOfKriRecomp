#include "runtime/mok_hud_aspect.h"
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <intrin.h>
#include "runtime/ps2_memory.h"
void ps2xHostSamplerRegisterThread(const char *name) noexcept; // Kernel/HostSampler.cpp
void ps2xHostTuneHotThread() noexcept;
#include "ps2_mtvu.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include <atomic>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>

namespace
{
    // MOK_VIF1_GAP=1: how much EE work runs between the end of a VIF1 DMA's processing and the
    // EE's next access that would have to wait for it (a DMA kick or a DMA/VIF1/GS status read).
    struct MokVif1Gap
    {
        bool enabled = std::getenv("MOK_VIF1_GAP") != nullptr;
        uint64_t gapStart = 0u;
        uint64_t lastWork = 0u;
        uint64_t kicks = 0u, workTicks = 0u, gapTicks = 0u, overlapTicks = 0u, closedByRead = 0u, closedByKick = 0u;
        uint64_t reportAt = 0u;
        void close(bool byKick)
        {
            if (gapStart == 0u)
                return;
            const uint64_t gap = __rdtsc() - gapStart;
            gapTicks += gap;
            overlapTicks += gap < lastWork ? gap : lastWork;
            (byKick ? closedByKick : closedByRead) += 1u;
            gapStart = 0u;
        }
        void work(uint64_t t0, uint64_t t1)
        {
            ++kicks;
            workTicks += t1 - t0;
            lastWork = t1 - t0;
            gapStart = t1;
            if (reportAt == 0u)
                reportAt = t1 + 15000000000ull;
            if (t1 >= reportAt)
            {
                const double ghz = 3.0; // rough tsc rate: only the ratios matter
                std::fprintf(stderr, "[vif1-gap] kicks=%llu work=%.0fms gap=%.0fms usable_overlap=%.0fms closed_read=%llu closed_kick=%llu (per ~5s)\n",
                             (unsigned long long)kicks, workTicks / ghz / 1e6, gapTicks / ghz / 1e6, overlapTicks / ghz / 1e6,
                             (unsigned long long)closedByRead, (unsigned long long)closedByKick);
                kicks = workTicks = gapTicks = overlapTicks = closedByRead = closedByKick = 0u;
                reportAt = t1 + 15000000000ull;
            }
        }
    };
    MokVif1Gap g_mokVif1Gap;
}

#include "ps2_mtvu.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace
{
    // The two registers every checkpoint looks at. An unordered_map never moves its nodes, and only initialize()
    // and the destructor remove any, so their addresses are looked up once. EE thread only.
    struct CheckpointRegisters
    {
        const PS2Memory *owner = nullptr;
        const uint32_t *fromIpuChcr = nullptr;
        uint32_t *gifStat = nullptr; // null until something has written GIF_STAT
    };
    CheckpointRegisters g_checkpointRegisters;

    // Buffers for the bytes of DMA transfers, used again instead of returned to the heap. A chain grew its buffer
    // step by step, and the big ones came from and went back to Windows each time, so every page was faulted in
    // anew. Sizes are powers of two from 4 KB to 4 MB; bigger ones are not kept. Any thread.
    struct TransferBuffers
    {
        static constexpr uint32_t kFirst = 12u, kLast = 22u;
        static constexpr size_t kMaxKept = 32u << 20;
        std::mutex m;
        std::vector<std::vector<uint8_t>> kept[kLast + 1u];
        size_t keptBytes = 0u;

        // A buffer of exactly `size` bytes; its contents are whatever they were.
        std::vector<uint8_t> take(size_t size)
        {
            std::vector<uint8_t> out;
            if (size == 0u)
                return out;
            uint32_t k = kFirst;
            while (k <= kLast && (size_t(1) << k) < size)
                ++k;
            if (k <= kLast)
            {
                std::lock_guard<std::mutex> lock(m);
                if (!kept[k].empty())
                {
                    out = std::move(kept[k].back());
                    kept[k].pop_back();
                    keptBytes -= out.capacity();
                }
            }
            if (out.capacity() < size)
                out.reserve(k <= kLast ? size_t(1) << k : size);
            out.resize(size);
            return out;
        }

        void give(std::vector<std::vector<uint8_t>> &buffers)
        {
            if (buffers.empty())
                return;
            std::lock_guard<std::mutex> lock(m);
            for (std::vector<uint8_t> &b : buffers)
            {
                const size_t capacity = b.capacity();
                if (capacity < (size_t(1) << kFirst) || capacity >= (size_t(2) << kLast) || keptBytes + capacity > kMaxKept)
                    continue; // freed by the caller, as before
                uint32_t k = kFirst;
                while (k < kLast && (size_t(2) << k) <= capacity)
                    ++k;
                keptBytes += capacity;
                kept[k].push_back(std::move(b));
            }
        }
    };

    TransferBuffers &transferBuffers()
    {
        static TransferBuffers *buffers = new TransferBuffers(); // never destroyed, like the worker
        return *buffers;
    }

    struct MtvuJob
    {
        std::vector<std::vector<uint8_t>> gifBlocks; // PATH3, sent before the VIF1 blocks (eager mode)
        std::vector<std::vector<uint8_t>> blocks;
        bool raiseCompletion = false;
        uint32_t fbrst = 0u;
        std::chrono::steady_clock::time_point queued{};
    };

    // MOK_MTVU_TRACE=1 round-trip timing (worker writes under w.m, EE reads under w.m).
    struct MtvuTiming
    {
        uint64_t jobs = 0, finishes = 0;
        double queueMs = 0, runMs = 0, applyMs = 0;
        std::chrono::steady_clock::time_point lastDone{}, lastReport{};
    };
    MtvuTiming g_mtvuTiming;

    struct MtvuWorker
    {
        std::mutex m;
        std::condition_variable workCv;
        std::condition_variable idleCv;
        std::deque<MtvuJob> jobs;
        std::atomic<uint32_t> outstanding{0u}; // queued or running; lets both sides spin briefly before they sleep
        bool busy = false;
        bool stop = false;
        bool notifying = false; // the worker is inside notify()
        std::thread thread;
        const PS2Memory *owner = nullptr;
        std::thread::id eeThread{};
        uint32_t completedUnfinished = 0u;
        bool haveStop = false;
        bool stopD = false;
        bool stopT = false;
        std::function<void(const std::vector<uint8_t> &)> processGif; // worker thread
        std::function<void(const std::vector<uint8_t> &)> process; // worker thread
        std::function<void()> afterJob;                             // worker thread
        std::function<void()> finishOne;                            // EE thread
        std::function<void()> notify;
        std::function<uint32_t()> fbrstSource;
        std::function<void(bool, bool)> vpuSink;
    };

    MtvuWorker &mtvuWorker()
    {
        static MtvuWorker *worker = new MtvuWorker(); // never destroyed: the thread may outlive statics
        return *worker;
    }

    thread_local bool t_mtvuOnWorker = false;
    thread_local uint32_t t_mtvuFbrst = 0u;
    thread_local bool t_mtvuHaveStop = false;
    thread_local bool t_mtvuStopD = false;
    thread_local bool t_mtvuStopT = false;

    // Kicks come a few microseconds apart; sleeping and waking for each one costs more than the work.
    template <typename Done>
    void mtvuSpin(std::chrono::microseconds limit, Done &&done)
    {
        const auto until = std::chrono::steady_clock::now() + limit;
        for (uint32_t spins = 1u; !done(); ++spins)
        {
            _mm_pause();
            if ((spins & 63u) == 0u && std::chrono::steady_clock::now() > until)
                return;
        }
    }

    // The GS front end behind the VU1 worker: a byte ring with one producer (the worker) and one consumer.
    // Records are a 16-byte header (payload size, or kSkip: continue at the start of the ring) and the packet.
    struct GifStage
    {
        static constexpr uint64_t kCapacity = 16u << 20;
        static constexpr uint32_t kSkip = 0xFFFFFFFFu;
        std::vector<uint8_t> ring;
        alignas(64) std::atomic<uint64_t> head{0u}; // bytes written
        alignas(64) std::atomic<uint64_t> tail{0u}; // bytes finished
        alignas(64) std::atomic<bool> sleeping{false};
        std::atomic<bool> waiting{false};
        std::mutex m;
        std::condition_variable workCv;
        std::condition_variable idleCv;
        std::thread thread;
        std::function<void(const uint8_t *, uint32_t)> process;
        std::atomic<uint64_t> busyNs{0u}, packets{0u}; // MOK_MTVU_TRACE

        bool idle() const { return tail.load() == head.load(); }

        void loop()
        {
            t_mtvuOnWorker = true; // sync() must never wait from here
            ps2xHostSamplerRegisterThread("gif");
            ps2xHostTuneHotThread();
            static const bool trace = std::getenv("MOK_MTVU_TRACE") != nullptr;
            uint64_t at = tail.load();
            for (;;)
            {
                if (head.load(std::memory_order_acquire) == at)
                {
                    mtvuSpin(std::chrono::microseconds(100), [&]() { return head.load(std::memory_order_acquire) != at; });
                    if (head.load() == at)
                    {
                        std::unique_lock<std::mutex> lock(m);
                        sleeping.store(true);
                        workCv.wait(lock, [&]() { return head.load() != at; });
                        sleeping.store(false);
                    }
                }
                const auto t0 = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                const uint64_t end = head.load(std::memory_order_acquire);
                while (at != end)
                {
                    const uint8_t *record = ring.data() + (at % kCapacity);
                    uint32_t size = 0u;
                    std::memcpy(&size, record, sizeof(size));
                    if (size == kSkip)
                        at += kCapacity - (at % kCapacity);
                    else
                    {
                        process(record + 16u, size);
                        at += 16u + ((uint64_t(size) + 15u) & ~15ull);
                        if (trace)
                            packets.fetch_add(1u, std::memory_order_relaxed);
                    }
                    tail.store(at, std::memory_order_release);
                }
                if (trace)
                    busyNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                                     std::memory_order_relaxed);
                tail.store(at); // ordered against waiting, below
                if (waiting.load())
                {
                    std::lock_guard<std::mutex> lock(m);
                    idleCv.notify_all();
                }
            }
        }

        void waitIdle()
        {
            if (idle())
                return;
            mtvuSpin(std::chrono::microseconds(200), [&]() { return idle(); });
            if (idle())
                return;
            std::unique_lock<std::mutex> lock(m);
            waiting.store(true);
            idleCv.wait(lock, [&]() { return idle(); });
            waiting.store(false);
        }

        void push(const uint8_t *data, uint32_t size)
        {
            const uint64_t need = 16u + ((uint64_t(size) + 15u) & ~15ull);
            if (need > kCapacity / 4u)
            {
                waitIdle(); // nothing else feeds the GS now: run it here
                process(data, size);
                return;
            }
            if (!thread.joinable())
            {
                ring.resize(kCapacity);
                thread = std::thread([this]() { loop(); });
            }
            uint64_t at = head.load(std::memory_order_relaxed);
            const uint64_t left = kCapacity - (at % kCapacity);
            const uint64_t skip = left < need ? left : 0u;
            while (at + skip + need - tail.load(std::memory_order_acquire) > kCapacity)
                std::this_thread::yield();
            if (skip != 0u)
            {
                std::memcpy(ring.data() + (at % kCapacity), &kSkip, sizeof(kSkip));
                at += skip;
            }
            uint8_t *record = ring.data() + (at % kCapacity);
            std::memcpy(record, &size, sizeof(size));
            std::memcpy(record + 16u, data, size);
            head.store(at + need);
            if (sleeping.load())
            {
                std::lock_guard<std::mutex> lock(m);
                workCv.notify_one();
            }
        }
    };

    GifStage &gifStage()
    {
        static GifStage *stage = new GifStage(); // never destroyed, like the worker
        return *stage;
    }

    void mtvuWorkerLoop()
    {
        MtvuWorker &w = mtvuWorker();
        t_mtvuOnWorker = true;
        ps2xHostSamplerRegisterThread("vu");
        ps2xHostTuneHotThread();
        for (;;)
        {
            MtvuJob job;
            mtvuSpin(std::chrono::microseconds(100), [&]() { return w.outstanding.load(std::memory_order_acquire) != 0u; });
            {
                std::unique_lock<std::mutex> lock(w.m);
                w.workCv.wait(lock, [&]() { return w.stop || !w.jobs.empty(); });
                if (w.jobs.empty())
                    return;
                job = std::move(w.jobs.front());
                w.jobs.pop_front();
                w.busy = true;
            }
            const auto tStart = std::chrono::steady_clock::now();
            t_mtvuFbrst = job.fbrst;
            t_mtvuHaveStop = false;
            for (const auto &block : job.gifBlocks)
                w.processGif(block);
            for (const auto &block : job.blocks)
                w.process(block);
            w.afterJob();
            transferBuffers().give(job.gifBlocks);
            transferBuffers().give(job.blocks);
            {
                std::lock_guard<std::mutex> lock(w.m);
                w.busy = false;
                {
                    const auto tEnd = std::chrono::steady_clock::now();
                    ++g_mtvuTiming.jobs;
                    g_mtvuTiming.queueMs += std::chrono::duration<double, std::milli>(tStart - job.queued).count();
                    g_mtvuTiming.runMs += std::chrono::duration<double, std::milli>(tEnd - tStart).count();
                    g_mtvuTiming.lastDone = tEnd;
                }
                if (job.raiseCompletion)
                    ++w.completedUnfinished;
                if (t_mtvuHaveStop)
                {
                    w.haveStop = true;
                    w.stopD = t_mtvuStopD;
                    w.stopT = t_mtvuStopT;
                }
                w.notifying = job.raiseCompletion && w.notify;
                w.outstanding.fetch_sub(1u, std::memory_order_release);
            }
            w.idleCv.notify_all();
            if (w.notifying) // only this thread writes it
            {
                w.notify();
                std::lock_guard<std::mutex> lock(w.m);
                w.notifying = false;
                w.idleCv.notify_all();
            }
        }
    }

    // EE thread only: apply the completions of finished jobs. Called with w.m held; releases it.
    void mtvuFinishLocked(MtvuWorker &w, std::unique_lock<std::mutex> &lock)
    {
        const uint32_t count = w.completedUnfinished;
        w.completedUnfinished = 0u;
        if (count != 0u)
        {
            static const bool trace = std::getenv("MOK_MTVU_TRACE") != nullptr;
            const auto now = std::chrono::steady_clock::now();
            g_mtvuTiming.finishes += count;
            g_mtvuTiming.applyMs += std::chrono::duration<double, std::milli>(now - g_mtvuTiming.lastDone).count();
            if (trace && now - g_mtvuTiming.lastReport > std::chrono::seconds(5))
            {
                const double n = g_mtvuTiming.jobs ? double(g_mtvuTiming.jobs) : 1.0;
                std::fprintf(stderr, "[mtvu-rt] jobs=%llu finishes=%llu queue=%.1fus run=%.1fus apply=%.1fus (avg) busy=%.0fms\n",
                             (unsigned long long)g_mtvuTiming.jobs, (unsigned long long)g_mtvuTiming.finishes,
                             1000.0 * g_mtvuTiming.queueMs / n, 1000.0 * g_mtvuTiming.runMs / n,
                             1000.0 * g_mtvuTiming.applyMs / (g_mtvuTiming.finishes ? double(g_mtvuTiming.finishes) : 1.0), g_mtvuTiming.runMs);
                g_mtvuTiming = MtvuTiming{};
                g_mtvuTiming.lastReport = now;
            }
        }
        const bool haveStop = w.haveStop;
        const bool d = w.stopD, t = w.stopT;
        w.haveStop = false;
        lock.unlock();
        if (haveStop && w.vpuSink)
            w.vpuSink(d, t);
        for (uint32_t i = 0; i < count; ++i)
            w.finishOne();
    }
}

namespace ps2mtvu
{
    namespace
    {
        // -1: PS2X_MTVU unset, 0/1: forced by PS2X_MTVU.
        const int g_envSetting = []() {
            const char *v = std::getenv("PS2X_MTVU");
            if (v == nullptr || v[0] == '\0')
                return -1;
            return v[0] == '0' ? 0 : v[0] == '2' ? 2 : 1;
        }();
        std::atomic<bool> g_defaultOn{false};
    }

    bool enabled()
    {
        return g_envSetting >= 0 ? g_envSetting != 0 : g_defaultOn.load(std::memory_order_relaxed);
    }

    bool eager() { return g_envSetting == 2 || (g_envSetting < 0 && g_defaultOn.load(std::memory_order_relaxed)); }

    void enableByDefault()
    {
        g_defaultOn.store(true, std::memory_order_relaxed);
    }

    bool onWorker() { return t_mtvuOnWorker; }

    void sync(const char *why)
    {
        if (!enabled() || t_mtvuOnWorker)
            return;
        MtvuWorker &w = mtvuWorker();
        const auto tWait = std::chrono::steady_clock::now();
        if (w.outstanding.load(std::memory_order_acquire) != 0u)
            mtvuSpin(std::chrono::microseconds(200), [&]() { return w.outstanding.load(std::memory_order_acquire) == 0u; });
        if (w.outstanding.load(std::memory_order_acquire) == 0u)
            gifStage().waitIdle(); // counted in the wait below
        std::unique_lock<std::mutex> lock(w.m);
        if (w.owner == nullptr)
            return;
        static const bool traceAll = std::getenv("MOK_MTVU_TRACE") != nullptr;
        if (w.busy || !w.jobs.empty() || (traceAll && std::chrono::steady_clock::now() - tWait > std::chrono::microseconds(2)))
        {
            // MOK_MTVU_TRACE=1: where the EE had to wait for the worker, and for how long.
            static const bool trace = std::getenv("MOK_MTVU_TRACE") != nullptr;
            const auto t0 = tWait;
            w.idleCv.wait(lock, [&]() { return !w.busy && w.jobs.empty(); });
            lock.unlock();
            gifStage().waitIdle(); // the worker is idle, so nothing new arrives
            lock.lock();
            if (trace)
            {
                struct Stat { const char *why; uint64_t n; double ms; };
                static Stat stats[16]{};
                static auto last = t0;
                for (Stat &st : stats)
                    if (st.why == why || st.why == nullptr) { st.why = why; ++st.n; st.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); break; }
                if (t0 - last > std::chrono::seconds(5))
                {
                    for (Stat &st : stats)
                        if (st.why) std::fprintf(stderr, "[mtvu-wait] %s n=%llu ms=%.0f\n", st.why, (unsigned long long)st.n, st.ms);
                    for (Stat &st : stats) st = {};
                    if (eager())
                    {
                        std::fprintf(stderr, "[mtvu-rt] jobs=%llu queue=%.1fus run=%.1fus (avg) busy=%.0fms in %.0fms\n",
                                     (unsigned long long)g_mtvuTiming.jobs, 1000.0 * g_mtvuTiming.queueMs / std::max<double>(1.0, double(g_mtvuTiming.jobs)),
                                     1000.0 * g_mtvuTiming.runMs / std::max<double>(1.0, double(g_mtvuTiming.jobs)), g_mtvuTiming.runMs,
                                     std::chrono::duration<double, std::milli>(t0 - last).count());
                        g_mtvuTiming = MtvuTiming{};
                        std::fprintf(stderr, "[gif-stage] packets=%llu busy=%.0fms\n",
                                     (unsigned long long)gifStage().packets.exchange(0u), double(gifStage().busyNs.exchange(0u)) / 1e6);
                    }
                    last = t0;
                }
            }
        }
        if (w.completedUnfinished != 0u || w.haveStop)
        {
            if (std::this_thread::get_id() != w.eeThread)
                return; // completions touch EE-owned registers: leave them to the EE thread
            mtvuFinishLocked(w, lock);
        }
    }

    void finishCompleted()
    {
        if (!enabled())
            return;
        MtvuWorker &w = mtvuWorker();
        std::unique_lock<std::mutex> lock(w.m);
        if (w.owner == nullptr || w.busy || !w.jobs.empty())
            return;
        if (w.completedUnfinished != 0u || w.haveStop)
            mtvuFinishLocked(w, lock);
    }

    void setNotify(std::function<void()> notify)
    {
        MtvuWorker &w = mtvuWorker();
        std::unique_lock<std::mutex> lock(w.m);
        w.idleCv.wait(lock, [&]() { return !w.notifying; });
        w.notify = std::move(notify);
    }
    void setFbrstSource(std::function<uint32_t()> source) { std::lock_guard<std::mutex> l(mtvuWorker().m); mtvuWorker().fbrstSource = std::move(source); }
    void setVpuStatSink(std::function<void(bool, bool)> sink) { std::lock_guard<std::mutex> l(mtvuWorker().m); mtvuWorker().vpuSink = std::move(sink); }

    void setGifProcess(std::function<void(const uint8_t *, uint32_t)> process)
    {
        gifStage().waitIdle();
        gifStage().process = std::move(process);
    }

    void processGif(const uint8_t *data, uint32_t sizeBytes)
    {
        static const bool on = []() {
            const char *v = std::getenv("PS2X_GIF_STAGE");
            return eager() && (v == nullptr || v[0] != '0');
        }();
        GifStage &stage = gifStage();
        if (!stage.process)
            return; // no runtime is bound
        if (on && t_mtvuOnWorker)
        {
            stage.push(data, sizeBytes);
            return;
        }
        if (on)
            stage.waitIdle();
        stage.process(data, sizeBytes);
    }

    uint32_t workerFbrst() { return t_mtvuFbrst; }

    void recordVu1Stop(bool stoppedByD, bool stoppedByT)
    {
        t_mtvuHaveStop = true;
        t_mtvuStopD = stoppedByD;
        t_mtvuStopT = stoppedByT;
    }
}

namespace
{
    // Stable per-address labels for MOK_MTVU_TRACE.
    const char *mtvuAddrName(uint32_t address, const char *dir)
    {
        static const bool trace = std::getenv("MOK_MTVU_TRACE") != nullptr;
        if (!trace)
            return "register";
        static std::mutex m;
        static std::unordered_map<uint64_t, std::string> names;
        std::lock_guard<std::mutex> lock(m);
        std::string &n = names[(static_cast<uint64_t>(dir[0]) << 32) | address];
        if (n.empty())
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%s-%08x", dir, address);
            n = buf;
        }
        return n.c_str();
    }

    inline bool mtvuSyncRange(uint32_t address)
    {
        // State the VIF1/VU1 worker shares with the EE: GIF registers, VIF1 registers, the VIF1
        // and GIF FIFOs, the VIF1 and GIF DMA channels, GS privileged registers. VIF0, IPU, SIF and
        // SPR are independent of it, and D_STAT/D_PCR need no wait because VIF1 completion is
        // always applied on the EE thread. In eager mode the DMA channel registers are the EE's alone too.
        if (ps2mtvu::eager() && address >= 0x10009000u && address < 0x1000B000u)
            return false;
        return (address >= 0x10003000u && address < 0x10003800u) ||
               (address >= 0x10003C00u && address < 0x10004000u) ||
               (address >= 0x10005000u && address < 0x10007000u) ||
               (address >= 0x10009000u && address < 0x1000B000u) ||
               (address >= 0x12000000u && address < 0x12002000u);
    }
}


namespace
{
    // DMA channel polling diagnostics (PS2X_PERF_LOG consumers). Incremented only when the guest
    // reads a GIF/VIF1 CHCR that still reports STR set, so the cost is nil in the common case.
    std::atomic<uint64_t> g_dmaBusyReads{0u};
    std::atomic<uint64_t> g_dmaStalledBusyReads{0u};
    std::atomic<uint64_t> g_dmaStallSets{0u};
    std::atomic<uint64_t> g_dmaStallResumes{0u};

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        const bool gs = Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
        if (gs && ps2mtvu::enabled())
            ps2mtvu::sync("gs-priv");
        return gs;
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        // Bit 31 is the scratchpad select; resolveContiguous maps it.
        out.addr = static_cast<uint32_t>(tag >> 32u);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

uint64_t ps2xDmaBusyReads() noexcept { return g_dmaBusyReads.load(std::memory_order_relaxed); }
uint64_t ps2xDmaStalledBusyReads() noexcept { return g_dmaStalledBusyReads.load(std::memory_order_relaxed); }
uint64_t ps2xDmaStallSets() noexcept { return g_dmaStallSets.load(std::memory_order_relaxed); }
uint64_t ps2xDmaStallResumes() noexcept { return g_dmaStallResumes.load(std::memory_order_relaxed); }

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

std::atomic<uint8_t *> g_ps2RdramHostPtr{nullptr};

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
    m_ipu.setInputSource([this](uint8_t *destination, size_t maxQuadwords)
                         { return pullToIpu(destination, maxQuadwords); });
}

PS2Memory::~PS2Memory()
{
    g_checkpointRegisters = {};
    {
        MtvuWorker &w = mtvuWorker();
        std::unique_lock<std::mutex> lock(w.m);
        if (w.owner == this && w.thread.joinable())
        {
            w.stop = true;
            lock.unlock();
            w.workCv.notify_all();
            w.thread.join();
            lock.lock();
            w.owner = nullptr;
            w.stop = false;
            // The worker finished its queue before it exited; nobody is left to apply those completions.
            w.completedUnfinished = 0u;
            w.haveStop = false;
        }
    }
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
        g_ps2RdramHostPtr.store(nullptr, std::memory_order_relaxed);
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        g_ps2RdramHostPtr.store(nullptr, std::memory_order_relaxed);
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        g_ps2RdramHostPtr.store(m_rdram, std::memory_order_relaxed);
        if (std::getenv("PS2X_TRACE_TITLE_FONT"))
            std::fprintf(stderr, "[rdram-base] host=%p size=%zu\n", static_cast<void *>(m_rdram), ramSize);
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        g_checkpointRegisters = {};
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }
    CheckpointRegisters &regs = g_checkpointRegisters;
    try
    {
        m_ipu.advance(eeCycles);
        if (regs.owner != this)
        {
            regs.owner = nullptr;
            regs.gifStat = nullptr;
            regs.fromIpuChcr = &m_ioRegisters[0x1000B000u];
            regs.owner = this;
        }
        if ((*regs.fromIpuChcr & 0x100u) != 0u) // serviceIpuDma() does nothing for a stopped channel
            serviceIpuDma();
    }
    catch (...)
    {
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    if (regs.gifStat == nullptr)
    {
        const auto gifStatIt = m_ioRegisters.find(kGifStat);
        if (gifStatIt != m_ioRegisters.end())
            regs.gifStat = &gifStatIt->second;
    }
    if (regs.gifStat != nullptr)
        *regs.gifStat &= ~kGifFqcMask;

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    if (ps2mtvu::enabled() && physAddr >= PS2_VU1_CODE_BASE && physAddr < PS2_VU1_DATA_BASE + PS2_VU1_DATA_SIZE)
        ps2mtvu::sync("vu1-mem");
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // libmpeg polls IPU_CMD/IPU_TOP with ld: DATA in the low word, BUSY in bit 63.
    if (address >= Ps2Ipu::kRegCmd && address < Ps2Ipu::kRegTop + 0x10u)
    {
        serviceIpuDma();
        return static_cast<uint64_t>(m_ipu.readRegister(address)) |
               (static_cast<uint64_t>(m_ipu.readRegister(address + 4u)) << 32);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10007000u) // IPU_out_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        m_ipu.readOutputFifo(fifoData);
        serviceIpuDma();
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(fifoData));
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10007010u) // IPU_in_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        m_ipu.writeInputFifo(fifoData);
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    if (ps2mtvu::enabled() && mtvuSyncRange(address))
        ps2mtvu::sync(mtvuAddrName(address, "w"));
    if (g_mokVif1Gap.enabled && g_mokVif1Gap.gapStart != 0u &&
        ((address >= 0x10008000u && address < 0x1000F000u) || (address >= 0x10003800u && address < 0x10004000u) ||
         (address >= 0x12000000u && address < 0x12002000u)))
        g_mokVif1Gap.close(true);
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= Ps2Ipu::kRegCmd && address < Ps2Ipu::kRegTop + 0x10u)
    {
        m_ipu.writeRegister(address, value);
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = ps2DmacAddressToEe(m_ioRegisters[channelBase + 0x10]);
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value) || tryStartIpuDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = ps2DmacAddressToEe(m_ioRegisters[channelBase + 0x30]);
                    uint32_t asr0 = ps2DmacAddressToEe(m_ioRegisters[channelBase + 0x40]);
                    uint32_t asr1 = ps2DmacAddressToEe(m_ioRegisters[channelBase + 0x50]);
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    // Hardware walks a chain until END/REFE/RET; this cap only guards against a corrupt
                    // looping chain. 4096 was too low: Mark of Kri's sword-practice VIF1 chains go past it,
                    // the walk stopped mid-chain (ASP=2, last tag REF), the game's vif1Callback rejected that
                    // end state and engWaitD1 hung forever.
                    const int kMaxChainTags = 1 << 20;
                    // The walk only notes where the bytes are; they are copied once, when the size is known.
                    struct ChainPiece
                    {
                        const uint8_t *source;
                        size_t bytes;
                    };
                    static thread_local std::vector<ChainPiece> pieces;
                    size_t chainBytes = 0u;
                    pieces.clear();

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        static const bool traceTitleFont = std::getenv("PS2X_TRACE_TITLE_FONT") != nullptr;
                        if (bytes >= 0x8000u && traceTitleFont)
                        {
                            static std::atomic<uint32_t> titleFontChainCopies{0u};
                            const uint32_t n = titleFontChainCopies.fetch_add(1u, std::memory_order_relaxed);
                            if (n < 400u)
                            {
                                std::fprintf(stderr,
                                             "[title-font-chain] copy=%u srcAddr=0x%08x phys=0x%08x bytes=%u scratch=%d\n",
                                             n, srcAddr, src, bytes, scratch ? 1 : 0);
                            }
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            pieces.push_back({base2 + src, chunk});
                            chainBytes += chunk;
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        pieces.push_back({localBase + tagPhys + 8u, 8u});
                        chainBytes += 8u;
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;
                    bool stalled = false;
                    if (m_stalledDrainChannel == channelBase)
                    {
                        m_stalledDrainChannel = 0u;
                        g_dmaStallResumes.fetch_add(1u, std::memory_order_relaxed);
                    }

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (...)
                        {
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        const uint32_t rawAddr = static_cast<uint32_t>(tag >> 32);
                        uint32_t addr = ps2DmacAddressToEe(rawAddr);
                        if (addr == rawAddr)
                            addr &= 0x7FFFFFFFu;
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (id == 4u && hasPayload && dmaStallBlocks(channelBase, dataAddr, tagQwc))
                        {
                            // REFS reads past what the stall source has written: park on this tag until D_STADR moves.
                            tagAddr = currentTagAddr;
                            stalled = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    if (tagsProcessed >= kMaxChainTags)
                        std::fprintf(stderr, "[dma] chain on channel 0x%08x hit the %d-tag guard at tadr=0x%08x\n",
                                     channelBase, kMaxChainTags, tagAddr);
                    if (stalled)
                        m_stalledDrainChannel = channelBase;
                    if (stalled)
                        g_dmaStallSets.fetch_add(1u, std::memory_order_relaxed);
                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (chainBytes != 0u)
                    {
                        std::vector<uint8_t> chainBuf = transferBuffers().take(chainBytes);
                        uint8_t *out = chainBuf.data();
                        for (const ChainPiece &piece : pieces)
                        {
                            if (piece.bytes == 8u)
                                std::memcpy(out, piece.source, 8u);
                            else
                                std::memcpy(out, piece.source, piece.bytes);
                            out += piece.bytes;
                        }
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode == 1u && channelBase == kSprToChannel)
        return processToScratchpadChain(chcr);
    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    if (fromScratchpad)
        advanceDmaStallAddress(kStallSourceFromSpr, mainOffset + byteCount);
    return true;
}

bool PS2Memory::dmaStallBlocks(uint32_t channelBase, uint32_t dataAddr, uint32_t qwc)
{
    // D_CTRL.STD names the drain channel that honours D_STADR; REFS tags on it wait for the source.
    static constexpr uint32_t kDCtrl = 0x1000E000u;
    static constexpr uint32_t kDStadr = 0x1000E020u;
    const uint32_t dctrl = m_ioRegisters.count(kDCtrl) ? m_ioRegisters[kDCtrl] : 0u;
    const uint32_t drain = (dctrl >> 6u) & 0x3u;
    const bool isDrain = (drain == 1u && channelBase == 0x10009000u) || (drain == 2u && channelBase == 0x1000A000u) ||
                         (drain == 3u && channelBase == 0x1000C400u);
    if (!isDrain || ((dctrl >> 4u) & 0x3u) == 0u || isScratchpad(dataAddr))
        return false;
    uint32_t phys = 0u;
    try
    {
        phys = translateAddress(dataAddr);
    }
    catch (const std::exception &)
    {
        return false;
    }
    const uint32_t stadr = (m_ioRegisters.count(kDStadr) ? m_ioRegisters[kDStadr] : 0u) & 0x7FFFFFF0u;
    return phys + qwc * 16u > stadr;
}

void PS2Memory::advanceDmaStallAddress(uint32_t sourceChannel, uint32_t physicalEnd)
{
    static constexpr uint32_t kDCtrl = 0x1000E000u;
    static constexpr uint32_t kDStadr = 0x1000E020u;
    const uint32_t dctrl = m_ioRegisters.count(kDCtrl) ? m_ioRegisters[kDCtrl] : 0u;
    if (((dctrl >> 4u) & 0x3u) != sourceChannel)
        return;
    m_ioRegisters[kDStadr] = physicalEnd & 0x7FFFFFF0u;
    if (m_stalledDrainChannel == 0u)
        return;
    // Re-issue the parked chain from its TADR; it picks up from the REFS tag it stopped on.
    const uint32_t channel = m_stalledDrainChannel;
    m_stalledDrainChannel = 0u;
    g_dmaStallResumes.fetch_add(1u, std::memory_order_relaxed);
    if ((m_ioRegisters[channel] & 0x100u) != 0u)
        writeIORegister(channel, m_ioRegisters[channel]);
}

bool PS2Memory::processToScratchpadChain(uint32_t chcr)
{
    // libmpeg gathers motion-compensation reference blocks with a toSPR source chain, one ref tag per row.
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    uint32_t tadr = m_ioRegisters[kSprToChannel + 0x30u];
    uint32_t madr = m_ioRegisters[kSprToChannel + 0x10u];
    uint32_t sadr = m_ioRegisters[kSprToChannel + 0x80u] & 0x3FF0u;
    uint32_t asr[2] = {m_ioRegisters[kSprToChannel + 0x40u], m_ioRegisters[kSprToChannel + 0x50u]};
    uint32_t asp = (chcr >> 4u) & 0x3u;
    const bool tagInterrupts = (chcr & (1u << 7)) != 0u;

    for (int tags = 0; tags < 65536; ++tags)
    {
        std::vector<uint8_t> tagBytes;
        if (!appendDmaSource(tadr, 16u, tagBytes))
            break;
        uint64_t tag = 0;
        std::memcpy(&tag, tagBytes.data(), sizeof(tag));
        const uint32_t tagQwc = static_cast<uint32_t>(tag & 0xFFFFu);
        const uint32_t id = static_cast<uint32_t>((tag >> 28u) & 0x7u);
        const uint32_t addr = static_cast<uint32_t>(tag >> 32u);
        bool end = false;
        switch (id)
        {
        case 0: // refe
            madr = addr;
            tadr += 16u;
            end = true;
            break;
        case 1: // cnt
            madr = tadr + 16u;
            tadr = madr + tagQwc * 16u;
            break;
        case 2: // next
            madr = tadr + 16u;
            tadr = addr;
            break;
        case 3: // ref
        case 4: // refs
            madr = addr;
            tadr += 16u;
            break;
        case 5: // call
            madr = tadr + 16u;
            if (asp < 2u)
                asr[asp++] = madr + tagQwc * 16u;
            tadr = addr;
            break;
        case 6: // ret
            madr = tadr + 16u;
            if (asp > 0u)
                tadr = asr[--asp];
            else
                end = true;
            break;
        default: // end
            madr = tadr + 16u;
            end = true;
            break;
        }

        std::vector<uint8_t> data;
        if (tagQwc != 0u && !appendDmaSource(madr, tagQwc * 16u, data))
            break;
        for (size_t offset = 0; offset < data.size(); offset += 16u)
        {
            std::memcpy(m_scratchpad + sadr, data.data() + offset, 16u);
            sadr = (sadr + 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
        }
        madr += tagQwc * 16u;
        if (end || (tagInterrupts && ((tag >> 31u) & 1u) != 0u))
            break;
    }

    m_ioRegisters[kSprToChannel + 0x10u] = madr;
    m_ioRegisters[kSprToChannel + 0x20u] = 0u;
    m_ioRegisters[kSprToChannel + 0x30u] = tadr;
    m_ioRegisters[kSprToChannel + 0x40u] = asr[0];
    m_ioRegisters[kSprToChannel + 0x50u] = asr[1];
    m_ioRegisters[kSprToChannel + 0x80u] = sadr;
    m_ioRegisters[kSprToChannel] = (chcr & ~0x30u) | (asp << 4u);
    completeDmacChannel(kSprToChannel, 9u);
    return true;
}

bool PS2Memory::appendDmaSource(uint32_t address, uint32_t bytes, std::vector<uint8_t> &out) const
{
    const uint32_t eeAddress = ps2DmacAddressToEe(address);
    const bool scratch = isScratchpad(eeAddress);
    uint32_t offset = 0u;
    try
    {
        offset = const_cast<PS2Memory *>(this)->translateAddress(eeAddress);
    }
    catch (const std::exception &)
    {
        return false;
    }
    const uint8_t *base = scratch ? m_scratchpad : m_rdram;
    const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
    if (offset > limit || bytes > limit - offset)
        return false;
    out.insert(out.end(), base + offset, base + offset + bytes);
    return true;
}

bool PS2Memory::tryStartIpuDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kFromIpu = 0x1000B000u;
    static constexpr uint32_t kToIpu = 0x1000B400u;
    if (channelBase == kFromIpu)
    {
        // Real IPU output trails the CPU, so games re-arm fromIPU before any data moves; drain lazily.
        return true;
    }
    if (channelBase != kToIpu)
        return false;

    // The channel stays live: the IPU pulls quadwords as its FIFO drains (see pullToIpu).
    m_toIpuLastTag = false;
    m_ipu.inputAvailable();
    return true;
}

size_t PS2Memory::pullToIpu(uint8_t *destination, size_t maxQuadwords)
{
    static constexpr uint32_t kToIpu = 0x1000B400u;
    size_t moved = 0;
    // Same bounds rules as appendDmaSource, without a heap buffer per quadword.
    auto source = [this](uint32_t address) -> const uint8_t *
    {
        const uint32_t eeAddress = ps2DmacAddressToEe(address);
        const bool scratch = isScratchpad(eeAddress);
        uint32_t offset = 0u;
        try
        {
            offset = translateAddress(eeAddress);
        }
        catch (const std::exception &)
        {
            return nullptr;
        }
        const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        if (offset > limit || 16u > limit - offset)
            return nullptr;
        return (scratch ? m_scratchpad : m_rdram) + offset;
    };
    for (int guard = 0; moved < maxQuadwords && guard < 4096; ++guard)
    {
        uint32_t &chcr = m_ioRegisters[kToIpu];
        if ((chcr & 0x100u) == 0u)
            break;
        uint32_t &madr = m_ioRegisters[kToIpu + 0x10u];
        uint32_t &qwc = m_ioRegisters[kToIpu + 0x20u];
        uint32_t &tadr = m_ioRegisters[kToIpu + 0x30u];
        const bool chain = ((chcr >> 2u) & 0x3u) == 1u;

        if ((qwc & 0xFFFFu) == 0u)
        {
            if (!chain || m_toIpuLastTag)
            {
                completeDmacChannel(kToIpu, 4u);
                break;
            }
            const uint8_t *tagBytes = source(tadr);
            if (!tagBytes)
            {
                completeDmacChannel(kToIpu, 4u);
                break;
            }
            uint64_t tag = 0;
            std::memcpy(&tag, tagBytes, sizeof(tag));
            const uint32_t tagQwc = static_cast<uint32_t>(tag & 0xFFFFu);
            const uint32_t id = static_cast<uint32_t>((tag >> 28u) & 0x7u);
            const uint32_t addr = static_cast<uint32_t>(tag >> 32u);
            uint32_t asp = (chcr >> 4u) & 0x3u;
            switch (id)
            {
            case 0: // refe
                madr = addr;
                tadr += 16u;
                m_toIpuLastTag = true;
                break;
            case 1: // cnt
                madr = tadr + 16u;
                tadr = madr + tagQwc * 16u;
                break;
            case 2: // next
                madr = tadr + 16u;
                tadr = addr;
                break;
            case 3: // ref
            case 4: // refs
                madr = addr;
                tadr += 16u;
                break;
            case 5: // call
                madr = tadr + 16u;
                if (asp < 2u)
                    m_ioRegisters[kToIpu + 0x40u + asp++ * 0x10u] = madr + tagQwc * 16u;
                tadr = addr;
                break;
            case 6: // ret
                madr = tadr + 16u;
                if (asp > 0u)
                    tadr = m_ioRegisters[kToIpu + 0x40u + --asp * 0x10u];
                else
                    m_toIpuLastTag = true;
                break;
            default: // end
                madr = tadr + 16u;
                m_toIpuLastTag = true;
                break;
            }
            // The tag's upper half lands in CHCR.TAG, as on hardware.
            chcr = (chcr & 0xFFCFu) | (asp << 4u) | (static_cast<uint32_t>(tag) & 0xFFFF0000u);
            if (((tag >> 31u) & 1u) != 0u && (chcr & (1u << 7)) != 0u)
                m_toIpuLastTag = true;
            qwc = (qwc & 0xFFFF0000u) | tagQwc;
            continue;
        }

        const uint8_t *quadword = source(madr);
        if (!quadword)
        {
            completeDmacChannel(kToIpu, 4u);
            break;
        }
        std::memcpy(destination + moved * 16u, quadword, 16u);
        ++moved;
        madr += 16u;
        qwc = (qwc & 0xFFFF0000u) | ((qwc & 0xFFFFu) - 1u);
    }
    return moved;
}

void PS2Memory::serviceIpuDma()
{
    static constexpr uint32_t kFromIpu = 0x1000B000u;
    uint32_t &chcr = m_ioRegisters[kFromIpu];
    if ((chcr & 0x100u) == 0u)
        return;
    uint32_t &madr = m_ioRegisters[kFromIpu + 0x10u];
    uint32_t &qwc = m_ioRegisters[kFromIpu + 0x20u];
    // fromIPU stays active until the decoder has produced the requested quadwords.
    uint32_t drainedTo = 0u;
    while ((qwc & 0xFFFFu) != 0u && m_ipu.outputBytes() >= 16u)
    {
        alignas(16) uint8_t quadword[16];
        m_ipu.takeOutput(quadword, sizeof(quadword));
        const uint32_t eeAddress = ps2DmacAddressToEe(madr);
        const bool scratch = isScratchpad(eeAddress);
        const uint32_t offset = translateAddress(eeAddress);
        uint8_t *base = scratch ? m_scratchpad : m_rdram;
        const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        if (offset + 16u > limit)
            break;
        std::memcpy(base + offset, quadword, sizeof(quadword));
        if (!scratch)
            markModified(offset, sizeof(quadword));
        madr += 16u;
        qwc = (qwc & 0xFFFF0000u) | ((qwc & 0xFFFFu) - 1u);
        if (!scratch)
            drainedTo = offset + 16u;
    }
    if (drainedTo != 0u)
        advanceDmaStallAddress(kStallSourceFromIpu, drainedTo);
    if ((qwc & 0xFFFFu) == 0u)
        completeDmacChannel(kFromIpu, 3u);
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

static void mtvuPush(PS2Memory &mem, MtvuJob &&job);

// A transfer's bytes, copied out so the EE may reuse its buffer.
template <typename Transfer>
static bool mtvuTakeBlock(PS2Memory &mem, Transfer &p, uint8_t *scratchpad, std::vector<uint8_t> &block)
{
    if (!p.chainData.empty())
    {
        block = std::move(p.chainData);
        return true;
    }
    if (p.qwc == 0u)
        return false;
    uint32_t srcPhys = 0u;
    try
    {
        srcPhys = mem.translateAddress(p.srcAddr);
    }
    catch (const std::exception &)
    {
        return false;
    }
    uint32_t bytesLeft = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(p.qwc) * 16ull, 0x7FFFFFF0ull));
    block = transferBuffers().take(bytesLeft);
    uint8_t *out = block.data();
    const uint8_t *base = p.fromScratchpad ? scratchpad : mem.getRDRAM();
    const uint32_t size = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
    while (bytesLeft > 0u)
    {
        if (srcPhys >= size)
            srcPhys = 0u;
        const uint32_t chunk = std::min(bytesLeft, size - srcPhys);
        if (chunk == 0u)
            break;
        std::memcpy(out, base + srcPhys, chunk);
        out += chunk;
        bytesLeft -= chunk;
        srcPhys += chunk;
    }
    return true;
}

// Eager mode: queue the pending GIF and VIF1 transfers behind whatever the worker still has, in the order the
// EE would have run them itself. The caller reports them complete.
static void mtvuEnqueueEager(PS2Memory &mem)
{
    MtvuJob job;
    for (auto &p : mem.m_pendingGifTransfers)
    {
        std::vector<uint8_t> block;
        if (!mtvuTakeBlock(mem, p, mem.m_scratchpad, block))
            continue;
        mem.m_seenGifCopy = true;
        mem.m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        job.gifBlocks.push_back(std::move(block));
    }
    mem.m_pendingGifTransfers.clear();
    for (auto &p : mem.m_pendingVif1Transfers)
    {
        std::vector<uint8_t> block;
        if (mtvuTakeBlock(mem, p, mem.m_scratchpad, block))
            job.blocks.push_back(std::move(block));
    }
    mem.m_pendingVif1Transfers.clear();
    mtvuPush(mem, std::move(job));
}

// PS2X_MTVU: hand the pending VIF1 transfers to the worker. The payload is copied now (chain
// transfers were already copied when the chain was walked), so the EE may reuse its buffers.
static void mtvuEnqueueVif1(PS2Memory &mem)
{
    MtvuWorker &w = mtvuWorker();
    ps2mtvu::sync("vif1-kick"); // one VIF1 transfer in flight at a time, like CHCR.STR

    MtvuJob job;
    for (auto &p : mem.m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            job.blocks.push_back(std::move(p.chainData));
            continue;
        }
        if (p.qwc == 0u)
            continue;
        uint32_t srcPhys = 0u;
        try
        {
            srcPhys = mem.translateAddress(p.srcAddr);
        }
        catch (const std::exception &)
        {
            continue;
        }
        const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
        uint32_t bytesLeft = bytes64 > 0x7FFFFFFFull ? 0x7FFFFFFFu : static_cast<uint32_t>(bytes64);
        std::vector<uint8_t> block;
        block.reserve(bytesLeft);
        const uint8_t *base = p.fromScratchpad ? mem.m_scratchpad : mem.getRDRAM();
        const uint32_t size = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        while (bytesLeft > 0u)
        {
            if (srcPhys >= size)
                srcPhys = 0u;
            const uint32_t chunk = std::min(bytesLeft, size - srcPhys);
            if (chunk == 0u)
                break;
            block.insert(block.end(), base + srcPhys, base + srcPhys + chunk);
            bytesLeft -= chunk;
            srcPhys += chunk;
        }
        job.blocks.push_back(std::move(block));
    }
    mem.m_pendingVif1Transfers.clear();
    job.raiseCompletion = mem.m_stalledDrainChannel != 0x10009000u;
    mtvuPush(mem, std::move(job));
}

static void mtvuPush(PS2Memory &mem, MtvuJob &&job)
{
    MtvuWorker &w = mtvuWorker();
    std::unique_lock<std::mutex> lock(w.m);
    job.fbrst = w.fbrstSource ? w.fbrstSource() : 0u;
    if (w.owner != &mem)
    {
        PS2Memory *self = &mem;
        w.owner = self;
        w.eeThread = std::this_thread::get_id();
        w.process = [self](const std::vector<uint8_t> &block)
        { self->processVIF1Data(block.data(), static_cast<uint32_t>(block.size())); };
        w.processGif = [self](const std::vector<uint8_t> &block)
        { self->submitGifPacket(GifPathId::Path3, block.data(), static_cast<uint32_t>(block.size()), false); };
        w.afterJob = [self]()
        {
            if (self->m_gifArbiter)
                self->m_gifArbiter->drain();
        };
        w.finishOne = [self]()
        {
            constexpr uint32_t kVif1Channel = 0x10009000u;
            constexpr uint32_t kDStat = 0x1000E010u;
            uint32_t dstat = self->m_ioRegisters.count(kDStat) ? self->m_ioRegisters[kDStat] : 0u;
            dstat |= 1u << 1u;
            if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                dstat |= 1u << 31;
            else
                dstat &= ~(1u << 31);
            self->m_ioRegisters[kDStat] = dstat;
            self->queueCompletedDmacCause(1u);
            self->m_ioRegisters[kVif1Channel + 0x00] &= ~0x100u;
            self->m_ioRegisters[kVif1Channel + 0x20] = 0u;
        };
        if (!w.thread.joinable())
            w.thread = std::thread(mtvuWorkerLoop);
    }
    job.queued = std::chrono::steady_clock::now();
    w.jobs.push_back(std::move(job));
    w.outstanding.fetch_add(1u, std::memory_order_release);
    lock.unlock();
    w.workCv.notify_one();
}

void PS2Memory::processPendingTransfers()
{
    // PS2X_MTVU: a VIF0-only batch shares nothing with the VIF1/VU1 worker (VIF0 has no GIF
    // output), so it neither waits for the worker nor drains the GIF arbiter the worker feeds.
    bool mtvuSkipArbiterDrain = false;
    const bool mtvuEager = ps2mtvu::eager() && m_gifArbiter != nullptr && m_pendingVif0Transfers.empty() &&
                           (!m_pendingVif1Transfers.empty() || !m_pendingGifTransfers.empty());
    const bool eagerVif1 = mtvuEager && !m_pendingVif1Transfers.empty();
    if (mtvuEager)
        mtvuSkipArbiterDrain = true;
    else if (ps2mtvu::enabled())
    {
        if (!m_pendingVif1Transfers.empty() && m_pendingGifTransfers.empty() && m_pendingVif0Transfers.empty())
        {
            mtvuEnqueueVif1(*this);
            return;
        }
        if (!m_pendingVif1Transfers.empty() || !m_pendingGifTransfers.empty())
            ps2mtvu::sync("other-transfer");
        else
            mtvuSkipArbiterDrain = true;
    }

    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }
    if (mtvuEager)
        mtvuEnqueueEager(*this); // takes both lists: the loops below have nothing left to do

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = eagerVif1 || !m_pendingVif1Transfers.empty();
    const uint64_t mokVif1T0 = (g_mokVif1Gap.enabled && hadVif1) ? __rdtsc() : 0u;
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (m_gifArbiter && !mtvuSkipArbiterDrain)
        m_gifArbiter->drain();
    if (mokVif1T0 != 0u)
        g_mokVif1Gap.work(mokVif1T0, __rdtsc());

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif && m_stalledDrainChannel != GIF_CHANNEL)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1 && m_stalledDrainChannel != VIF1_CHANNEL)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

extern thread_local bool t_mokGifDrainsNext; // ps2_gif_arbiter.cpp

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    static const bool traceTitleFont = std::getenv("PS2X_TRACE_TITLE_FONT") != nullptr;
    if (traceTitleFont && sizeBytes >= 32700u && sizeBytes <= 34000u)
    {
        static std::atomic<uint32_t> gifSubCount{0u};
        const uint32_t n = gifSubCount.fetch_add(1u, std::memory_order_relaxed);
        if (n < 3000u)
        {
            uint64_t first8 = 0u;
            std::memcpy(&first8, data, sizeof(first8));
            std::fprintf(stderr, "[gif-sub] n=%u path=%u size=%u first8=%016llx\n",
                         n, static_cast<unsigned>(pathId), sizeBytes,
                         static_cast<unsigned long long>(first8));
        }
    }

    if (pathId == GifPathId::Path1)
    {
        // Widescreen: keep the 2D overlay at its 4:3 shape (mok_hud_aspect.cpp).
        thread_local std::vector<uint8_t> hudPacket;
        if (mokhud::transformPath1(data, sizeBytes, hudPacket))
            data = hudPacket.data();
    }

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter)
    {
        t_mokGifDrainsNext = drainImmediately;
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
        t_mokGifDrainsNext = false;
    }
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t dmaAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            // Tag addresses come straight from DMA tags, where bit 31 selects scratchpad.
            const uint32_t guestAddr = ps2DmacAddressToEe(dmaAddr);
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 4u && dmaStallBlocks(GIF_CHANNEL, ps2DmacAddressToEe(payloadTag.addr), payloadTag.qwc))
        return false; // let the general chain walker park on the stall
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    if (std::getenv("MOK_IMG_TRACE"))
    {
        std::fprintf(stderr, "[mok-img] native dbp=%u dpsm=0x%x rrw=%u rrh=%u guestSrc=0x%08x bytes=%u\n",
                     static_cast<unsigned>((setupRegs[0] >> 32u) & 0x3FFFu),
                     static_cast<unsigned>((setupRegs[0] >> 56u) & 0x3Fu),
                     static_cast<unsigned>(setupRegs[2] & 0xFFFu),
                     static_cast<unsigned>((setupRegs[2] >> 32u) & 0xFFFu),
                     imageDataAddr, imageBytes);
    }
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t dmaAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            // Tag addresses come straight from DMA tags, where bit 31 selects scratchpad.
            const uint32_t guestAddr = ps2DmacAddressToEe(dmaAddr);
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    // sceGsSyncPath polls VIF1_STAT and GIF_STAT for idle every frame. In eager mode a kicked transfer is
    // already complete to the EE and the worker never changes the busy bits, so there is nothing to wait for.
    const bool idlePoll = ps2mtvu::eager() && (address == 0x10003C00u || address == 0x10003020u);
    if (ps2mtvu::enabled() && !idlePoll && mtvuSyncRange(address))
        ps2mtvu::sync(mtvuAddrName(address, "r"));
    if (g_mokVif1Gap.enabled && g_mokVif1Gap.gapStart != 0u &&
        ((address >= 0x10008000u && address < 0x1000F000u) || (address >= 0x10003800u && address < 0x10004000u) ||
         (address >= 0x12000000u && address < 0x12002000u)))
    {
        static uint32_t s_seen[64]; static uint64_t s_count[64]; static uint64_t s_total = 0;
        for (int k = 0; k < 64; ++k) { if (s_seen[k] == address || s_seen[k] == 0u) { s_seen[k] = address; ++s_count[k]; break; } }
        if ((++s_total % 5000u) == 0u)
            for (int k = 0; k < 64 && s_seen[k]; ++k)
                std::fprintf(stderr, "[vif1-gap-read] 0x%08x %llu\n", s_seen[k], (unsigned long long)s_count[k]);
        g_mokVif1Gap.close(false);
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= Ps2Ipu::kRegCmd && address < Ps2Ipu::kRegTop + 0x10u)
    {
        // Pollers wait for BUSY to clear, which needs fromIPU to keep draining output.
        serviceIpuDma();
        return m_ipu.readRegister(address);
    }

    if (address == 0x1000E010u || (address >= 0x1000B000u && address < 0x1000B040u))
    {
        serviceIpuDma();
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        // VIF0 register window. The DMA/VIF0 interpreter keeps these in vif0_regs, so the guest has
        // to be able to read them back: the marker fence idiom below (send a stream ending in
        // VIFcode MARK, then poll VIF0_MARK for the sentinel) needs real values or it spins forever.
        const uint32_t offset = address - 0x10003800u;
        switch (offset)
        {
        case 0x000u:
            return vif0_regs.stat;
        case 0x010u:
            return vif0_regs.fbrst;
        case 0x020u:
            return vif0_regs.err;
        case 0x030u:
            return vif0_regs.mark;
        case 0x040u:
            return vif0_regs.cycle;
        case 0x050u:
            return vif0_regs.mode;
        case 0x060u:
            return vif0_regs.num;
        case 0x070u:
            return vif0_regs.mask;
        case 0x080u:
            return vif0_regs.code;
        case 0x090u:
            return vif0_regs.itops;
        case 0x0B0u:
            return vif0_regs.base;
        case 0x0C0u:
            return vif0_regs.ofst;
        case 0x0D0u:
            return vif0_regs.itop;
        case 0x0E0u:
            return vif0_regs.top;
        case 0x0F0u:
            return vif0_regs.tops;
        default:
            if (offset >= 0x100u && offset < 0x140u)
                return vif0_regs.row[(offset - 0x100u) >> 2u];
            if (offset >= 0x140u && offset < 0x180u)
                return vif0_regs.col[(offset - 0x140u) >> 2u];
            return 0u;
        }
    }

    if ((address == 0x1000A000u || address == 0x10009000u))
    {
        const auto chcrIt = m_ioRegisters.find(address);
        if (chcrIt != m_ioRegisters.end() && (chcrIt->second & 0x100u) != 0u)
        {
            g_dmaBusyReads.fetch_add(1u, std::memory_order_relaxed);
            if (m_stalledDrainChannel == address)
                g_dmaStalledBusyReads.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            // IPU channels finish only when the decoder has consumed or produced the data, so report STR as-is.
            if (address == 0x1000B000u || address == 0x1000B400u)
            {
                serviceIpuDma();
                return m_ioRegisters[address];
            }
            // A drain parked on DMAC stall control is genuinely still running.
            if (address == m_stalledDrainChannel)
                return m_ioRegisters[address];
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
