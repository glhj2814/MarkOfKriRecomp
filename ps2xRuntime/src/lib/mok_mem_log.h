#pragma once

// Memory log for play tests: with PS2X_PC_DEBUG=1, one "[mem]" line every 30 s from a thread of its own.
// The counters are written with relaxed atomics by the code that owns the memory; nobody waits on them.
// memLogStart is defined in gs/gs_gpu_raster.cpp (it needs windows.h, which clashes with raylib elsewhere).

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mokpc
{
    struct MemGauges
    {
        std::atomic<uint64_t> ringBytes{0};     // D3D11 upload rings as created; the driver keeps several copies of each
        std::atomic<uint32_t> ringsCreated{0};  // goes up again only when a ring had to grow or a renderer was made
        std::atomic<uint32_t> ringWraps{0};     // each wrap may add a driver copy
        std::atomic<uint32_t> maxBatchPrims{0}; // largest batch so far
        std::atomic<uint32_t> gsQueueMax{0};    // most GS commands queued at once
        std::atomic<uint64_t> gsDataMax{0};     // most payload bytes queued at once (textures, primitive lists)
        std::atomic<uint64_t> gifPoolBytes{0};  // kept GIF packet buffers, all threads
    };
    inline MemGauges g_mem;

    template <typename T>
    inline void memPeak(std::atomic<T> &gauge, T value)
    {
        T seen = gauge.load(std::memory_order_relaxed);
        while (seen < value && !gauge.compare_exchange_weak(seen, value, std::memory_order_relaxed))
        {
        }
    }

    void memLogStart(); // any number of calls; does nothing without PS2X_PC_DEBUG=1
}
