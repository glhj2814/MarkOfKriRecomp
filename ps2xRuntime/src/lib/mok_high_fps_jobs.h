#pragma once
// A few helper threads for the high frame rate worker (mok_high_fps.cpp): it hands out numbered pieces of work, may use
// the finished ones in order while the rest is still being made, and makes pieces itself instead of waiting.
// One thread hands out work. The work function must not throw.

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mokhfps
{
    // On CPUs with two kinds of cores: the slow ones. The game keeps itself to the fast ones (HostSampler.cpp), so these
    // are free. Empty on other CPUs.
    inline std::vector<unsigned long> efficiencyCores()
    {
        std::vector<unsigned long> ids;
#if defined(_WIN32)
        ULONG length = 0;
        GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
        std::vector<uint8_t> buffer(length);
        if (length == 0 || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), length, &length, GetCurrentProcess(), 0))
            return ids;
        const auto each = [&](auto &&fn) {
            for (ULONG at = 0; at + sizeof(SYSTEM_CPU_SET_INFORMATION) <= length;)
            {
                const auto *e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION *>(buffer.data() + at);
                if (e->Size == 0)
                    break;
                if (e->Type == CpuSetInformation)
                    fn(*e);
                at += e->Size;
            }
        };
        int best = 0, worst = 255;
        each([&](const SYSTEM_CPU_SET_INFORMATION &e) {
            best = std::max<int>(best, e.CpuSet.EfficiencyClass);
            worst = std::min<int>(worst, e.CpuSet.EfficiencyClass);
        });
        if (best > worst)
            each([&](const SYSTEM_CPU_SET_INFORMATION &e) {
                if (e.CpuSet.EfficiencyClass == worst)
                    ids.push_back(e.CpuSet.Id);
            });
#endif
        return ids;
    }

    class Helpers
    {
        struct Work
        {
            std::function<void(uint32_t)> make;
            uint32_t count = 0;
            std::atomic<uint32_t> next{0}, done{0};
            std::unique_ptr<std::atomic<uint8_t>[]> ready;

            bool step() noexcept
            {
                const uint32_t k = next.fetch_add(1u);
                if (k >= count)
                    return false;
                make(k);
                ready[k].store(1u, std::memory_order_release);
                done.fetch_add(1u, std::memory_order_release);
                return true;
            }
        };

    public:
        // Never destroyed while threads run: keep it in an object that lives until the process ends.
        // cores: where they run; empty: wherever the rest of the game does, below its priority.
        Helpers(uint32_t threads, std::vector<unsigned long> cores) : m_cores(std::move(cores))
        {
            for (uint32_t i = 0; i < threads; ++i)
                std::thread([this] { run(); }).detach();
        }

        class Batch
        {
        public:
            Batch(Helpers &helpers, uint32_t count, std::function<void(uint32_t)> make) : m_work(std::make_shared<Work>())
            {
                m_work->make = std::move(make);
                m_work->count = count;
                m_work->ready = std::make_unique<std::atomic<uint8_t>[]>(count);
                if (count > 1u)
                    helpers.start(m_work);
            }
            Batch(const Batch &) = delete;
            Batch &operator=(const Batch &) = delete;
            // Whatever was started is finished; what nobody has started is dropped.
            ~Batch()
            {
                const uint32_t started = std::min(m_work->next.exchange(m_work->count), m_work->count);
                while (m_work->done.load(std::memory_order_acquire) < started)
                    std::this_thread::yield();
            }
            // Until piece k is there.
            void wait(uint32_t k)
            {
                while (m_work->ready[k].load(std::memory_order_acquire) == 0u)
                    if (!m_work->step())
                        std::this_thread::yield();
            }
            void waitAll()
            {
                while (m_work->step())
                    ;
                while (m_work->done.load(std::memory_order_acquire) < m_work->count)
                    std::this_thread::yield();
            }

        private:
            std::shared_ptr<Work> m_work;
        };

        void operator()(uint32_t count, std::function<void(uint32_t)> make) { Batch(*this, count, std::move(make)).waitAll(); }

    private:
        void start(const std::shared_ptr<Work> &work)
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_work = work;
                ++m_serial;
            }
            m_wake.notify_all();
        }
        void run()
        {
#if defined(_WIN32)
            if (m_cores.empty() || !SetThreadSelectedCpuSets(GetCurrentThread(), m_cores.data(), static_cast<ULONG>(m_cores.size())))
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // as the worker: the game comes first
#endif
            uint64_t seen = 0;
            for (;;)
            {
                std::shared_ptr<Work> work;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_wake.wait(lock, [&] { return m_serial != seen; });
                    seen = m_serial;
                    work = m_work;
                }
                while (work->step())
                    ;
            }
        }

        const std::vector<unsigned long> m_cores;
        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::shared_ptr<Work> m_work;
        uint64_t m_serial = 0;
    };
}
