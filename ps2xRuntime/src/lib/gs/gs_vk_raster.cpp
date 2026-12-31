#include "runtime/gs/gs_hires.h"
#include "gs_vk_raster.h"
#include "mok_crash_report.h"
#include "runtime/mok_renderers.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gsvk
{
    namespace
    {
        std::atomic<bool> g_preferred{false};
        thread_local bool t_secondary = false;
    }
    void setSecondary(bool secondary) { t_secondary = secondary; }
    void setPreferred(bool vulkan) { g_preferred.store(vulkan); }
    bool preferred()
    {
        const char *e = std::getenv("PS2X_GS_RASTER");
        const int forced = e ? mokrenderer::find(e) : mokrenderer::kProcessor;
        const int wanted = forced != mokrenderer::kProcessor ? forced : g_preferred.load() ? mokrenderer::kVulkan : mokrenderer::kD3D11;
        const int used = mokrenderer::effective(wanted, MOK_BUILT_RENDERERS);
        if (forced != mokrenderer::kProcessor && used != forced)
            std::fprintf(stderr, "[renderer] %s is not in this build (built: %s)\n", mokrenderer::kRenderers[forced].id,
                         mokrenderer::listOf(MOK_BUILT_RENDERERS).c_str());
        return used == mokrenderer::kVulkan;
    }
    std::unique_ptr<GSGpuRaster> CreateGsRaster(uint8_t *vram)
    {
        // The first choice holds for the process: the Vulkan functions are loaded for one device, and a second GS renderer
        // must hand its pictures over the way the first one does.
        static const bool s_vulkan = preferred();
        static std::atomic<bool> s_unavailable{false};
        if (s_vulkan && !s_unavailable.load())
        {
            if (std::unique_ptr<GSGpuRaster> r = Create(vram))
                return r;
            if (t_secondary) // no memory for a second one, say: the game's own goes on
                return nullptr;
            s_unavailable.store(true);
            if (MOK_BUILT_D3D11)
                std::fprintf(stderr, "[gs:vk] not available, using Direct3D 11\n");
        }
        std::unique_ptr<GSGpuRaster> r = GSGpuRaster::Create(vram);
        // The launcher looks for this line (launcher_renderers.cpp).
        if (!r && !t_secondary)
        {
            const unsigned built = MOK_BUILT_RENDERERS;
            if (built)
                std::fprintf(stderr, "[renderer] %s failed, drawing on the processor\n", (s_vulkan ? mokrenderer::listOf(built) : std::string("d3d11")).c_str());
            else
                std::fprintf(stderr, "[renderer] only the processor renderer is in this build\n");
        }
        return r;
    }
}

#if !defined(MOK_ENABLE_VULKAN) || !MOK_ENABLE_VULKAN

std::unique_ptr<GSGpuRaster> gsvk::Create(uint8_t *) { return nullptr; }
size_t gsvk::QueueSame(GSGpuRaster &, const GSPreparedPrim *, size_t) { return 0u; }
void gsvk::From(GSGpuRaster &, const GSPreparedPrim *) {}
bool gsvk::DrawIfGpuIdle(GSGpuRaster &raster)
{
    raster.Flush();
    return true;
}

#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../vk/vk_shared_device.h"

#include <vk_mem_alloc.h>

#include "gs_vk_spirv.h"
#include "gs_vk_move_spirv.h"
#include "gs_vk_rt_spirv.h"
#include "runtime/gs/gs_ray_tracing.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <span>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
    using Clock = std::chrono::steady_clock;
    double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

    constexpr uint32_t kPageSize = 8192u;
    constexpr uint32_t kPageCount = 512u;
    constexpr uint32_t kVramBytes = kPageSize * kPageCount;
    constexpr uint32_t kTileShift = 4u;
    constexpr uint32_t kTilesPerRow = 2048u >> kTileShift;
    constexpr uint32_t kTileCount = kTilesPerRow * kTilesPerRow;
    constexpr uint32_t kMaxBatchPrims = 1u << 16;
    constexpr uint32_t kMaxHeldPrims = 1u << 13; // DrawIfGpuIdle: more than this is drawn even while the GPU is busy
    constexpr uint32_t kFewPrims = 1u << 10;
    constexpr uint64_t kUploadRingBytes = 64ull << 20;
    constexpr uint64_t kWaitNs = 5'000'000'000ull; // a GPU that takes longer has hung

    bool statsEnabled()
    {
        static const bool on = std::getenv("PS2X_GS_STATS") != nullptr;
        return on;
    }
    uint32_t envCount(const char *name, uint32_t fallback)
    {
        const char *e = std::getenv(name);
        return e ? static_cast<uint32_t>(std::max(1, std::atoi(e))) : fallback;
    }
    const char *resultText(VkResult r) { return mokvk::resultName(r); }

    // Everything the renderer keeps on the device; shared with the picture ring, which the window may hold longer.
    struct Gpu
    {
        std::shared_ptr<mokvk::SharedDevice> dev;
        VmaAllocator vma = VK_NULL_HANDLE;
        ~Gpu()
        {
            if (vma)
                vmaDestroyAllocator(vma);
        }
    };

    struct Buffer
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        uint8_t *mapped = nullptr;
        VkDeviceSize size = 0;
        bool coherent = true;
    };

    // One queue of the GS thread: a ring of command buffers, each submission signalling the next value of a timeline.
    struct Queue
    {
        static constexpr uint32_t kSlots = 64u;
        VkQueue queue = VK_NULL_HANDLE;
        std::mutex *queueMutex = nullptr;
        uint32_t family = 0u;
        VkSemaphore timeline = VK_NULL_HANDLE;
        std::array<VkCommandPool, kSlots> pools{};
        std::array<VkCommandBuffer, kSlots> cmds{};
        std::array<uint64_t, kSlots> values{};
        uint32_t slot = 0u;
        bool open = false;
        bool dirty = false; // work recorded since the last barrier
        std::atomic<uint64_t> submitted{0u};
        uint64_t completed = 0u; // last value seen
        uint32_t batches = 0u;   // since the last submission
        VkSemaphore waitFor = VK_NULL_HANDLE; // another queue's timeline the next submission waits for (once)
        uint64_t waitValue = 0u;

        // Timestamps: pairs around each dispatch, read back when their submission is done.
        static constexpr uint32_t kTimers = 256u;
        VkQueryPool queries = VK_NULL_HANDLE;
        struct Timer
        {
            uint64_t value = 0u;
            std::string what;
        };
        std::array<Timer, kTimers> timers;
        uint32_t timerHead = 0u, timerTail = 0u;
    };

    // The pictures the window shows. The window keeps a reference while it samples them (ShareInfo::owner).
    struct Ring
    {
        std::shared_ptr<Gpu> gpu;
        struct Slot
        {
            VkImage image = VK_NULL_HANDLE;
            VmaAllocation memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
        };
        std::array<Slot, GSGpuRaster::kShareSlots> slots;
        uint32_t width = 0u, height = 0u;
        ~Ring()
        {
            for (Slot &s : slots)
            {
                if (s.view)
                    vkDestroyImageView(gpu->dev->device, s.view, nullptr);
                if (s.image)
                    vmaDestroyImage(gpu->vma, s.image, s.memory);
            }
        }
    };

    enum Binding : uint32_t // -fvk-u-shift 10: u0 is 10, u1 is 11; t0..t6 keep their numbers
    {
        kBindSwz = 0u,
        kBindPrims,
        kBindStates,
        kBindClut,
        kBindTiles,
        kBindTilePrims,
        kBindCpuMem,
        kBindVram = 10u,
        kBindOut = 11u,
    };

    constexpr uint32_t kSharpScales = gshires::kMaxScale - 1u;
    enum Pipe : uint32_t
    {
        kPipeNative = 0u,
        kPipeResolveImage,
        kPipeResolveBuffer,
        kPipeMove, // gs_vk_move.hlsl
        // One for each resolution, 2x to 8x.
        kPipeSharp2,
        kPipeAniso2 = kPipeSharp2 + kSharpScales,
        kPipeFast2 = kPipeAniso2 + kSharpScales, // what nearly everything is drawn with (FAST in gs_gpu_raster.cpp)
        kPipeFastAniso2 = kPipeFast2 + kSharpScales,
        kPipePicture2 = kPipeFastAniso2 + kSharpScales, // as kPipeFast, for textures that the GPU drew itself (PICTURE in gs_gpu_raster.cpp)
        kPipeCount = kPipePicture2 + kSharpScales,
    };
    // The resolution a pipeline is for; 0: any.
    constexpr uint32_t scaleOf(uint32_t pipe) { return pipe < kPipeSharp2 ? 0u : 2u + (pipe - kPipeSharp2) % kSharpScales; }

    // One copy at a time on a thread of its own. Whoever needs it finished does it itself when the thread has not begun.
    class Copier
    {
    public:
        ~Copier()
        {
            Finish();
            if (!thread.joinable())
                return;
            state.store(kQuit);
            state.notify_all();
            thread.join();
        }
        void Start(void *to, const void *from, size_t bytes)
        {
            Finish();
            if (!thread.joinable())
                thread = std::thread([this] { Run(); });
            dst = to, src = from, size = bytes;
            state.store(kPosted, std::memory_order_release);
            state.notify_one();
        }
        void Finish()
        {
            uint32_t was = kPosted;
            if (state.compare_exchange_strong(was, kRunning, std::memory_order_acq_rel))
            {
                std::memcpy(dst, src, size);
                state.store(kIdle, std::memory_order_release);
                return;
            }
            while ((was = state.load(std::memory_order_acquire)) == kRunning)
                state.wait(kRunning);
        }

    private:
        static constexpr uint32_t kIdle = 0u, kPosted = 1u, kRunning = 2u, kQuit = 3u;
        void Run()
        {
            for (;;)
            {
                uint32_t was = kPosted;
                if (state.compare_exchange_strong(was, kRunning, std::memory_order_acq_rel))
                {
                    std::memcpy(dst, src, size);
                    state.store(kIdle, std::memory_order_release);
                    state.notify_all();
                    continue;
                }
                if (was == kQuit)
                    return;
                state.wait(was);
            }
        }
        std::atomic<uint32_t> state{kIdle};
        void *dst = nullptr;
        const void *src = nullptr;
        size_t size = 0u;
        std::thread thread;
    };

    class GSVkRaster final : public GSGpuRaster
    {
    public:
        ~GSVkRaster() override;
        bool Init(uint8_t *memory);

        void CpuRead(uint32_t first, uint32_t count) override;
        void CpuWrite(uint32_t first, uint32_t count, bool planesFollow) override;
        void Queue(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey, const PageAccess *writes, uint32_t writeCount,
                   const PageAccess *reads, uint32_t readCount, bool shadowOnly) override;
        size_t QueueSame(const GSPreparedPrim *prims, size_t count);
        void Flush() override
        {
            if (!pendingPrims.empty())
                ++stats.flushOther;
            Draw();
        }
        bool DrawIfGpuIdle()
        {
            GpuQueue &q = scale > 1u ? sharp : native; // the one with the long work
            // Small batches are gathered for up to a millisecond: their cost is mostly in the dispatch.
            const auto now = Clock::now();
            if (pendingPrims.size() < kMaxHeldPrims && ((pendingPrims.size() < kFewPrims && now - lastIdleDraw < std::chrono::milliseconds(1)) || !Reached(q, q.submitted.load())))
                return false;
            lastIdleDraw = now;
            Flush();
            Submit(q);
            if (&q != &native && Reached(native, native.submitted.load()))
                Submit(native);
            return true;
        }
        Clock::time_point lastIdleDraw{};
        uint32_t PendingPrimitives() const override { return static_cast<uint32_t>(pendingPrims.size()); }
        bool IsVulkan() const override { return true; }
        const char *AdapterName() const override { return dev->props.deviceName; }
        void PrintStats(double perSecond) override;
        uint32_t SetScale(uint32_t scale) override;
        uint32_t Scale() const override { return scale; }
        void SetAniso(uint32_t samples) override;
        bool Resolve(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint8_t> &out) override;
        bool LowEndAdapter() const override { return lowEnd; }
        uint32_t HighestScale() const override { return gshires::highestScale(lowEnd, dev->localBytes, dev->props.limits.maxStorageBufferRange); }
        bool HiResShadersReady() const override;
        bool EnsureShareRing(uint32_t width, uint32_t height) override;
        uint32_t SetBodies(uint32_t count, const GSPreparedPrim *const (&list)[kMaxBodies - 1u]) override;
        bool ResolveBodyToSlot(uint32_t body, uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t &fenceValue) override;
        void From(const GSPreparedPrim *prim) { source = prim; }
        bool SetMoving(const float *at, const GSPreparedPrim *lead, const GSOlderPrim *older) override;
        bool ResolveToSlot(uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t &fenceValue) override;
        bool GetShareInfo(ShareInfo &out) const override;
        uint64_t AdapterLuid() const override { return dev->luid; }
        bool FenceReached(uint64_t value) const override;
        Load TakeLoad() override;
        bool WaitFence(uint64_t value, uint32_t milliseconds) const override;
        uint64_t SpanGeneration(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const override;
        uint64_t HashPlanes() override;
        void CpuReplace(uint32_t first, uint32_t count) override;
        bool DeferRead(uint32_t first, uint32_t count, uint32_t busy, uint32_t &slot) override;
        bool TakeDeferred(uint32_t slot, uint8_t *image) override;
        void SetReadbackTag(uint32_t why, uint32_t base, uint32_t psm, uint32_t width, uint32_t height) override { readbackTag = {why, base, psm, width, height}; }
        bool CapturePages(const uint8_t (&want)[512], uint8_t *dst) override;
        uint32_t NativePages(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t &total) const override;
        uint32_t FirstNativePage(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const override;

    private:
        using GpuQueue = ::Queue;

        // ---- Device ----
        std::shared_ptr<Gpu> gpu;
        mokvk::SharedDevice *dev = nullptr;
        VkDevice device = VK_NULL_HANDLE;
        GpuQueue native, sharp;
        bool lowEnd = false;
        std::atomic<bool> lost{false};

        void Fail(const char *what, VkResult r)
        {
            if (!lost.exchange(true))
                std::fprintf(stderr, "[gs:vk] %s failed: %s; the picture stops here\n", what, resultText(r));
        }

        bool MakeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, VmaAllocationCreateFlags flags)
        {
            DestroyBuffer(b);
            const uint32_t families[2] = {native.family, sharp.family};
            VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            ci.size = size;
            ci.usage = usage;
            if (families[0] != families[1])
            {
                ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
                ci.queueFamilyIndexCount = 2u;
                ci.pQueueFamilyIndices = families;
            }
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            ai.flags = flags;
            VmaAllocationInfo info{};
            const VkResult r = vmaCreateBuffer(gpu->vma, &ci, &ai, &b.buffer, &b.memory, &info);
            if (r != VK_SUCCESS)
            {
                std::fprintf(stderr, "[gs:vk] no memory for a buffer of %llu bytes (%s)\n", static_cast<unsigned long long>(size), resultText(r));
                b = Buffer{};
                return false;
            }
            VkMemoryPropertyFlags props = 0;
            vmaGetAllocationMemoryProperties(gpu->vma, b.memory, &props);
            b.coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
            b.mapped = static_cast<uint8_t *>(info.pMappedData);
            b.size = size;
            return true;
        }
        bool MakeReadback(Buffer &b, VkDeviceSize size)
        {
            return MakeBuffer(b, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
        }
        void DestroyBuffer(Buffer &b)
        {
            if (b.buffer)
                vmaDestroyBuffer(gpu->vma, b.buffer, b.memory);
            b = Buffer{};
        }
        void Invalidate(const Buffer &b)
        {
            if (!b.coherent)
                vmaInvalidateAllocation(gpu->vma, b.memory, 0, VK_WHOLE_SIZE);
        }

        // ---- Queues ----
        bool InitQueue(GpuQueue &q, uint32_t which)
        {
            q.queue = dev->computeQueue[which];
            q.queueMutex = &dev->computeMutex[which];
            q.family = dev->computeFamily[which];
            VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
            if (vkCreateSemaphore(device, &sci, nullptr, &q.timeline) != VK_SUCCESS)
                return false;
            for (uint32_t i = 0; i < GpuQueue::kSlots; ++i)
            {
                VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
                pci.queueFamilyIndex = q.family;
                if (vkCreateCommandPool(device, &pci, nullptr, &q.pools[i]) != VK_SUCCESS)
                    return false;
                VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                ai.commandPool = q.pools[i];
                ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                ai.commandBufferCount = 1u;
                if (vkAllocateCommandBuffers(device, &ai, &q.cmds[i]) != VK_SUCCESS)
                    return false;
            }
            VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qci.queryCount = GpuQueue::kTimers * 2u;
            return vkCreateQueryPool(device, &qci, nullptr, &q.queries) == VK_SUCCESS;
        }
        void DestroyQueue(GpuQueue &q)
        {
            for (VkCommandPool pool : q.pools)
                if (pool)
                    vkDestroyCommandPool(device, pool, nullptr);
            if (q.queries)
                vkDestroyQueryPool(device, q.queries, nullptr);
            if (q.timeline)
                vkDestroySemaphore(device, q.timeline, nullptr);
        }
        bool Reached(GpuQueue &q, uint64_t value)
        {
            if (q.completed < value)
                vkGetSemaphoreCounterValue(device, q.timeline, &q.completed);
            return q.completed >= value;
        }
        // Waits for a value, submitting what is still open when the value is that submission's.
        bool Wait(GpuQueue &q, uint64_t value, uint64_t timeout = kWaitNs)
        {
            if (value > q.submitted.load())
                Submit(q);
            if (Reached(q, value))
                return true;
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1u;
            wi.pSemaphores = &q.timeline;
            wi.pValues = &value;
            const VkResult r = vkWaitSemaphores(device, &wi, timeout);
            if (r != VK_SUCCESS)
            {
                if (r != VK_TIMEOUT || timeout == kWaitNs)
                    Fail("waiting for the GPU", r);
                return false;
            }
            q.completed = std::max(q.completed, value);
            return true;
        }
        uint64_t NextValue(const GpuQueue &q) const { return q.submitted.load() + 1u; } // of the commands being recorded
        VkCommandBuffer Cmd(GpuQueue &q)
        {
            if (q.open)
                return q.cmds[q.slot];
            q.slot = (q.slot + 1u) % GpuQueue::kSlots;
            Wait(q, q.values[q.slot]);
            vkResetCommandPool(device, q.pools[q.slot], 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(q.cmds[q.slot], &bi);
            q.open = true;
            q.dirty = true; // earlier submissions may still be running: order against them too
            return q.cmds[q.slot];
        }
        void Submit(GpuQueue &q)
        {
            if (!q.open)
                return;
            copier.Finish(); // what the commands read
            q.open = false;
            q.batches = 0u;
            const uint64_t value = q.submitted.load() + 1u;
            VkResult r = vkEndCommandBuffer(q.cmds[q.slot]);
            VkCommandBufferSubmitInfo cs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cs.commandBuffer = q.cmds[q.slot];
            VkSemaphoreSubmitInfo ss{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            ss.semaphore = q.timeline;
            ss.value = value;
            ss.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            VkSemaphoreSubmitInfo ws{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            ws.semaphore = q.waitFor;
            ws.value = q.waitValue;
            ws.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            si.waitSemaphoreInfoCount = q.waitFor ? 1u : 0u;
            si.pWaitSemaphoreInfos = &ws;
            q.waitFor = VK_NULL_HANDLE;
            si.commandBufferInfoCount = 1u;
            si.pCommandBufferInfos = &cs;
            si.signalSemaphoreInfoCount = 1u;
            si.pSignalSemaphoreInfos = &ss;
            if (r == VK_SUCCESS)
            {
                std::lock_guard<std::mutex> lock(*q.queueMutex);
                r = vkQueueSubmit2(q.queue, 1u, &si, VK_NULL_HANDLE);
            }
            if (r != VK_SUCCESS)
            {
                Fail("vkQueueSubmit2", r);
                VkSemaphoreSignalInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO}; // nothing may wait for it forever
                sig.semaphore = q.timeline;
                sig.value = value;
                vkSignalSemaphore(device, &sig);
            }
            q.values[q.slot] = value;
            q.submitted.store(value);
            ++stats.submits;
        }
        // Everything recorded or submitted before on this queue is finished and visible to what comes next. The whole
        // of the memory is one buffer whose parts change roles all the time, so nothing finer would be cheaper.
        void Barrier(GpuQueue &q)
        {
            const VkCommandBuffer cmd = Cmd(q);
            if (!q.dirty)
                return;
            q.dirty = false;
            VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT;
            b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.dstStageMask = b.srcStageMask;
            b.dstAccessMask = b.srcAccessMask | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1u;
            di.pMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &di);
        }
        // After copies into a read-back buffer: the CPU may read them once the submission is done.
        void HostBarrier(GpuQueue &q)
        {
            VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1u;
            di.pMemoryBarriers = &b;
            vkCmdPipelineBarrier2(Cmd(q), &di);
        }

        // ---- Uploads: one persistently mapped buffer written by the CPU and read by both queues ----
        Buffer uploads;
        bool uploadsLocal = false;
        // Where the ring is in system memory: its twin in the GPU's own. What a shader reads many times is copied there first.
        Buffer uploadsTwin;
        std::vector<VkBufferCopy> twinCopies;
        uint64_t upHead = 0u, upTail = 0u; // bytes ever handed out / given back
        // ---- Bodies (GSGpuRaster::SetBodies) ----
        // The first is this object itself: `sharp`, `planes`, `mirror`, pendingPrims. For the others only what differs.
        struct BinScratch
        {
            std::vector<uint32_t> ranges; // each primitive's tiles, x0 | y0 << 8 | x1 << 16 | y1 << 24
            std::vector<uint32_t> count = std::vector<uint32_t>(kTileCount, 0u), cursor = std::vector<uint32_t>(kTileCount, 0u), touched;
        };
        struct Run;
        struct Body
        {
            GpuQueue q; // its commands wait until the pictures before it are complete, so that those are drawn first
            Buffer planes, mirror;
            const GSPreparedPrim *list = nullptr;
            std::vector<std::array<int32_t, 4>> boxes;
            std::vector<std::pair<std::vector<uint32_t>, std::vector<uint32_t>>> lists; // tiles and their primitives, for each run
            BinScratch bin;
        };
        std::array<Body, kMaxBodies - 1u> others;
        // ---- Moving on the GPU (GSGpuRaster::SetMoving) ----
        // One batch, one set of tile lists around all the pictures; each body's primitives are made by a small shader, into a twin
        // of the upload ring at the place where the batch's own are.
        const GSOlderPrim *older = nullptr; // null: each body has primitives and lists of its own
        const GSPreparedPrim *leadList = nullptr;
        std::array<float, kMaxBodies> movedTo{};
        std::array<Buffer, kMaxBodies> movedPrims;
        std::vector<uint32_t> readyAt; // the batch's primitives that the CPU works out for each picture
        void MakeReady(uint32_t which, uint32_t slot, GSGpuPrim *out);
        uint32_t bodies = 1u;
        static constexpr uint32_t kBodyShift = 56u; // a fence value says whose it is
        const GSPreparedPrim *source = nullptr;
        // A queued primitive keeps in fields a triangle, sprite or point has no use for: its index in the lists, which of
        // pendingFronts its flags follow from, and which of pendingUsed cuts it (+ 1; LeaveOutEmpty).
        static uint32_t &SourceOf(GSGpuPrim &p) { return p.zlo[3]; }
        static uint32_t &FrontAt(GSGpuPrim &p) { return p.zhi[3]; }
        static uint32_t &UsedAt(GSGpuPrim &p) { return p.uv[3]; }
        static constexpr uint32_t kNoSource = ~0u;
        std::vector<std::array<int32_t, 4>> pendingUsed;
        void Parallel(uint32_t count, const std::function<void(uint32_t)> &work)
        {
            if (parallel)
                parallel(count, work);
            else
                for (uint32_t i = 0; i < count; ++i)
                    work(i);
        }
        using BodyValues = std::array<uint64_t, kMaxBodies - 1u>;
        BodyValues ValuesNow() const
        {
            BodyValues v{};
            for (uint32_t i = 0; i < v.size(); ++i)
                v[i] = others[i].q.submitted.load() + (others[i].q.open ? 1u : 0u);
            return v;
        }
        bool Reached(const BodyValues &v)
        {
            for (uint32_t i = 0; i < v.size(); ++i)
                if (v[i] != 0u && !Reached(others[i].q, v[i]))
                    return false;
            return true;
        }

        struct UploadMark
        {
            uint64_t end, native, sharp; // free once both queues passed these values, and the bodies' theirs
            BodyValues others;
        };
        std::deque<UploadMark> upMarks;
        struct Retired
        {
            Buffer buffer;
            uint64_t native, sharp;
            BodyValues others{};
        };
        static constexpr uint64_t kUnmarked = ~0ull;
        std::vector<Retired> retired; // single-use buffers for parts larger than the ring, and replaced ones
        struct Part
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceSize offset = 0, size = 0;
            uint8_t *ptr = nullptr;
        };
        VkDeviceSize alignment = 256u;

        void FreeRetired(bool all)
        {
            for (size_t i = 0; i < retired.size();)
            {
                Retired &r = retired[i];
                if (all || (Reached(native, r.native) && Reached(sharp, r.sharp) && Reached(r.others)))
                {
                    DestroyBuffer(r.buffer);
                    retired[i] = retired.back();
                    retired.pop_back();
                }
                else
                    ++i;
            }
        }
        void Retire(Buffer &b)
        {
            if (b.buffer)
                retired.push_back({b, native.submitted.load() + (native.open ? 1u : 0u), sharp.submitted.load() + (sharp.open ? 1u : 0u), ValuesNow()});
            b = Buffer{};
        }
        // What was handed out so far is used by commands no later than the ones being recorded now.
        void MarkUploads()
        {
            const uint64_t n = native.submitted.load() + (native.open ? 1u : 0u), s = sharp.submitted.load() + (sharp.open ? 1u : 0u);
            for (Retired &r : retired)
                if (r.native == kUnmarked)
                    r.native = n, r.sharp = s, r.others = ValuesNow();
            if (!upMarks.empty() && upMarks.back().native == n && upMarks.back().sharp == s && upMarks.back().others == ValuesNow())
                upMarks.back().end = upHead;
            else if (upHead != (upMarks.empty() ? upTail : upMarks.back().end))
                upMarks.push_back({upHead, n, s, ValuesNow()});
        }
        // A buffer for one part, freed once the commands recorded with it are done (MarkUploads says which).
        Part AllocateAlone(VkDeviceSize n, VkDeviceSize bytes)
        {
            Buffer big;
            if (!MakeBuffer(big, n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT))
                return {};
            retired.push_back({big, kUnmarked, kUnmarked});
            return {big.buffer, 0u, bytes, big.mapped};
        }
        Part Allocate(VkDeviceSize bytes)
        {
            bytes = std::max<VkDeviceSize>(bytes, 16u);
            const VkDeviceSize n = (bytes + alignment - 1u) / alignment * alignment;
            if (n > uploads.size / 4u)
                return AllocateAlone(n, bytes);
            uint64_t at = upHead % uploads.size;
            if (at + n > uploads.size)
                upHead += uploads.size - at, at = 0u; // parts are contiguous
            while (upHead + n - upTail > uploads.size && !upMarks.empty())
            {
                const auto t0 = Clock::now();
                const UploadMark mark = upMarks.front();
                Wait(native, mark.native);
                Wait(sharp, mark.sharp);
                for (uint32_t i = 0; i < others.size(); ++i)
                    if (others[i].q.timeline)
                        Wait(others[i].q, mark.others[i]);
                upTail = mark.end;
                upMarks.pop_front();
                stats.uploadWaitMs += msSince(t0);
            }
            if (upHead + n - upTail > uploads.size)
                return AllocateAlone(n, bytes); // this batch alone fills the ring
            while (!upMarks.empty() && upMarks.size() > 32u && Reached(native, upMarks.front().native) && Reached(sharp, upMarks.front().sharp) && Reached(upMarks.front().others))
            {
                upTail = upMarks.front().end;
                upMarks.pop_front();
            }
            upHead += n;
            return {uploads.buffer, at, bytes, uploads.mapped + at};
        }
        // The part as the shaders shall see it: a copy in the GPU's memory if the ring is not there itself. CopyTwins() before use.
        Part ForShader(const Part &part)
        {
            if (!uploadsTwin.buffer || part.buffer != uploads.buffer || part.size == 0u)
                return part;
            twinCopies.push_back({part.offset, part.offset, part.size});
            Part p = part;
            p.buffer = uploadsTwin.buffer;
            return p;
        }
        // Runs beside what the queue still draws (nothing there uses these parts); the barrier before the next pass waits for it.
        void CopyTwins(GpuQueue &q)
        {
            if (twinCopies.empty())
                return;
            vkCmdCopyBuffer(Cmd(q), uploads.buffer, uploadsTwin.buffer, static_cast<uint32_t>(twinCopies.size()), twinCopies.data());
            q.dirty = true;
            twinCopies.clear();
        }
        Part Upload(const void *data, size_t bytes)
        {
            Part p = Allocate(bytes);
            if (p.ptr && bytes != 0u)
                std::memcpy(p.ptr, data, bytes);
            stats.uploadBytes += bytes;
            return p;
        }

        // ---- Pipelines ----
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
        VkPipelineCache pipeCache = VK_NULL_HANDLE;
        std::array<std::atomic<VkPipeline>, kPipeCount> pipes{};
        std::thread pipeThread;
        std::atomic<bool> pipesDone{false}, stopPipes{false};
        std::string cachePath;

        VkPipeline MakePipeline(Pipe which)
        {
            const uint32_t *code = nullptr;
            size_t bytes = 0u;
            const uint32_t specScale = scaleOf(which);
            const auto use = [&](const auto &words) { code = words; bytes = sizeof(words); };
            switch (which)
            {
            case kPipeNative: use(gsvk::spirv::k_native); break;
            case kPipeResolveImage: use(gsvk::spirv::k_resolve_image); break;
            case kPipeMove: use(gsvk::spirv::k_move); break;
            case kPipeResolveBuffer: use(gsvk::spirv::k_resolve_buffer); break;
            default:
                which < kPipeAniso2       ? use(gsvk::spirv::k_sharp)
                : which < kPipeFast2      ? use(gsvk::spirv::k_sharp_aniso)
                : which < kPipeFastAniso2 ? use(gsvk::spirv::k_fast)
                : which < kPipePicture2   ? use(gsvk::spirv::k_fast_aniso)
                                          : use(gsvk::spirv::k_fast_picture);
            }
            VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mci.codeSize = bytes;
            mci.pCode = code;
            VkShaderModule module = VK_NULL_HANDLE;
            if (vkCreateShaderModule(device, &mci, nullptr, &module) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            const VkSpecializationMapEntry entry{0u, 0u, 4u};
            const VkSpecializationInfo spec{1u, &entry, 4u, &specScale};
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = module;
            ci.stage.pName = "main";
            ci.stage.pSpecializationInfo = specScale != 0u ? &spec : nullptr;
            ci.layout = which == kPipeResolveImage ? imagePipeLayout : pipeLayout;
            VkPipeline pipe = VK_NULL_HANDLE;
            const auto t0 = Clock::now();
            const mokcrash::Busy compiling;
            const VkResult r = vkCreateComputePipelines(device, pipeCache, 1u, &ci, nullptr, &pipe);
            vkDestroyShaderModule(device, module, nullptr);
            if (r != VK_SUCCESS)
                std::fprintf(stderr, "[gs:vk] pipeline %u failed: %s\n", which, resultText(r));
            else if (msSince(t0) > 200.0)
                std::fprintf(stderr, "[gs:vk] pipeline %u compiled in %.0f ms\n", which, msSince(t0));
            return r == VK_SUCCESS ? pipe : VK_NULL_HANDLE;
        }
        // The cache file: a header that must match this GPU, driver and shader source, then the driver's data.
        struct CacheHeader
        {
            char magic[8];
            char shaders[40];
            uint32_t vendor, deviceId, driver, reserved;
            uint8_t uuid[VK_UUID_SIZE];
            uint64_t bytes, hash;
        };
        CacheHeader MakeCacheHeader() const
        {
            CacheHeader h{};
            std::memcpy(h.magic, "MKGSVK1", 8u);
            std::snprintf(h.shaders, sizeof(h.shaders), "%s", gsvk::spirv::kSourceKey);
            h.vendor = dev->props.vendorID;
            h.deviceId = dev->props.deviceID;
            h.driver = dev->props.driverVersion;
            std::memcpy(h.uuid, dev->props.pipelineCacheUUID, VK_UUID_SIZE);
            return h;
        }
        static uint64_t Fnv(const std::vector<uint8_t> &data)
        {
            uint64_t h = 1469598103934665603ull;
            for (uint8_t c : data)
                h = (h ^ c) * 1099511628211ull;
            return h;
        }
        size_t LoadCache()
        {
            wchar_t module[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, module, MAX_PATH);
            std::wstring wide = module;
            wide = wide.substr(0, wide.find_last_of(L"\\/") + 1u) + L"gs_vk_pipelines.bin";
            const int length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
            cachePath.resize(static_cast<size_t>(std::max(length, 1)) - 1u);
            WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, cachePath.data(), length, nullptr, nullptr);
            cacheWide = wide;
            std::vector<uint8_t> data;
            if (FILE *f = _wfopen(wide.c_str(), L"rb"))
            {
                CacheHeader h{}, want = MakeCacheHeader();
                if (std::fread(&h, sizeof(h), 1, f) == 1u && h.bytes < (256ull << 20))
                {
                    want.bytes = h.bytes;
                    want.hash = h.hash;
                    if (std::memcmp(&h, &want, sizeof(h)) == 0)
                    {
                        data.resize(static_cast<size_t>(h.bytes));
                        if (std::fread(data.data(), 1, data.size(), f) != data.size() || Fnv(data) != h.hash)
                            data.clear();
                    }
                }
                std::fclose(f);
            }
            VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            ci.initialDataSize = data.size();
            ci.pInitialData = data.empty() ? nullptr : data.data();
            if (vkCreatePipelineCache(device, &ci, nullptr, &pipeCache) != VK_SUCCESS)
            {
                ci.initialDataSize = 0u;
                ci.pInitialData = nullptr;
                data.clear();
                vkCreatePipelineCache(device, &ci, nullptr, &pipeCache);
            }
            return data.size();
        }
        void SaveCache(size_t loaded)
        {
            size_t bytes = 0u;
            if (!pipeCache || vkGetPipelineCacheData(device, pipeCache, &bytes, nullptr) != VK_SUCCESS || bytes == loaded)
                return;
            std::vector<uint8_t> data(bytes);
            if (vkGetPipelineCacheData(device, pipeCache, &bytes, data.data()) != VK_SUCCESS)
                return;
            data.resize(bytes);
            CacheHeader h = MakeCacheHeader();
            h.bytes = data.size();
            h.hash = Fnv(data);
            const std::wstring tmp = cacheWide + L".tmp";
            FILE *f = _wfopen(tmp.c_str(), L"wb");
            if (!f)
                return;
            bool ok = std::fwrite(&h, sizeof(h), 1, f) == 1u && std::fwrite(data.data(), 1, data.size(), f) == data.size();
            ok = std::fclose(f) == 0 && ok;
            if (ok)
                MoveFileExW(tmp.c_str(), cacheWide.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        std::wstring cacheWide;

        // Those above 4x are rarely asked for, so they are compiled when they are. GS thread.
        void CompileFor(uint32_t want)
        {
            if (want <= 4u || pipes[kPipeSharp2 + want - 2u].load())
                return;
            if (pipeThread.joinable())
                pipeThread.join(); // compiles 2x to 4x, or an earlier one of these
            pipesDone.store(false);
            pipeThread = std::thread([this, want] {
                for (uint32_t p = kPipeSharp2; p < kPipeCount && !stopPipes.load(); ++p)
                    if (scaleOf(p) == want && !pipes[p].load())
                        pipes[p].store(MakePipeline(static_cast<Pipe>(p)));
                SaveCache(0u);
                pipesDone.store(true);
            });
        }
        VkPipeline WaitPipe(Pipe which) // compiled by the thread, normally long ago
        {
            while (!pipes[which].load() && !pipesDone.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return pipes[which].load();
        }

        struct Bind
        {
            uint32_t binding;
            VkBuffer buffer;
            VkDeviceSize offset, size;
        };
        void BindBuffers(VkCommandBuffer cmd, const Bind *binds, uint32_t count, VkImageView image = VK_NULL_HANDLE)
        {
            std::array<VkDescriptorBufferInfo, 10> infos;
            std::array<VkWriteDescriptorSet, 10> writes;
            for (uint32_t i = 0; i < count; ++i)
            {
                infos[i] = {binds[i].buffer, binds[i].offset, binds[i].size};
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstBinding = binds[i].binding;
                writes[i].descriptorCount = 1u;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[i].pBufferInfo = &infos[i];
            }
            (void)image;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0u, count, writes.data());
        }
        // The image resolve's output is a storage image: a set layout of its own.
        VkDescriptorSetLayout imageSetLayout = VK_NULL_HANDLE;
        VkPipelineLayout imagePipeLayout = VK_NULL_HANDLE;

        // ---- GPU time ----
        Load load_;
        bool measureLoad = false;
        int BeginTiming(GpuQueue &q, const std::string &what)
        {
            if (!statsEnabled() && !measureLoad)
                return -1;
            PollTiming(q);
            if (q.timerHead - q.timerTail >= GpuQueue::kTimers)
                return -1;
            const uint32_t i = q.timerHead % GpuQueue::kTimers;
            const VkCommandBuffer cmd = Cmd(q);
            vkCmdResetQueryPool(cmd, q.queries, i * 2u, 2u);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q.queries, i * 2u);
            q.timers[i] = {NextValue(q), what};
            return static_cast<int>(i);
        }
        void EndTiming(GpuQueue &q, int timer)
        {
            if (timer < 0)
                return;
            vkCmdWriteTimestamp2(Cmd(q), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q.queries, static_cast<uint32_t>(timer) * 2u + 1u);
            ++q.timerHead;
        }
        void PollTiming(GpuQueue &q)
        {
            while (q.timerTail != q.timerHead)
            {
                const uint32_t i = q.timerTail % GpuQueue::kTimers;
                if (q.timers[i].value > q.submitted.load() || !Reached(q, q.timers[i].value))
                    return;
                uint64_t t[2] = {};
                if (vkGetQueryPoolResults(device, q.queries, i * 2u, 2u, sizeof(t), t, 8u, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] >= t[0])
                {
                    const double ms = static_cast<double>(t[1] - t[0]) * dev->props.limits.timestampPeriod * 1.0e-6;
                    const bool isSharp = &q != &native;
                    (isSharp ? load_.sharpMs : load_.nativeMs) += ms;
                    (isSharp ? stats.gpuShadowMs : stats.gpuNativeMs) += ms;
                    ++stats.gpuSamples;
                    if (!q.timers[i].what.empty())
                        std::fprintf(stderr, "[gs:batch] %s ms=%.4f %s\n", isSharp ? "sharp" : "native", ms, q.timers[i].what.c_str());
                }
                ++q.timerTail;
            }
        }

        // ---- GS memory ----
        uint8_t *vram = nullptr;
        Buffer vramBuffer, swzBuffer, staging;
        Buffer planes, mirror; // S*S copies of GS memory; GS memory as the CPU last wrote it
        uint32_t scale = 1u, aniso = 1u;
        std::array<uint32_t, kPageCount> hiResPage{}; // bits of each word of the page whose planes differ
        std::array<uint64_t, kPageCount> pageGen{}, loadGen{}; // last change; last change of what is in `vram`
        uint64_t genCounter = 0u;
        std::array<uint8_t, kPageCount> gpuNewer{}, cpuNewer{}, planeStale{};
        bool anyCpuNewer = false;

        void Copy(GpuQueue &q, VkBuffer from, VkBuffer to, const std::vector<VkBufferCopy> &regions)
        {
            if (regions.empty())
                return;
            Barrier(q);
            vkCmdCopyBuffer(Cmd(q), from, to, static_cast<uint32_t>(regions.size()), regions.data());
            q.dirty = true;
        }

        // Pages the CPU wrote go to the GPU's copy, and to the planes and the mirror unless a queued primitive redraws them there.
        // onlyRead: just the pages queued primitives read. Others may be about to be written (CpuWrite comes before the data).
        void UploadCpuNewer(bool onlyRead = false)
        {
            const auto left = [&](uint32_t p) { return onlyRead && (pendingReadBank[p] >> bankOf[p] & 1u) == 0u; };
            if (!anyCpuNewer)
                return;
            anyCpuNewer = false;
            uint32_t total = 0u;
            for (uint32_t p = 0u; p < kPageCount; ++p)
            {
                if (left(p))
                    anyCpuNewer = anyCpuNewer || (cpuNewer[p] | mirrorStale[p]) != 0u;
                else
                    total += cpuNewer[p] + mirrorStale[p];
            }
            const Part part = Allocate(static_cast<VkDeviceSize>(total) * kPageSize);
            if (!part.ptr)
                return;
            copyNative.clear();
            copyMirror.clear();
            copyPlanes.clear();
            const bool havePlanes = scale > 1u && planes.buffer;
            uint32_t at = 0u;
            for (uint32_t p = 0u; p < kPageCount; ++p) // the same as before, for another copy of the mirror
            {
                if (!mirrorStale[p] || left(p))
                    continue;
                mirrorStale[p] = 0u;
                if ((cpuNewer[p] && planeStale[p]) || !havePlanes)
                    continue;
                std::memcpy(part.ptr + static_cast<size_t>(at) * kPageSize, vram + p * kPageSize, kPageSize);
                copyMirror.push_back({part.offset + static_cast<VkDeviceSize>(at) * kPageSize, bankOf[p] * static_cast<VkDeviceSize>(kVramBytes) + p * kPageSize, kPageSize});
                bankGen[bankOf[p]][p] = loadGen[p];
                ++at;
            }
            for (uint32_t page = 0u; page < kPageCount;)
            {
                if (!cpuNewer[page] || left(page))
                {
                    ++page;
                    continue;
                }
                uint32_t end = page;
                while (end < kPageCount && cpuNewer[end] && !left(end))
                    cpuNewer[end++] = 0u;
                const VkDeviceSize from = part.offset + static_cast<VkDeviceSize>(at) * kPageSize;
                std::memcpy(part.ptr + static_cast<size_t>(at) * kPageSize, vram + page * kPageSize, static_cast<size_t>(end - page) * kPageSize);
                copyNative.push_back({from, page * kPageSize, (end - page) * kPageSize});
                for (uint32_t b = page; b < end;)
                {
                    if (!planeStale[b])
                    {
                        ++b;
                        continue;
                    }
                    uint32_t e = b;
                    while (e < end && planeStale[e])
                        planeStale[e++] = 0u;
                    const VkDeviceSize source = from + static_cast<VkDeviceSize>(b - page) * kPageSize;
                    if (havePlanes)
                    {
                        for (uint32_t p = b; p < e;)
                        {
                            const uint32_t from = p, bank = bankOf[p];
                            for (; p < e && bankOf[p] == bank; ++p)
                                bankGen[bank][p] = loadGen[p];
                            copyMirror.push_back({source + static_cast<VkDeviceSize>(from - b) * kPageSize, bank * static_cast<VkDeviceSize>(kVramBytes) + from * kPageSize, (p - from) * kPageSize});
                        }
                        for (uint32_t plane = 0u; plane < scale * scale; ++plane)
                            copyPlanes.push_back({source, static_cast<VkDeviceSize>(plane) * kVramBytes + b * kPageSize, (e - b) * kPageSize});
                    }
                    b = e;
                }
                at += end - page;
                ++stats.uploads;
                stats.uploadPages += end - page;
                page = end;
            }
            if (!SharpOnly()) // it is not read there; SetScale fills it when the planes go
                Copy(native, part.buffer, vramBuffer.buffer, copyNative);
            if (havePlanes)
            {
                Copy(sharp, part.buffer, mirror.buffer, copyMirror);
                sharp.dirty = sharp.dirty && (copyMirror.empty() || copyPlanes.empty()); // the two copies write different buffers
                Copy(sharp, part.buffer, planes.buffer, copyPlanes);
                for (uint32_t i = 0; i + 1u < bodies; ++i)
                {
                    Body &b = others[i];
                    Copy(b.q, part.buffer, b.mirror.buffer, copyMirror);
                    b.q.dirty = b.q.dirty && (copyMirror.empty() || copyPlanes.empty());
                    Copy(b.q, part.buffer, b.planes.buffer, copyPlanes);
                }
            }
            MarkUploads();
        }
        std::vector<VkBufferCopy> copyNative, copyMirror, copyPlanes;

        std::array<uint32_t, 5> readbackTag{};
        std::map<std::array<uint32_t, 5>, std::pair<uint32_t, double>> readbackBy;

        void Readback(uint32_t first, uint32_t count)
        {
            std::array<uint8_t, kPageCount> want{};
            bool any = false;
            ForPages(first, count, [&](uint32_t p) {
                want[p] = gpuNewer[p];
                any = any || gpuNewer[p] != 0u;
            });
            if (!any)
                return;
            const auto t0 = Clock::now();
            copyNative.clear();
            for (uint32_t page = 0u; page < kPageCount;)
            {
                if (!want[page])
                {
                    ++page;
                    continue;
                }
                uint32_t end = page;
                while (end < kPageCount && want[end])
                    ++end;
                copyNative.push_back({page * kPageSize, page * kPageSize, (end - page) * kPageSize});
                page = end;
            }
            GpuQueue &from = SharpOnly() ? sharp : native;
            if (SharpOnly())
                for (VkBufferCopy &c : copyNative)
                    c.srcOffset += MiddlePlane();
            Copy(from, SharpOnly() ? planes.buffer : vramBuffer.buffer, staging.buffer, copyNative);
            HostBarrier(from);
            const uint64_t value = NextValue(from);
            Submit(from);
            if (!Wait(from, value))
                return;
            Invalidate(staging);
            for (const VkBufferCopy &c : copyNative)
            {
                std::memcpy(vram + c.dstOffset, staging.mapped + c.dstOffset, static_cast<size_t>(c.size));
                stats.readbackPages += c.size / kPageSize;
            }
            for (uint32_t page = 0u; page < kPageCount; ++page)
                if (want[page])
                    gpuNewer[page] = 0u;
            NoteReadback(msSince(t0));
        }
        void NoteReadback(double ms)
        {
            ++stats.readbacks;
            stats.readbackMs += ms;
            auto &by = readbackBy[readbackTag];
            ++by.first;
            by.second += ms;
        }

        struct CaptureSlot
        {
            Buffer buffer;
            std::array<uint8_t, kPageCount> pages{};
            GpuQueue *queue = nullptr;
            uint64_t value = 0u;
            bool busy = false;
        };
        std::array<CaptureSlot, 4> captureSlots;
        uint32_t captureNext = 0u;
        std::vector<uint8_t> captureCopy;
        std::array<uint8_t, kPageCount> captureHave{};

        struct DeferSlot
        {
            Buffer buffer;
            uint64_t value = 0u; // 0: nothing came from the GPU
            uint32_t count = 0u;
            std::array<uint32_t, 4> page{};
            std::array<uint8_t, 4> fromGpu{};
            std::array<std::array<uint8_t, kPageSize>, 4> cpu{};
            bool lazy = false; // not read yet: the pages in `page` when something uses them
            uint64_t batch = 0u; // the batch being built when it was asked for
            GpuQueue *queue = nullptr;
        };
        std::array<DeferSlot, kDeferSlots> deferSlots;
        uint32_t deferNext = 0u;
        uint64_t batchNumber = 1u;
        void TakeLazy(DeferSlot &slot);
        void CopyLazy(); // before a batch draws over pages asked for in an earlier one: a copy, without waiting
        void TakeLazy(uint32_t first, uint32_t count); // before the processor writes these pages

        // ---- The picture ring ----
        std::shared_ptr<Ring> ring;
        uint32_t ringGen = 0u;
        mutable std::mutex shareMutex; // guards ring and ringGen against the window thread
        std::array<uint64_t, 2> frameFence{};
        uint32_t frameFenceAt = 0u;
        Buffer resolveOut, resolveStaging;

        void ReleaseRing()
        {
            if (ring)
                Wait(sharp, sharp.submitted.load() + (sharp.open ? 1u : 0u)); // the window may drop the last reference at any time
            std::lock_guard<std::mutex> lock(shareMutex);
            ring.reset();
            ++ringGen;
        }
        bool DispatchResolve(GpuQueue &q, const Buffer &planes, bool toImage, VkImageView image, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

        // ---- The batch ----
        std::vector<GSGpuPrim> pendingPrims;
        std::vector<GSGpuPrim> copiedPrims; // those of an earlier batch while `copier` copies them
        Copier copier;
        std::vector<GSGpuState> pendingStates;
        std::vector<uint32_t> pendingCluts;
        uint64_t lastClutKey = 0u;
        std::array<uint32_t, kPageCount> pendingWriteMask{}, pendingWriteKey{}, pendingReadMask{};
        std::array<uint8_t, kPageCount> pendingNativeWrite{};
        BinScratch bin;
        std::vector<uint32_t> tileList, tilePrimList, nativeTileList, nativeTilePrimList;

        template <typename Fn>
        static void ForPages(uint32_t first, uint32_t count, Fn &&fn)
        {
            count = std::min(count, kPageCount);
            for (uint32_t i = 0; i < count; ++i)
                fn((first + i) % kPageCount);
        }
        // Pages a box covers in a target (block base, width in 64-pixel units, format).
        template <typename Fn>
        static void ForBoxPages(uint32_t bp, uint32_t bw, uint32_t psm, const int32_t box[4], Fn &&fn)
        {
            const bool b16 = psm == 2u || psm == 10u || psm == 50u || psm == 58u;
            const uint32_t ph = b16 ? 64u : 32u;
            bw = std::max<uint32_t>(bw, 1u);
            const uint32_t x0 = static_cast<uint32_t>(std::max(box[0], 0)) / 64u, x1 = static_cast<uint32_t>(std::max(box[2], 0)) / 64u;
            const uint32_t y0 = static_cast<uint32_t>(std::max(box[1], 0)) / ph, y1 = static_cast<uint32_t>(std::max(box[3], 0)) / ph;
            for (uint32_t py = y0; py <= y1; ++py)
                for (uint32_t px = x0; px <= x1; ++px)
                    fn(((bp >> 5) + py * bw + px) % kPageCount);
        }
        template <typename BoxOf>
        void BinTiles(BinScratch &bin, uint32_t first, uint32_t last, BoxOf boxOf, std::vector<uint32_t> &list, std::vector<uint32_t> &prims) const;
        void Draw();
        void BodyPrims(Body &b, uint32_t from, uint32_t to, uint8_t *out) const;
        // The timeline of the body whose fence this is; leaves its value.
        VkSemaphore TimelineOf(uint64_t &value) const
        {
            const uint32_t body = static_cast<uint32_t>(value >> kBodyShift);
            value &= (1ull << kBodyShift) - 1u;
            return body == 0u ? sharp.timeline : others[(body - 1u) % others.size()].q.timeline;
        }
        uint32_t sharpQueue = 1u; // its number in the shared device
        static constexpr uint32_t kFastPrim = 1024u; // in hdr[3]
        static constexpr int32_t kNowhere[4] = {0, 0, -1, -1};
        // Page ranges the batch being built already reads or writes (Queue).
        struct SeenAccess
        {
            PageAccess access{};
            uint64_t batch = 0u;
            uint32_t kind = 0u;
            bool hiRes = false;
        };
        std::array<SeenAccess, 256> seenAccess;
        uint64_t seenBatch = 1u;
        bool Seen(const PageAccess &a, uint32_t kind, SeenAccess *&at)
        {
            const uint32_t h = (a.first * 2654435761u) ^ (a.count * 40503u) ^ (a.mask * 2246822519u) ^ (a.key * 3266489917u);
            at = &seenAccess[((h ^ (h >> 15)) & 127u) + kind * 128u];
            return at->batch == seenBatch && at->access.first == a.first && at->access.count == a.count && at->access.mask == a.mask && at->access.key == a.key;
        }
        std::array<uint32_t, 14> lastBox{};
        bool SameBoxPages(const int32_t *box, const GSGpuState &st, uint32_t frameBits, uint32_t depthBits, bool shadowOnly)
        {
            // Blocks of 64 x 32 pixels: no page of any format is smaller.
            const std::array<uint32_t, 14> now = {static_cast<uint32_t>(box[0] >> 6), static_cast<uint32_t>(box[1] >> 5), static_cast<uint32_t>(box[2] >> 6), static_cast<uint32_t>(box[3] >> 5),
                                                  st.frame[0], st.frame[1], st.frame[2], st.zbuf[0], st.zbuf[1], st.zbuf[2], frameBits, depthBits, shadowOnly ? 1u : 0u, box[2] < box[0] || box[3] < box[1] ? 1u : 0u};
            const bool same = now == lastBox;
            lastBox = now;
            return same;
        }
        bool frontKnown = false; // FrontFlags' answers for the state and palette before
        struct Front
        {
            uint64_t clutKey = 0u;
            bool hasClut = false, fast = false, mayCover = false, textureAlpha = false;
            uint32_t depth = 0u, lo = 0u, hi = 0u; // flags; the range of the texture's alpha
        } front;
        std::vector<Front> pendingFronts; // with several bodies: `front` as it was for each stretch of the batch
        static uint32_t FrontFlags(const GSGpuPrim &prim, const GSGpuState &state, const Front &front);
        static uint32_t FrontFlags(uint32_t known, const GSGpuState &state, const Front &front, bool flat, uint32_t lowestAlpha, uint32_t highestAlpha);
        // Pictures are shown from the planes, so the native pass is left out as long as there are planes. The few things that
        // read GS memory get the middle plane (Readback, CapturePages).
        bool planesOnly = false;
        // Copies of the mirror for extra pictures: a page is overwritten several times a picture (one holds textures in turn), and
        // what is queued keeps reading the copy it found. A copy is written again only when nothing queued reads that page of it.
        static constexpr uint32_t kBanks = 16u;
        std::array<uint8_t, kPageCount> bankOf{};          // the copy with what `vram` holds now, once it is uploaded
        std::array<uint16_t, kPageCount> pendingReadBank{}; // bits: copies queued primitives read
        std::array<uint8_t, kPageCount> pendingPlaneRead{}, mirrorStale{};
        std::array<std::array<uint64_t, kPageCount>, kBanks> bankGen{}; // loadGen of what a copy holds
        bool Banked(uint32_t p) const { return SharpOnly() && pendingWriteMask[p] == 0u && pendingPlaneRead[p] == 0u && pendingReadBank[p] != 0xFFFFu; }
        void MoveBank(uint32_t p, uint32_t to)
        {
            if ((pendingReadBank[p] >> bankOf[p] & 1u) != 0u && (cpuNewer[p] | mirrorStale[p]) != 0u)
                UploadCpuNewer(true); // what is queued reads it from the old one
            bankOf[p] = static_cast<uint8_t>(to);
        }
        struct SeenTexture
        {
            std::array<uint32_t, 5> key{};
            uint64_t batch = 0u;
            uint32_t bank = 0u;
        };
        std::array<SeenTexture, 128> seenTextures;
        const SeenTexture *lastTexture = nullptr;
        // Every page of a texture: filtering reads past the part a primitive says it uses.
        template <typename Fn>
        static void ForTexturePages(const GSGpuState &st, Fn &&fn)
        {
            const uint32_t psm = st.tex[2];
            const bool eight = psm == 0x13u, four = psm == 0x14u, sixteen = psm == 2u || psm == 10u || psm == 50u || psm == 58u;
            const uint32_t pw = eight || four ? 128u : 64u, ph = four ? 128u : eight || sixteen ? 64u : 32u;
            const uint32_t across = std::max(1u, (st.tex[1] * 64u) / pw), more = (st.tex[0] & 31u) != 0u ? 1u : 0u;
            const uint32_t nx = std::max(1u, (st.tex2[0] + pw - 1u) / pw), ny = std::max(1u, (st.tex2[1] + ph - 1u) / ph);
            for (uint32_t y = 0; y < ny; ++y)
                for (uint32_t x = 0; x < nx + more; ++x)
                    fn((st.tex[0] / 32u + y * across + x) % kPageCount);
        }
        // The copy to read a texture from, all of it in one; kBanks: none until the batch is drawn.
        uint32_t OneBank(const GSGpuState &st)
        {
            if (lastTexture && lastTexture->batch == seenBatch && lastTexture->key[0] == st.tex[0] && lastTexture->key[1] == st.tex[1] && lastTexture->key[2] == st.tex[2] &&
                lastTexture->key[3] == st.tex2[0] && lastTexture->key[4] == st.tex2[1])
                return lastTexture->bank;
            const std::array<uint32_t, 5> key = {st.tex[0], st.tex[1], st.tex[2], st.tex2[0], st.tex2[1]};
            uint32_t h = 0u;
            for (uint32_t k : key)
                h = (h ^ k) * 2654435761u;
            SeenTexture &seen = seenTextures[h >> 25];
            if (seen.batch == seenBatch && seen.key == key)
            {
                lastTexture = &seen;
                return seen.bank;
            }
            const uint32_t start = bankOf[(st.tex[0] / 32u) % kPageCount];
            for (uint32_t i = 0; i < kBanks; ++i)
            {
                const uint32_t b = (start + i) % kBanks;
                bool can = true;
                ForTexturePages(st, [&](uint32_t p) { can = can && (bankOf[p] == b || bankGen[b][p] == loadGen[p] || (pendingReadBank[p] >> b & 1u) == 0u); });
                if (!can)
                    continue;
                ForTexturePages(st, [&](uint32_t p) {
                    if (bankOf[p] != b)
                    {
                        MoveBank(p, b);
                        if (bankGen[b][p] != loadGen[p])
                            mirrorStale[p] = 1u, anyCpuNewer = true;
                    }
                    pendingReadBank[p] |= static_cast<uint16_t>(1u << b);
                });
                seen = {key, seenBatch, b};
                lastTexture = &seen;
                return b;
            }
            return kBanks;
        }
        VkDeviceSize MiddlePlane() const { return static_cast<VkDeviceSize>(scale / 2u * scale + scale / 2u) * kVramBytes; }
        bool SharpOnly() const { return planesOnly && scale > 1u && planes.buffer; }
        struct Run
        {
            uint32_t first = 0u, last = 0u;
            uint8_t fast = 0u; /* 0: the shader for everything, 1: kPipeFast, 2: kPipePicture */
            std::vector<uint32_t> tiles, prims;
            Part tilesAt, primsAt;
        };
        std::vector<Run> runs;
        void FindRuns();
        uint32_t FrontFlags(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey);
        uint32_t batchTarget[5] = {}; // picture and depth buffer of the last primitive queued
        // Where primitives with another target than the one before begin, and which target that is (one number for each).
        struct TargetPart
        {
            uint32_t first = 0u, id = 0u;
            uint32_t target[5] = {};
        };
        std::vector<TargetPart> targetParts;
        static constexpr uint32_t kMostParts = 8u; // more are drawn together, by the shader for everything
        static constexpr uint8_t kNoOwner = 0xFFu, kManyOwners = 0xFEu;
        std::array<uint8_t, kPageCount> pendingOwner{}; // the id of the target whose primitives write the page
        std::vector<GSGpuPrim> asidePrims;
        uint32_t nextTargetId = 0u;
        enum class DrawOf : uint8_t
        {
            All,
            Ahead,  // only the primitives of target `partId`, before the others
        } drawOf = DrawOf::All;
        uint32_t partId = 0u;
        bool DrawAhead(const PageAccess *reads, uint32_t readCount);
        void ForgetSeen()
        {
            for (SeenAccess &seen : seenAccess)
                seen.batch = 0u;
        }
        // The last picture cleared to see-through all over, and what has been drawn into it since: the game draws each character's
        // shadow like that and lays the whole picture over the ground, most of it empty.
        struct Cleared
        {
            bool valid = false;
            uint32_t frame[3] = {};              // base, width, format
            uint32_t firstPage = 0u, pages = 0u; // everything it can lie in
            int32_t right = 0, bottom = 0;       // cleared from 0, 0 to here
            int32_t used[4] = {};                // drawn into since
        } cleared;
        enum class Shadow : uint8_t
        {
            None,
            Into, // the last primitive queued goes into `cleared`
            From, // its texture is `cleared` and see-through texels change nothing
        } shadowState = Shadow::None;
        Shadow NoteCleared(const GSGpuPrim &prim, const GSGpuState &state, const PageAccess *writes, uint32_t writeCount, uint32_t flags);
        void ClearedGrows(const int32_t *box)
        {
            if (box[0] > box[2] || box[1] > box[3])
                return;
            int32_t *u = cleared.used;
            u[0] = std::min(u[0], box[0]), u[1] = std::min(u[1], box[1]), u[2] = std::max(u[2], box[2]), u[3] = std::max(u[3], box[3]);
        }
        void ForgetCleared(uint32_t first, uint32_t count)
        {
            // Ranges may wrap around the end of the memory: whatever is not surely elsewhere counts.
            if (cleared.valid && (first + count > kPageCount || (first < cleared.firstPage + cleared.pages && cleared.firstPage < first + count)))
                cleared.valid = false;
        }
        static void LeaveOutEmpty(GSGpuPrim &prim, const GSGpuState &state, const int32_t (&used)[4]);
        // What is empty depends on where the triangle is: those that move are worked out for each picture (MakeReady).
        void LeaveOut(GSGpuPrim &prim, const GSGpuState &state)
        {
            if ((prim.hdr[3] & (kMoving | kEachReady)) != 0u)
                prim.hdr[3] |= kEachReady;
            else
                LeaveOutEmpty(prim, state, cleared.used);
        }
        uint32_t NoteUsed() // cleared.used, for the other bodies
        {
            if (pendingUsed.empty() || std::memcmp(pendingUsed.back().data(), cleared.used, sizeof(cleared.used)) != 0)
                pendingUsed.push_back({cleared.used[0], cleared.used[1], cleared.used[2], cleared.used[3]});
            return static_cast<uint32_t>(pendingUsed.size());
        }
        bool oneTarget = false;       // few enough parts for each to be drawn on its own
        using PageColours = std::array<uint64_t, 4>;
        PageColours TextureColours(const GSGpuState &state);
        std::array<PageColours, kPageCount> pageColours[2]; // 8-bit textures, and those in the top byte of 32-bit pixels
        std::array<uint64_t, kPageCount> colourGen[2] = {}; // pageGen + 1 when worked out
        std::string DescribeBatch() const;

#include "gs_vk_rt.inl"

        struct Stats
        {
            uint64_t prims = 0, batches = 0, tiles = 0, tilePrims = 0;
            uint64_t flushConflict = 0, flushFull = 0, flushCpuRead = 0, flushCpuWrite = 0, flushOther = 0;
            uint64_t lazyTaken = 0, readbacks = 0, readbackPages = 0, uploads = 0, uploadPages = 0, uploadBytes = 0, submits = 0, gpuSamples = 0, throttles = 0;
            double readbackMs = 0.0, flushMs = 0.0, binMs = 0.0, uploadMs = 0.0, uploadWaitMs = 0.0, submitMs = 0.0, throttleMs = 0.0;
            double gpuNativeMs = 0.0, gpuShadowMs = 0.0;
        } stats;
    };

    GSVkRaster::~GSVkRaster()
    {
        stopPipes.store(true);
        if (pipeThread.joinable())
            pipeThread.join();
        if (!device)
            return;
        if (native.timeline && sharp.timeline)
        {
            Submit(native);
            Submit(sharp);
            for (Body &b : others)
                Submit(b.q);
            for (GpuQueue *q : {&native, &sharp}) // not the device: it may still be drawing the window
            {
                std::lock_guard<std::mutex> lock(*q->queueMutex);
                vkQueueWaitIdle(q->queue);
            }
        }
        {
            std::lock_guard<std::mutex> lock(shareMutex);
            ring.reset();
        }
        FreeRetired(true);
        for (Body &b : others)
        {
            DestroyBuffer(b.planes);
            DestroyBuffer(b.mirror);
            DestroyQueue(b.q);
        }
        RtDestroy();
        for (Buffer *b : {&uploads, &uploadsTwin, &vramBuffer, &swzBuffer, &staging, &planes, &mirror, &resolveOut, &resolveStaging, &movedPrims[0], &movedPrims[1], &movedPrims[2]})
            DestroyBuffer(*b);
        for (CaptureSlot &s : captureSlots)
            DestroyBuffer(s.buffer);
        for (DeferSlot &s : deferSlots)
            DestroyBuffer(s.buffer);
        for (auto &p : pipes)
            if (p.load())
                vkDestroyPipeline(device, p.load(), nullptr);
        for (VkPipelineLayout l : {pipeLayout, imagePipeLayout})
            if (l)
                vkDestroyPipelineLayout(device, l, nullptr);
        for (VkDescriptorSetLayout l : {setLayout, imageSetLayout})
            if (l)
                vkDestroyDescriptorSetLayout(device, l, nullptr);
        if (pipeCache)
            vkDestroyPipelineCache(device, pipeCache, nullptr);
        DestroyQueue(native);
        DestroyQueue(sharp);
    }

    bool GSVkRaster::Init(uint8_t *memory)
    {
        pendingOwner.fill(kNoOwner);
        const auto t0 = Clock::now();
        vram = memory;
        const char *validation = std::getenv("PS2X_VK_VALIDATION");
        auto g = std::make_shared<Gpu>();
        g->dev = mokvk::acquireSharedDevice(validation && validation[0] == '1');
        if (!g->dev)
            return false;
        dev = g->dev.get();
        VmaVulkanFunctions vf{};
        vf.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
        vf.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
        VmaAllocatorCreateInfo aci{};
        aci.vulkanApiVersion = VK_API_VERSION_1_3;
        aci.physicalDevice = dev->physical;
        aci.device = dev->device;
        aci.instance = dev->instance;
        aci.pVulkanFunctions = &vf;
        aci.flags = dev->rayQuery ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0u;
        if (vmaCreateAllocator(&aci, &g->vma) != VK_SUCCESS)
            return false;
        gpu = std::move(g);
        device = dev->device;
        lowEnd = dev->props.vendorID == 0x8086u || dev->props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU || dev->localBytes < (3ull << 30);
        const bool second = gsvk::t_secondary;
        {
            const char *const with = std::getenv("PS2X_GS_NATIVE_PASS"); // 1: every picture in GS memory too, 2: only the game's own
            planesOnly = !(with && (with[0] == '1' || (with[0] == '2' && !second)));
        }
        sharpQueue = second ? dev->secondQueue[1] : 1u;
        if (!InitQueue(native, second ? dev->secondQueue[0] : 0u) || !InitQueue(sharp, sharpQueue))
            return false;
        alignment = std::max<VkDeviceSize>({dev->props.limits.minStorageBufferOffsetAlignment, dev->props.limits.nonCoherentAtomSize, 64u});

        // Uploads straight into the GPU's memory where the CPU can write all of it (resizable BAR); else system memory.
        const auto makeUploads = [&](bool local) {
            const uint32_t families[2] = {native.family, sharp.family};
            VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            ci.size = kUploadRingBytes;
            ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            if (families[0] != families[1])
                ci.sharingMode = VK_SHARING_MODE_CONCURRENT, ci.queueFamilyIndexCount = 2u, ci.pQueueFamilyIndices = families;
            VmaAllocationCreateInfo ai{};
            ai.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | (local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0u);
            VmaAllocationInfo info{};
            if (vmaCreateBuffer(gpu->vma, &ci, &ai, &uploads.buffer, &uploads.memory, &info) != VK_SUCCESS)
                return false;
            uploads.mapped = static_cast<uint8_t *>(info.pMappedData);
            uploads.size = ci.size;
            uploadsLocal = local;
            return true;
        };
        const char *where = std::getenv("PS2X_GS_VK_UPLOADS"); // to compare: "system" keeps them out of the GPU's memory, "copy" copies them there
        if (!(!(where && (std::strcmp(where, "system") == 0 || std::strcmp(where, "copy") == 0)) && makeUploads(true)) && !makeUploads(false))
            return false;

        constexpr VkBufferUsageFlags kStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        // Only for a renderer without the console-resolution pass: that one draws on another queue.
        const bool twin = !uploadsLocal && planesOnly && !(where && std::strcmp(where, "system") == 0);
        if (twin && !MakeBuffer(uploadsTwin, uploads.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0u))
            uploadsTwin = {};
        std::vector<uint8_t> tables;
        const size_t expected[8] = {131072u, 131072u, 262144u, 262144u, 262144u, 262144u, 524288u, 1048576u};
        for (uint32_t i = 0; i < 8u; ++i)
        {
            size_t bytes = 0u;
            const uint8_t *data = static_cast<const uint8_t *>(GSMem::SwizzleTableData(i, bytes));
            if (!data || bytes != expected[i])
                return false;
            tables.insert(tables.end(), data, data + bytes);
        }
        if (!MakeBuffer(vramBuffer, kVramBytes, kStorage, 0u) || !MakeBuffer(swzBuffer, tables.size(), kStorage, 0u) || !MakeReadback(staging, kVramBytes))
            return false;
        const Part start = Upload(vram, kVramBytes), swz = Upload(tables.data(), tables.size());
        if (!start.ptr || !swz.ptr)
            return false;
        Copy(native, start.buffer, vramBuffer.buffer, {{start.offset, 0u, kVramBytes}});
        Copy(native, swz.buffer, swzBuffer.buffer, {{swz.offset, 0u, tables.size()}});
        MarkUploads();
        // The high-resolution queue reads the tables too: its first submission waits for them.
        sharp.waitFor = native.timeline;
        sharp.waitValue = NextValue(native);
        Submit(native);

        // Layouts.
        const auto makeLayout = [&](bool image, VkDescriptorSetLayout &set, VkPipelineLayout &layout) {
            std::vector<VkDescriptorSetLayoutBinding> b;
            for (uint32_t i : {kBindSwz, kBindPrims, kBindStates, kBindClut, kBindTiles, kBindTilePrims, kBindCpuMem, kBindVram, kBindOut})
                b.push_back({i, image && i == kBindOut ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            sci.bindingCount = static_cast<uint32_t>(b.size());
            sci.pBindings = b.data();
            if (vkCreateDescriptorSetLayout(device, &sci, nullptr, &set) != VK_SUCCESS)
                return false;
            const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 48u};
            VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pci.setLayoutCount = 1u;
            pci.pSetLayouts = &set;
            pci.pushConstantRangeCount = 1u;
            pci.pPushConstantRanges = &range;
            return vkCreatePipelineLayout(device, &pci, nullptr, &layout) == VK_SUCCESS;
        };
        if (!makeLayout(false, setLayout, pipeLayout) || !makeLayout(true, imageSetLayout, imagePipeLayout))
            return false;
        RtInit();
        const size_t loaded = LoadCache();
        const VkPipeline first = MakePipeline(kPipeNative);
        if (!first)
            return false;
        pipes[kPipeNative].store(first);
        pipeThread = std::thread([this, loaded] {
            const auto t = Clock::now();
            for (uint32_t p = kPipeNative + 1u; p < kPipeCount && !stopPipes.load(); ++p)
                if (scaleOf(p) <= 4u)
                    pipes[p].store(MakePipeline(static_cast<Pipe>(p)));
            SaveCache(loaded);
            pipesDone.store(true);
            if (loaded == 0u)
                std::fprintf(stderr, "[gs:vk] high-resolution shaders prepared in %.0f ms (first run only)\n", msSince(t));
        });
        if (std::getenv("PS2X_GS_VK_WAIT_SHADERS")) // recordings: every frame at the resolution asked for, first run included
            while (!pipesDone.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::fprintf(stderr, "[gs:vk] rasterizing on %s, uploads in %s memory, pipeline cache %zu bytes (ready in %.0f ms)\n", dev->props.deviceName, uploadsLocal ? "GPU" : uploadsTwin.buffer ? "system and GPU" : "system",
                     loaded, msSince(t0));
        return true;
    }

    bool GSVkRaster::HiResShadersReady() const
    {
        return pipes[kPipeSharp2].load() && pipes[kPipeSharp2 + 1u].load() && pipes[kPipeSharp2 + 2u].load() && pipes[kPipeResolveImage].load();
    }

    // As GSGpuRaster: primitives into 16x16 tiles by their boxes, each tile's list in submission order, heaviest tiles first.
    template <typename BoxOf>
    void GSVkRaster::BinTiles(BinScratch &bin, uint32_t first, uint32_t last, BoxOf boxOf, std::vector<uint32_t> &list, std::vector<uint32_t> &prims) const
    {
        std::vector<uint32_t> &tilesOut = bin.touched, &binRanges = bin.ranges, &tileCount = bin.count, &tileCursor = bin.cursor;
        static_assert(kTilesPerRow <= 256u && kMaxBatchPrims < (1u << 18) && kTileCount <= (1u << 14));
        constexpr uint32_t kNoTiles = 1u; // x0 after x1
        const auto forTiles = [](uint32_t range, auto &&fn) {
            const uint32_t tx0 = range & 0xFFu, ty0 = (range >> 8) & 0xFFu, tx1 = (range >> 16) & 0xFFu, ty1 = range >> 24;
            for (uint32_t ty = ty0; ty <= ty1; ++ty)
                for (uint32_t tx = tx0; tx <= tx1; ++tx)
                    fn(ty * kTilesPerRow + tx);
        };
        tilesOut.clear();
        binRanges.resize(pendingPrims.size());
        for (uint32_t index = first; index < last; ++index)
        {
            const int32_t *box = boxOf(index);
            const uint32_t range = box[0] > box[2] || box[1] > box[3] ? kNoTiles
                                                                       : (static_cast<uint32_t>(box[0]) >> kTileShift) | ((static_cast<uint32_t>(box[1]) >> kTileShift) << 8) |
                                                                             ((static_cast<uint32_t>(box[2]) >> kTileShift) << 16) | ((static_cast<uint32_t>(box[3]) >> kTileShift) << 24);
            binRanges[index] = range;
            forTiles(range, [&](uint32_t tile) {
                if (tileCount[tile]++ == 0u)
                    tilesOut.push_back(tile);
            });
        }
        // Heaviest first, then by number: one key each, count and tile together.
        for (uint32_t &tile : tilesOut)
            tile |= ((1u << 18) - 1u - tileCount[tile]) << 14;
        std::sort(tilesOut.begin(), tilesOut.end());
        for (uint32_t &tile : tilesOut)
            tile &= (1u << 14) - 1u;
        list.resize(tilesOut.size() * 4u);
        uint32_t offset = 0u;
        for (size_t i = 0; i < tilesOut.size(); ++i)
        {
            const uint32_t tile = tilesOut[i];
            list[i * 4u + 0u] = (tile % kTilesPerRow) << kTileShift;
            list[i * 4u + 1u] = (tile / kTilesPerRow) << kTileShift;
            list[i * 4u + 2u] = offset;
            list[i * 4u + 3u] = tileCount[tile];
            tileCursor[tile] = offset;
            offset += tileCount[tile];
        }
        prims.resize(offset);
        for (uint32_t index = first; index < last; ++index)
            forTiles(binRanges[index], [&](uint32_t tile) { prims[tileCursor[tile]++] = index; });
        for (uint32_t tile : tilesOut)
            tileCount[tile] = 0u;
    }

    std::string GSVkRaster::DescribeBatch() const
    {
        uint32_t sprites = 0u, maxTile = 0u, blended = 0u, textured = 0u, ztest = 0u;
        for (const GSGpuPrim &p : pendingPrims)
        {
            const GSGpuState &st = pendingStates[p.hdr[1]];
            sprites += p.hdr[0] == 3u ? 1u : 0u;
            blended += st.pipe[2] & 1u;
            textured += (st.pipe[2] >> 6) & 1u;
            ztest += st.zbuf[3] >= 2u ? 1u : 0u;
        }
        for (const Run &run : runs)
            for (size_t i = 3u; i < run.tiles.size(); i += 4u)
                maxTile = std::max(maxTile, run.tiles[i]);
        const GSGpuState &s0 = pendingStates[pendingPrims[0].hdr[1]];
        char text[200];
        std::snprintf(text, sizeof(text), "prims=%zu tiles=%zu maxtile=%u sprites=%u abe=%u tme=%u ztest=%u fbp=%x psm=%x tpsm=%x", pendingPrims.size(), bin.touched.size(), maxTile, sprites,
                      blended, textured, ztest, s0.frame[0], s0.frame[2], s0.tex[2]);
        return text;
    }

    // Which palette entries the texture's pages hold; all of them where that is not known (drawn by the GPU, other formats).
    GSVkRaster::PageColours GSVkRaster::TextureColours(const GSGpuState &st)
    {
        constexpr PageColours kAll = {~0ull, ~0ull, ~0ull, ~0ull};
        const uint32_t psm = st.tex[2], kind = psm == 0x13u ? 0u : psm == 0x1Bu ? 1u : 2u;
        if (kind == 2u || st.tex2[0] == 0u || st.tex2[1] == 0u)
            return kAll;
        PageColours out = {};
        bool known = true;
        // A page is 128 x 64 texels in the 8-bit format, 64 x 32 in the other.
        const uint32_t pw = kind == 0u ? 128u : 64u, ph = kind == 0u ? 64u : 32u, across = std::max(st.tex[1] * 64u / pw, 1u);
        const uint32_t nx = (st.tex2[0] + pw - 1u) / pw, ny = (st.tex2[1] + ph - 1u) / ph, more = (st.tex[0] & 31u) != 0u ? 1u : 0u;
        for (uint32_t at = 0; at < nx * ny * (1u + more); ++at)
        {
            const uint32_t p = ((st.tex[0] >> 5) + at % (nx * ny) / nx * across + at % (nx * ny) % nx + at / (nx * ny)) % kPageCount;
            // Drawn by the GPU, not (only) loaded by the game: its colours are not in this memory.
            if (!known || (hiResPage[p] & (kind == 0u ? 0xFFFFFFFFu : 0xFF000000u)) != 0u)
            {
                known = false;
                break;
            }
            if (colourGen[kind][p] != loadGen[p] + 1u)
            {
                colourGen[kind][p] = loadGen[p] + 1u;
                std::array<uint8_t, 256> seen{};
                const uint8_t *at = vram + p * 8192u;
                if (kind == 0u)
                    for (uint32_t i = 0; i < 8192u; ++i)
                        seen[at[i]] = 1u;
                else
                    for (uint32_t i = 3; i < 8192u; i += 4u)
                        seen[at[i]] = 1u;
                PageColours &c = pageColours[kind][p];
                c = {};
                for (uint32_t i = 0; i < 256u; ++i)
                    c[i >> 6] |= static_cast<uint64_t>(seen[i]) << (i & 63u);
            }
            for (uint32_t w = 0; w < 4u; ++w)
                out[w] |= pageColours[kind][p][w];
        }
        return known ? out : kAll;
    }

    // The batch as runs that one shader draws each. A few small things between others are not worth a pass of their own.
    void GSVkRaster::FindRuns()
    {
        constexpr uint32_t kLeast = 96u;
        constexpr int64_t kLeastArea = 24000; // pixels
        const uint32_t n = static_cast<uint32_t>(pendingPrims.size());
        size_t count = 0u;
        bool fresh = false; // another target: not in one run with what came before
        const auto add = [&](uint32_t first, uint32_t last, uint8_t fast) {
            if (first == last)
                return;
            if (count != 0u && runs[count - 1u].fast == fast && !fresh)
            {
                runs[count - 1u].last = last;
                return;
            }
            if (count == runs.size())
                runs.emplace_back();
            fresh = false;
            runs[count].first = first, runs[count].last = last, runs[count].fast = fast;
            ++count;
        };
        static const bool s_off = std::getenv("PS2X_GS_NO_FAST") != nullptr;
        static const bool s_noPicture = std::getenv("PS2X_GS_NO_PICTURE") != nullptr;
        if (scale <= 1u || !oneTarget)
            add(0u, n, 0u);
        else
            for (size_t part = 0u; part < targetParts.size(); ++part)
            {
            const uint32_t end = part + 1u < targetParts.size() ? targetParts[part + 1u].first : n;
            fresh = true;
            for (uint32_t at = targetParts[part].first; at < end;)
            {
                const uint32_t first = at;
                int64_t area = 0;
                const uint32_t want = pendingPrims[at].hdr[3] & (kFastPrim | 2u); // 2: the texture is a picture drawn at the higher resolution
                for (; at < end && (want & kFastPrim) != 0u && (pendingPrims[at].hdr[3] & (kFastPrim | 2u)) == want; ++at)
                    if (at - first < kLeast)
                    {
                        const int32_t *b = pendingPrims[at].box;
                        area += static_cast<int64_t>(std::max(b[2] - b[0] + 1, 0)) * std::max(b[3] - b[1] + 1, 0);
                    }
                const bool worth = !s_off && (at - first >= kLeast || area >= kLeastArea);
                add(first, at, !worth ? 0u : (want & 2u) == 0u ? 1u : s_noPicture ? 0u : 2u);
                const uint32_t slow = at;
                while (at < end && (pendingPrims[at].hdr[3] & kFastPrim) == 0u)
                    ++at;
                add(slow, at, 0u);
            }
            }
        runs.resize(count);
    }

    // What lets the shader leave out hidden surfaces (P_... in gs_gpu_raster.cpp): how the depth test goes, and whether the
    // primitive is sure to replace what is behind it, whatever its texture holds.
    uint32_t GSVkRaster::FrontFlags(const GSGpuPrim &prim, const GSGpuState &st, const uint32_t *clut, uint64_t clutKey)
    {
        const uint32_t test = st.pipe[0], sel = st.pipe[1], flags = st.pipe[2];
        const bool tme = (flags & GSGpuFlags::kTme) != 0u;
        Front &f = front;
        if (!frontKnown || f.clutKey != clutKey || f.hasClut != (clut != nullptr))
        {
            // What follows from the state and the palette alone: the same for hundreds of primitives in a row. (The texture cannot
            // change while the batch is built, or it would have ended the batch.)
            frontKnown = true;
            f = {};
            f.clutKey = clutKey, f.hasClut = clut != nullptr;
            const uint32_t ztm = st.zbuf[3];
            f.depth = (ztm == 2u ? 64u : ztm == 3u ? 128u : 0u) | (st.zbuf[2] == 0u && ztm != 0u ? 256u : 0u);
            const bool plain = st.frame[3] == 0u && ((test >> 14) & 1u) == 0u; // no bits kept, no test of the picture's alpha
            // Everything FAST can do (gs_gpu_raster.cpp).
            const uint32_t tpsm = st.tex[2], atst = (test >> 1) & 7u;
            f.fast = plain && ztm != 0u && st.frame[2] <= 1u && (st.zbuf[1] == 48u || st.zbuf[1] == 49u || st.zbuf[1] == 50u || st.zbuf[1] == 58u) &&
                     (flags & ((tme ? GSGpuFlags::kFst : 0u) | GSGpuFlags::kFbaSetsAlpha | GSGpuFlags::kPabe)) == 0u &&
                     ((test & 1u) == 0u || atst == 1u || (((test >> 12) & 3u) <= 1u && (atst == 0u || atst == 5u || atst == 6u))) &&
                     ((flags & GSGpuFlags::kAbe) == 0u || ((sel >> 4) & 3u) != 1u) && (!tme || clut || tpsm <= 1u);
            f.mayCover = plain && (f.depth & 256u) != 0u;
            f.textureAlpha = tme && (st.tex[3] & 0xFFu) != 0u;
            f.lo = 0u, f.hi = 255u;
            if (f.mayCover && f.textureAlpha && clut)
            {
                // Only the colours the texture really has: most palettes hold one see-through colour that is not used.
                const PageColours used = TextureColours(st);
                f.lo = 255u, f.hi = 0u;
                for (uint32_t w = 0; w < 4u; ++w)
                    for (uint64_t bits = used[w]; bits != 0u; bits &= bits - 1u)
                    {
                        const uint32_t alpha = clut[w * 64u + static_cast<uint32_t>(std::countr_zero(bits))] >> 24;
                        f.lo = std::min(f.lo, alpha), f.hi = std::max(f.hi, alpha);
                    }
            }
            if (bodies > 1u)
                pendingFronts.push_back(f);
        }
        return FrontFlags(prim, st, f);
    }

    // What is left to do for each primitive, from nothing but what it is given.
    uint32_t GSVkRaster::FrontFlags(const GSGpuPrim &prim, const GSGpuState &st, const Front &f)
    {
        const uint32_t test = st.pipe[0], sel = st.pipe[1], flags = st.pipe[2];
        const bool flat = prim.hdr[0] == 3u && (flags & GSGpuFlags::kTme) == 0u;
        const uint32_t out = f.depth | (f.fast && (prim.hdr[0] == 2u || flat) ? kFastPrim : 0u);
        if (!f.mayCover || (prim.hdr[0] != 2u && !flat))
            return out;
        // The range its alpha can have.
        if ((prim.hdr[3] & kMoving) != 0u)
        {
            uint32_t alphas[2];
            std::memcpy(alphas, prim.aux2, sizeof(alphas));
            return FrontFlags(out, st, f, flat, (flags & GSGpuFlags::kIip) != 0u && alphas[0] != 0u ? alphas[0] - 1u : alphas[0], alphas[1]);
        }
        uint32_t lo = std::min({prim.col[0] >> 24, prim.col[1] >> 24, prim.col[2] >> 24}), hi = std::max({prim.col[0] >> 24, prim.col[1] >> 24, prim.col[2] >> 24});
        if (flat)
            lo = hi = prim.col[0] >> 24;
        else if ((flags & GSGpuFlags::kIip) == 0u)
            lo = hi = prim.col[2] >> 24;
        else if (lo != 0u)
            --lo; // interpolated in floating point and cut off
        return FrontFlags(out, st, f, flat, lo, hi);
    }

    uint32_t GSVkRaster::FrontFlags(uint32_t out, const GSGpuState &st, const Front &f, bool flat, uint32_t lo, uint32_t hi)
    {
        const uint32_t test = st.pipe[0], sel = st.pipe[1], flags = st.pipe[2];
        (void)flat;
        if (f.textureAlpha)
            switch ((st.tex[3] >> 8) & 0xFFu)
            {
            case 0u: lo = (f.lo * lo) >> 7, hi = std::min(255u, (f.hi * hi) >> 7); break;
            case 1u: case 3u: lo = f.lo, hi = f.hi; break;
            default: lo = 0u, hi = 255u; break;
            }
        if ((test & 1u) != 0u)
        {
            const uint32_t method = (test >> 1) & 7u, reference = (test >> 4) & 0xFFu;
            if (!(method == 1u || (method == 5u && lo >= reference) || (method == 6u && lo > reference)))
                return out;
        }
        if ((flags & GSGpuFlags::kAbe) != 0u)
        {
            const uint32_t a = sel & 3u, b = (sel >> 2) & 3u, c = (sel >> 4) & 3u, d = (sel >> 6) & 3u;
            const bool behind = a == 1u || b == 1u || d == 1u || c == 1u;
            const bool full = a == 0u && b == 1u && d == 1u && ((c == 0u && lo >= 127u && hi == 128u) || (c == 2u && ((sel >> 8) & 0xFFu) == 128u));
            if (behind && !full)
                return out;
        }
        static const bool s_off = std::getenv("PS2X_GS_NO_FRONT") != nullptr; // to compare pictures bit by bit
        return s_off ? out : out | 32u;
    }

    void GSVkRaster::Draw()
    {
        if (pendingPrims.empty())
            return;
        if (rt.groundCount != 0u && RtGroundQueued())
            RtCasterDone(); // while they can still be left out
        const auto t0 = Clock::now();
        const bool moving = older && bodies > 1u;
        Part ready;
        uint32_t readyCount = 0u;
        if (moving)
        {
            readyAt.clear();
            const uint32_t one = oneTarget ? 512u : 0u, n = static_cast<uint32_t>(pendingPrims.size());
            for (uint32_t i = 0; i < n; ++i)
                if (((pendingPrims[i].hdr[3] |= one) & kEachReady) != 0u)
                    readyAt.push_back(i);
            readyCount = static_cast<uint32_t>(readyAt.size());
            if (readyCount != 0u)
            {
                ready = Allocate(static_cast<VkDeviceSize>(readyCount) * bodies * sizeof(GSGpuPrim));
                stats.uploadBytes += ready.size;
                if (!ready.ptr)
                    readyCount = 0u;
                constexpr uint32_t kStretch = 128u;
                Parallel((readyCount + kStretch - 1u) / kStretch, [&](uint32_t k) {
                    for (uint32_t slot = k * kStretch; slot < std::min(readyCount, (k + 1u) * kStretch); ++slot)
                        MakeReady(readyAt[slot], slot, reinterpret_cast<GSGpuPrim *>(ready.ptr));
                });
            }
        }
        else if (scale > 1u && oneTarget)
            for (GSGpuPrim &p : pendingPrims)
                p.hdr[3] |= 512u;
        if (SharpOnly())
            CopyLazy();
        UploadCpuNewer();

        // The primitives, several megabytes a picture: copied while the rest is worked out, and on into the next batch.
        constexpr size_t kWorthAThread = 1024u;
        static const bool s_alone = std::getenv("PS2X_GS_NO_COPIER") != nullptr;
        const size_t primBytes = pendingPrims.size() * sizeof(GSGpuPrim);
        const Part prims = Allocate(primBytes);
        stats.uploadBytes += primBytes;
        const bool elsewhere = prims.ptr && pendingPrims.size() >= kWorthAThread && !s_alone;
        if (elsewhere)
            copier.Start(prims.ptr, pendingPrims.data(), primBytes);
        else if (prims.ptr)
            std::memcpy(prims.ptr, pendingPrims.data(), primBytes);

        const auto tBin = Clock::now();
        static constexpr int32_t kNothing[4] = {0, 0, -1, -1};
        const uint32_t primCount = static_cast<uint32_t>(pendingPrims.size());
        FindRuns();
        const auto binFirst = [&] {
            for (Run &run : runs)
            {
                BinTiles(bin, run.first, run.last, [&](uint32_t i) { return (pendingPrims[i].hdr[3] & Rt::kNotSharp) != 0u ? kNothing : pendingPrims[i].box; }, run.tiles, run.prims);
                stats.tiles += bin.touched.size();
                stats.tilePrims += run.prims.size();
            }
        };
        std::array<Part, kMaxBodies - 1u> bodyPrims{};
        Part olderPart;
        if (bodies <= 1u)
            binFirst();
        else if (moving)
        {
            constexpr uint32_t kStretch = 2048u;
            olderPart = Allocate(primCount * sizeof(GSOlderPrim));
            stats.uploadBytes += olderPart.size;
            Parallel(1u + (primCount + kStretch - 1u) / kStretch, [&](uint32_t k) {
                if (k == 0u)
                    return binFirst();
                for (uint32_t i = (k - 1u) * kStretch; i < std::min(primCount, k * kStretch) && olderPart.ptr; ++i)
                    if ((pendingPrims[i].hdr[3] & (kMoving | kEachReady)) == kMoving)
                        std::memcpy(olderPart.ptr + i * sizeof(GSOlderPrim), &older[SourceOf(pendingPrims[i])], sizeof(GSOlderPrim));
            });
        }
        else
        {
            // The other bodies' primitives go straight to where the GPU reads them, a stretch at a time, beside the first one's bins.
            constexpr uint32_t kStretch = 2048u;
            const uint32_t stretches = (primCount + kStretch - 1u) / kStretch;
            for (uint32_t i = 0; i + 1u < bodies; ++i)
            {
                bodyPrims[i] = Allocate(primBytes);
                stats.uploadBytes += primBytes;
                others[i].boxes.resize(primCount);
                others[i].lists.resize(std::max(others[i].lists.size(), runs.size()));
            }
            Parallel(1u + stretches * (bodies - 1u), [&](uint32_t k) {
                if (k == 0u)
                    return binFirst();
                Body &b = others[(k - 1u) % (bodies - 1u)];
                const Part &to = bodyPrims[(k - 1u) % (bodies - 1u)];
                const uint32_t from = (k - 1u) / (bodies - 1u) * kStretch;
                if (to.ptr)
                    BodyPrims(b, from, std::min(primCount, from + kStretch), to.ptr);
            });
            Parallel(bodies - 1u, [&](uint32_t k) {
                Body &b = others[k];
                for (size_t i = 0; i < runs.size(); ++i)
                    BinTiles(b.bin, runs[i].first, runs[i].last, [&](uint32_t at) { return b.boxes[at].data(); }, b.lists[i].first, b.lists[i].second);
            });
        }
        const bool drawSharp = scale > 1u && planes.buffer;
        if (SharpOnly())
            nativeTileList.clear(), nativeTilePrimList.clear();
        else if (scale > 1u) // the native pass gets lists of its own when there are planes
        {
            static constexpr int32_t kNone[4] = {0, 0, -1, -1};
            BinTiles(bin, 0u, primCount, [&](uint32_t i) {
                const GSGpuPrim &prim = pendingPrims[i];
                return (prim.hdr[3] & 4u) != 0u ? kNone : (prim.hdr[0] == 2u ? reinterpret_cast<const int32_t *>(prim.aux2) : prim.box);
            }, nativeTileList, nativeTilePrimList);
        }
        const bool own = scale > 1u;
        const std::vector<uint32_t> &nTileList = own ? nativeTileList : runs[0].tiles;
        const std::vector<uint32_t> &nTilePrimList = own ? nativeTilePrimList : runs[0].prims;
        const uint32_t nativeTiles = static_cast<uint32_t>(nTileList.size() / 4u);

        const auto tUp = Clock::now();
        stats.binMs += std::chrono::duration<double, std::milli>(tUp - tBin).count();
        // States and palettes once, for both queues, as the primitives above.
        const Part states = Upload(pendingStates.data(), pendingStates.size() * sizeof(GSGpuState));
        const Part cluts = Upload(pendingCluts.data(), pendingCluts.size() * 4u);
        Part nativeParts[2];
        if (nativeTiles != 0u)
        {
            nativeParts[0] = Upload(nTileList.data(), nTileList.size() * 4u);
            nativeParts[1] = Upload(nTilePrimList.data(), nTilePrimList.size() * 4u);
        }
        if (drawSharp)
            for (Run &run : runs)
                if (!run.tiles.empty())
                {
                    run.tilesAt = Upload(run.tiles.data(), run.tiles.size() * 4u);
                    run.primsAt = Upload(run.prims.data(), run.prims.size() * 4u);
                }
        const auto tSub = Clock::now();
        stats.uploadMs += std::chrono::duration<double, std::milli>(tSub - tUp).count();
        static const bool s_batchLog = std::getenv("PS2X_GS_BATCH_LOG") != nullptr;
        const std::string what = s_batchLog && statsEnabled() ? DescribeBatch() : std::string();

        // SharpOnly: one queue reads them. Else (ray tracing, the native pass) they are read where they are.
        const bool twins = uploadsTwin.buffer && SharpOnly();
        const auto seen = [&](const Part &p) { return twins && p.ptr ? ForShader(p) : p; };
        const Part primsSeen = moving ? prims : seen(prims), statesSeen = seen(states), clutsSeen = seen(cluts);
        if (twins && drawSharp)
            for (Run &run : runs)
                if (!run.tiles.empty())
                    run.tilesAt = seen(run.tilesAt), run.primsAt = seen(run.primsAt);
        CopyTwins(sharp);

        const auto pass = [&](GpuQueue &q, uint32_t which, VkPipeline pipe, const Buffer &target, const Part &tiles, const Part &tilePrims, uint32_t tileCountNow, const Part &primsSeen, const Buffer &mirror) {
            if (!pipe || !primsSeen.ptr || !states.ptr || !cluts.ptr || !tiles.ptr || !tilePrims.ptr)
                return;
            Barrier(q);
            const int timer = BeginTiming(q, what);
            const VkCommandBuffer cmd = Cmd(q);
            const Bind binds[] = {
                {kBindSwz, swzBuffer.buffer, 0u, swzBuffer.size},
                {kBindPrims, primsSeen.buffer, primsSeen.offset, primsSeen.size},
                {kBindStates, statesSeen.buffer, statesSeen.offset, statesSeen.size},
                {kBindClut, clutsSeen.buffer, clutsSeen.offset, clutsSeen.size},
                {kBindTiles, tiles.buffer, tiles.offset, tiles.size},
                {kBindTilePrims, tilePrims.buffer, tilePrims.offset, tilePrims.size},
                {kBindVram, target.buffer, 0u, target.size},
                {kBindCpuMem, mirror.buffer, 0u, mirror.size},
            };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            BindBuffers(cmd, binds, which == 1u ? 8u : 7u);
            if (which == 1u)
            {
                vkCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, 4u, &aniso);
                vkCmdDispatch(cmd, scale * scale, tileCountNow, 1u);
            }
            else
                vkCmdDispatch(cmd, tileCountNow, 1u, 1u);
            q.dirty = true;
            EndTiming(q, timer);
            ++q.batches;
        };
        if (nativeTiles != 0u)
            pass(native, 0u, pipes[kPipeNative].load(), vramBuffer, nativeParts[0], nativeParts[1], nativeTiles, primsSeen, mirror);
        if (drawSharp)
        {
            // Until it is compiled the shader for everything does.
            const VkPipeline fast = pipes[(aniso > 1u ? kPipeFastAniso2 : kPipeFast2) + scale - 2u].load();
            const VkPipeline picture = pipes[kPipePicture2 + scale - 2u].load();
            VkPipeline pipe = aniso > 1u ? pipes[kPipeAniso2 + scale - 2u].load() : VK_NULL_HANDLE; // until it is compiled: without
            if (!pipe)
                pipe = pipes[kPipeSharp2 + scale - 2u].load();
            const auto shader = [&](const Run &run) { return run.fast == 1u && fast ? fast : run.fast == 2u && picture ? picture : pipe; };
            for (uint32_t k = 0; moving && k < bodies; ++k)
            {
                GpuQueue &q = k == 0u ? sharp : others[k - 1u].q;
                const Buffer &target = k == 0u ? planes : others[k - 1u].planes, &memory = k == 0u ? mirror : others[k - 1u].mirror;
                if (twins && k != 0u) // each body's commands run on their own, so each brings what it reads
                {
                    (void)seen(states), (void)seen(cluts);
                    for (const Run &run : runs)
                        if (!run.tiles.empty())
                            for (const Part *p : {&run.tilesAt, &run.primsAt})
                                if (p->buffer == uploadsTwin.buffer)
                                    twinCopies.push_back({p->offset, p->offset, p->size});
                    CopyTwins(q);
                }
                Part made; // where this body's primitives go
                made.offset = prims.offset, made.size = prims.size, made.ptr = prims.ptr;
                if (prims.buffer == uploads.buffer)
                    made.buffer = movedPrims[k].buffer;
                else
                {
                    Buffer big; // as AllocateAlone
                    if (MakeBuffer(big, prims.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0u))
                        retired.push_back({big, kUnmarked, kUnmarked});
                    made.buffer = big.buffer;
                }
                if (!made.buffer || !prims.ptr || !states.ptr || !olderPart.ptr || (!readyAt.empty() && !ready.ptr))
                    continue;
                Barrier(q);
                {
                    const int timer = BeginTiming(q, std::string());
                    const VkCommandBuffer cmd = Cmd(q);
                    const Part &given = ready.ptr ? ready : olderPart; // something has to be bound
                    const Bind binds[] = {
                        {kBindPrims, prims.buffer, prims.offset, prims.size},
                        {kBindStates, statesSeen.buffer, statesSeen.offset, statesSeen.size},
                        {kBindClut, olderPart.buffer, olderPart.offset, olderPart.size},
                        {kBindTiles, given.buffer, given.offset, given.size},
                        {kBindVram, made.buffer, made.offset, made.size},
                    };
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[kPipeMove].load());
                    BindBuffers(cmd, binds, 5u);
                    const struct
                    {
                        float at, back;
                        uint32_t count, firstReady;
                    } push = {movedTo[k], 1.0f - movedTo[k], primCount, k * readyCount};
                    vkCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
                    vkCmdDispatch(cmd, (primCount + 63u) / 64u, 1u, 1u);
                    q.dirty = true;
                    EndTiming(q, timer);
                }
                for (const Run &run : runs)
                    if (!run.tiles.empty())
                        pass(q, 1u, shader(run), target, run.tilesAt, run.primsAt, static_cast<uint32_t>(run.tiles.size() / 4u), made, memory);
            }
            for (const Run &run : runs)
                if (!run.tiles.empty() && !moving)
                    pass(sharp, 1u, shader(run), planes, run.tilesAt, run.primsAt, static_cast<uint32_t>(run.tiles.size() / 4u), primsSeen, mirror);
            for (uint32_t k = 0; k + 1u < bodies && !moving; ++k)
            {
                Body &b = others[k];
                std::vector<std::pair<Part, Part>> at(runs.size());
                const Part seenPrims = seen(bodyPrims[k]);
                if (twins) // each body's commands run on their own, so each brings what it reads
                    (void)seen(states), (void)seen(cluts);
                for (size_t i = 0; i < runs.size(); ++i)
                    if (!b.lists[i].first.empty())
                    {
                        const auto &[tiles, list] = b.lists[i];
                        at[i] = {seen(Upload(tiles.data(), tiles.size() * 4u)), seen(Upload(list.data(), list.size() * 4u))};
                        stats.tiles += tiles.size() / 4u;
                        stats.tilePrims += list.size();
                    }
                CopyTwins(b.q);
                for (size_t i = 0; i < runs.size(); ++i)
                    if (!b.lists[i].first.empty())
                        pass(b.q, 1u, shader(runs[i]), b.planes, at[i].first, at[i].second, static_cast<uint32_t>(b.lists[i].first.size() / 4u), seenPrims, b.mirror);
            }
        }
        MarkUploads();

        if (drawOf == DrawOf::All)
            ++batchNumber;
        ++stats.batches;
        stats.prims += pendingPrims.size();
        const uint64_t gen = ++genCounter;
        for (uint32_t page = 0; page < kPageCount; ++page)
        {
            if (drawOf == DrawOf::Ahead && pendingOwner[page] != partId)
                continue;
            if (pendingWriteMask[page] != 0u)
                pageGen[page] = gen;
            if (pendingNativeWrite[page] != 0u)
                gpuNewer[page] = 1u; // only the native pass changes GS memory on the GPU
        }
        // Hand the work over now and then, so it runs while the next batches are built.
        static const uint32_t s_native = envCount("PS2X_NATIVE_SUBMIT", 4u), s_sharp = envCount("PS2X_HIRES_SUBMIT", 4u);
        if (native.batches >= s_native)
            Submit(native);
        if (sharp.batches >= s_sharp)
            Submit(sharp);
        if (!retired.empty())
            FreeRetired(false);
        stats.submitMs += msSince(tSub);
        if (drawOf != DrawOf::All) // the rest of the batch stays, with what it has noted
        {
            for (uint32_t page = 0; page < kPageCount; ++page)
                if (pendingOwner[page] == partId)
                {
                    pendingWriteMask[page] = pendingWriteKey[page] = 0u;
                    pendingNativeWrite[page] = 0u;
                    pendingOwner[page] = kNoOwner;
                }
            if (elsewhere)
                std::swap(pendingPrims, copiedPrims);
            pendingPrims.clear();
            stats.flushMs += msSince(t0);
            return;
        }
        pendingOwner.fill(kNoOwner);
        pendingWriteMask.fill(0u);
        pendingWriteKey.fill(0u);
        pendingReadMask.fill(0u);
        pendingReadBank.fill(0u);
        pendingPlaneRead.fill(0u);
        pendingNativeWrite.fill(0u);
        ++seenBatch;
        if (elsewhere)
            std::swap(pendingPrims, copiedPrims); // Start() has seen to it that the ones before are done with
        pendingPrims.clear();
        pendingStates.clear();
        pendingFronts.clear();
        pendingUsed.clear();
        pendingCluts.clear();
        stats.flushMs += msSince(t0);
    }

    void GSVkRaster::CpuRead(uint32_t first, uint32_t count)
    {
        bool flush = false;
        ForPages(first, count, [&](uint32_t p) { flush = flush || pendingNativeWrite[p] != 0u; });
        if (flush)
        {
            ++stats.flushCpuRead;
            Draw();
        }
        Readback(first, count);
    }

    void GSVkRaster::CpuWrite(uint32_t first, uint32_t count, bool planesFollow)
    {
        TakeLazy(first, count);
        bool flush = false;
        ForPages(first, count, [&](uint32_t p) { flush = flush || pendingWriteMask[p] != 0u || (pendingReadMask[p] != 0u && !Banked(p)); });
        if (flush)
        {
            ++stats.flushCpuWrite;
            Draw();
        }
        Readback(first, count);
        const uint64_t gen = ++genCounter;
        planesFollow = planesFollow && scale > 1u;
        ForgetCleared(first, count);
        if (SharpOnly())
        {
            bool moved = false;
            ForPages(first, count, [&](uint32_t p) {
                if ((pendingReadBank[p] >> bankOf[p] & 1u) == 0u || pendingReadBank[p] == 0xFFFFu)
                    return;
                uint32_t to = 0u;
                while ((pendingReadBank[p] >> to & 1u) != 0u)
                    ++to;
                MoveBank(p, to);
                moved = true;
            });
            if (moved)
                ++seenBatch; // the next primitive looks at its pages again
        }
        ForPages(first, count, [&](uint32_t p) {
            loadGen[p] = gen;
            cpuNewer[p] = 1u;
            if (!planesFollow)
            {
                hiResPage[p] = 0u;
                planeStale[p] = 1u;
            }
            pageGen[p] = gen;
        });
        anyCpuNewer = true;
    }

    void GSVkRaster::CpuReplace(uint32_t first, uint32_t count)
    {
        TakeLazy(first, count);
        bool flush = false;
        ForPages(first, count, [&](uint32_t p) { flush = flush || pendingWriteMask[p] != 0u || (pendingReadMask[p] != 0u && !Banked(p)); });
        if (flush)
        {
            ++stats.flushCpuWrite;
            Draw();
        }
        ForPages(first, count, [&](uint32_t p) { gpuNewer[p] = 0u; });
    }

    // The batching rules of GSGpuRaster::Queue.
    void GSVkRaster::Queue(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey, const PageAccess *writes, uint32_t writeCount,
                           const PageAccess *reads, uint32_t readCount, bool shadowOnly)
    {
        if (shadowOnly && scale <= 1u)
            return;
        if (RtActive())
            RtNote(prim, state, clut, clutKey);
        const int32_t *const reach = source ? source->reach : prim.box; // in all bodies
        const bool sameTarget = !pendingPrims.empty() && batchTarget[0] == state.frame[0] && batchTarget[1] == state.frame[1] && batchTarget[2] == state.frame[2] &&
                                batchTarget[3] == state.zbuf[0] && batchTarget[4] == state.zbuf[1];
        if (!sameTarget && !pendingPrims.empty() && scale > 1u)
            ForgetSeen(); // who writes a page is noted when a range is new
        // Page ranges this batch has already taken in need no second look: whatever came after them would have ended the batch had it
        // been in their way.
        bool conflict = false;
        SeenAccess *seenWrites[4], *seenReads[4];
        bool newWrites = writeCount > 4u, newReads = readCount > 4u;
        for (uint32_t i = 0; i < writeCount && writeCount <= 4u; ++i)
            newWrites = !Seen(writes[i], 1u, seenWrites[i]) || newWrites;
        for (uint32_t i = 0; i < readCount && readCount <= 4u; ++i)
            newReads = !Seen(reads[i], 0u, seenReads[i]) || newReads;
        if (newReads)
            for (uint32_t i = 0; i < readCount && !conflict; ++i)
                ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { conflict = conflict || (pendingWriteMask[p] & reads[i].mask) != 0u; });
        if (conflict && DrawAhead(reads, readCount))
        {
            conflict = false;
            newWrites = newReads = true;
        }
        bool overRead = false; // writes what the batch read from the copy of the game's memory: that stays as it is
        if (newWrites)
            for (uint32_t i = 0; i < writeCount && !conflict; ++i)
                ForPages(writes[i].first, writes[i].count, [&](uint32_t p) {
                    const bool read = (pendingReadMask[p] & writes[i].mask) != 0u, fromPlanes = read && (!SharpOnly() || pendingPlaneRead[p] != 0u);
                    conflict = conflict || fromPlanes || (pendingWriteKey[p] != 0u && pendingWriteKey[p] != writes[i].key);
                    overRead = overRead || read;
                });
        if (overRead && !conflict)
        {
            ForgetSeen(); // whoever reads there from now on reads the new picture
            newWrites = newReads = true;
        }
        if (conflict)
        {
            ++stats.flushConflict;
            Draw();
        }
        else if (pendingPrims.size() >= kMaxBatchPrims)
        {
            ++stats.flushFull;
            Draw();
        }
        uint32_t bank = 0u;
        const bool banked = SharpOnly() && readCount != 0u && (state.pipe[2] & GSGpuFlags::kTme) != 0u;
        if (banked)
        {
            bank = OneBank(state);
            if (bank == kBanks)
            {
                ++stats.flushConflict;
                Draw();
                bank = OneBank(state);
            }
        }
        const bool first = pendingPrims.empty();
        newWrites = newWrites || first, newReads = newReads || first;

        static_assert(offsetof(GSGpuState, tex2) == 80u && sizeof(GSGpuState) == 112u);
        const uint32_t wrapAndBank = state.tex2[2] | bank << 16;
        const GSGpuState *const last = pendingStates.empty() ? nullptr : &pendingStates.back();
        if (!last || last->tex2[2] != wrapAndBank || std::memcmp(last, &state, 88u) != 0 || std::memcmp(&last->tex2[3], &state.tex2[3], 20u) != 0)
        {
            pendingStates.push_back(state);
            pendingStates.back().tex2[2] = wrapAndBank;
            frontKnown = false;
        }
        pendingPrims.push_back(prim);
        GSGpuPrim &queued = pendingPrims.back();
        queued.hdr[1] = static_cast<uint32_t>(pendingStates.size() - 1u);
        queued.hdr[3] = (queued.hdr[3] & (8u | kMoving | kEachReady)) | (shadowOnly ? 4u : 0u);
        bool newBox = true; // reaches other pages of its targets than the primitive before it
        if (scale > 1u)
        {
            queued.hdr[3] |= FrontFlags(prim, state, clut, clutKey);
            const uint32_t target[5] = {state.frame[0], state.frame[1], state.frame[2], state.zbuf[0], state.zbuf[1]};
            if (pendingPrims.size() == 1u)
                targetParts.clear(), nextTargetId = 0u;
            if (pendingPrims.size() == 1u || std::memcmp(batchTarget, target, sizeof(target)) != 0)
            {
                std::memcpy(batchTarget, target, sizeof(target));
                TargetPart part;
                part.first = static_cast<uint32_t>(pendingPrims.size() - 1u);
                part.id = std::min<uint32_t>(nextTargetId, kManyOwners);
                for (const TargetPart &other : targetParts)
                    if (std::memcmp(other.target, target, sizeof(target)) == 0)
                    {
                        part.id = other.id;
                        break;
                    }
                if (part.id == nextTargetId)
                    ++nextTargetId;
                std::memcpy(part.target, target, sizeof(target));
                targetParts.push_back(part);
                // The native pass draws the batch in one go and is told so by the same flag.
                oneTarget = targetParts.size() == 1u || (SharpOnly() && targetParts.size() <= kMostParts);
            }
            // Nothing in this batch writes what it reads: the answer stays as long as the batch.
            bool hiRes = false;
            for (uint32_t i = 0; i < readCount; ++i)
            {
                bool one = false;
                if (newReads)
                    ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { one = one || (hiResPage[p] & reads[i].mask) != 0u; });
                else
                    one = seenReads[i]->hiRes;
                if (readCount <= 4u)
                    seenReads[i]->hiRes = one;
                hiRes = hiRes || one;
            }
            if (hiRes && (state.pipe[2] & GSGpuFlags::kTme) != 0u)
            {
                queued.hdr[3] |= 2u;
                for (uint32_t i = 0; i < readCount && newReads && SharpOnly(); ++i)
                    ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { pendingPlaneRead[p] = 1u; });
            }
            const uint32_t frameBits = writeCount != 0u ? writes[0].mask : 0xFFFFFFFFu;
            const uint32_t depthBits = writeCount != 0u ? writes[writeCount - 1u].mask : 0xFFFFFFFFu;
            newBox = !SameBoxPages(reach, state, frameBits, depthBits, shadowOnly) || first; // in this order: QueueSame goes by what it notes
            if (newBox)
                ForBoxPages(state.frame[0], state.frame[1], state.frame[2], reach, [&](uint32_t p) { hiResPage[p] |= frameBits; });
            if (newBox && state.zbuf[2] == 0u)
                ForBoxPages(state.zbuf[0], state.frame[1], state.zbuf[1], reach, [&](uint32_t p) { hiResPage[p] |= depthBits; });
        }
        shadowState = NoteCleared(prim, state, writes, writeCount, queued.hdr[3]);
        if (shadowState == Shadow::From)
            LeaveOut(queued, state);
        if (bodies > 1u)
        {
            SourceOf(queued) = source ? source->index : kNoSource;
            FrontAt(queued) = static_cast<uint32_t>(pendingFronts.size()) - 1u;
            UsedAt(queued) = shadowState == Shadow::From ? NoteUsed() : 0u;
        }
        queued.hdr[2] = 0xFFFFFFFFu;
        if (clut)
        {
            if (pendingCluts.empty() || clutKey != lastClutKey)
            {
                pendingCluts.insert(pendingCluts.end(), clut, clut + 256);
                lastClutKey = clutKey;
            }
            queued.hdr[2] = static_cast<uint32_t>(pendingCluts.size() - 256u);
        }
        for (uint32_t i = 0; i < writeCount && newWrites; ++i)
            ForPages(writes[i].first, writes[i].count, [&](uint32_t p) {
                pendingWriteMask[p] |= writes[i].mask;
                pendingWriteKey[p] = writes[i].key;
                if (scale > 1u)
                {
                    const uint8_t id = static_cast<uint8_t>(std::min<uint32_t>(targetParts.back().id, kManyOwners));
                    pendingOwner[p] = pendingOwner[p] == kNoOwner || pendingOwner[p] == id ? id : kManyOwners;
                }
            });
        if (!shadowOnly && newBox)
        {
            ForBoxPages(state.frame[0], state.frame[1], state.frame[2], reach, [&](uint32_t p) { pendingNativeWrite[p] = 1u; });
            if (state.zbuf[2] == 0u)
                ForBoxPages(state.zbuf[0], state.frame[1], state.zbuf[1], reach, [&](uint32_t p) { pendingNativeWrite[p] = 1u; });
        }
        for (uint32_t i = 0; i < readCount && newReads; ++i)
            ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { pendingReadMask[p] |= reads[i].mask; });
        for (uint32_t i = 0; i < writeCount && writeCount <= 4u; ++i)
            seenWrites[i]->batch = seenBatch, seenWrites[i]->access = writes[i], seenWrites[i]->kind = 1u;
        for (uint32_t i = 0; i < readCount && readCount <= 4u; ++i)
            seenReads[i]->batch = seenBatch, seenReads[i]->access = reads[i], seenReads[i]->kind = 0u;
    }

    // The next primitive reads what the last target got in this batch. If nothing else in the batch has to do with that target, its
    // primitives are drawn now, before all the others, and those need no pass of their own.
    bool GSVkRaster::DrawAhead(const PageAccess *reads, uint32_t readCount)
    {
        static const bool s_off = std::getenv("PS2X_GS_NO_AHEAD") != nullptr;
        if (s_off || !SharpOnly() || !oneTarget || targetParts.size() < 2u || RtActive())
            return false;
        const uint32_t id = targetParts.back().id, n = static_cast<uint32_t>(pendingPrims.size());
        bool can = true;
        for (uint32_t p = 0; p < kPageCount; ++p)
            can = can && pendingOwner[p] != kManyOwners;
        for (uint32_t i = 0; i < readCount; ++i)
            ForPages(reads[i].first, reads[i].count, [&](uint32_t p) { can = can && ((pendingWriteMask[p] & reads[i].mask) == 0u || pendingOwner[p] == id); });
        if (!can)
            return false;
        const std::vector<TargetPart> parts = targetParts;
        TargetPart ahead = parts.back();
        ahead.first = 0u;
        asidePrims.clear();
        std::vector<TargetPart> rest;
        uint32_t kept = 0u;
        for (size_t k = 0; k < parts.size(); ++k)
        {
            const uint32_t first = parts[k].first, end = k + 1u < parts.size() ? parts[k + 1u].first : n;
            if (parts[k].id == id)
            {
                asidePrims.insert(asidePrims.end(), pendingPrims.begin() + first, pendingPrims.begin() + end);
                continue;
            }
            if (rest.empty() || rest.back().id != parts[k].id)
            {
                rest.push_back(parts[k]);
                rest.back().first = kept;
            }
            if (kept != first)
                std::copy(pendingPrims.begin() + first, pendingPrims.begin() + end, pendingPrims.begin() + kept);
            kept += end - first;
        }
        if (kept == 0u)
            return false; // nothing would be left: the usual way does the same
        pendingPrims.resize(kept);
        std::swap(pendingPrims, asidePrims);
        targetParts.assign(1u, ahead);
        drawOf = DrawOf::Ahead;
        partId = id;
        Draw();
        drawOf = DrawOf::All;
        std::swap(pendingPrims, asidePrims);
        targetParts = std::move(rest);
        std::memcpy(batchTarget, targetParts.back().target, sizeof(batchTarget));
        frontKnown = false;
        ForgetSeen();
        return true;
    }

    GSVkRaster::Shadow GSVkRaster::NoteCleared(const GSGpuPrim &prim, const GSGpuState &state, const PageAccess *writes, uint32_t writeCount, uint32_t flags)
    {
        static const bool s_off = std::getenv("PS2X_GS_NO_EMPTY") != nullptr;
        if (s_off || !SharpOnly() || RtActive() || writeCount == 0u)
        {
            cleared.valid = false;
            return Shadow::None;
        }
        const uint32_t test = state.pipe[0], sel = state.pipe[1], pipe = state.pipe[2];
        const bool same = cleared.valid && state.frame[0] == cleared.frame[0] && state.frame[1] == cleared.frame[1] && state.frame[2] == cleared.frame[2];
        // A plain rectangle that sets every pixel from the corner on to alpha 0?
        if (prim.hdr[0] == 3u && (pipe & (GSGpuFlags::kTme | GSGpuFlags::kAbe | GSGpuFlags::kFbaSetsAlpha)) == 0u && (prim.col[0] >> 24) == 0u && state.frame[2] == 0u && state.frame[3] == 0u &&
            (test & 1u) == 0u && ((test >> 14) & 1u) == 0u && state.zbuf[3] == 1u && prim.box[0] == 0 && prim.box[1] == 0 && state.scissor[0] == 0 && state.scissor[2] == 0 &&
            static_cast<int32_t>(state.scissor[1]) >= prim.box[2] && static_cast<int32_t>(state.scissor[3]) >= prim.box[3])
        {
            cleared = {true, {state.frame[0], state.frame[1], state.frame[2]}, writes[0].first, writes[0].count, prim.box[2], prim.box[3], {0x7FFFFFFF, 0x7FFFFFFF, -1, -1}};
            cleared.valid = cleared.firstPage + cleared.pages <= kPageCount;
            for (uint32_t i = 1u; i < writeCount; ++i)
                ForgetCleared(writes[i].first, writes[i].count);
            return cleared.valid ? Shadow::Into : Shadow::None;
        }
        for (uint32_t i = same ? 1u : 0u; i < writeCount; ++i)
            ForgetCleared(writes[i].first, writes[i].count);
        if (!cleared.valid)
            return Shadow::None;
        if (same)
        {
            // Its pages must be among those that are watched.
            if (writes[0].first < cleared.firstPage || writes[0].first + writes[0].count > cleared.firstPage + cleared.pages)
            {
                cleared.valid = false;
                return Shadow::None;
            }
            ClearedGrows(source ? source->reach : prim.box);
            return Shadow::Into;
        }
        // Drawn over a 24-bit picture by source alpha, which is the texture's times the vertex colour's: alpha 0 leaves the colour.
        // The depth stays as well, because the alpha test fails and then keeps it.
        const uint32_t method = (test >> 1) & 7u, reference = (test >> 4) & 0xFFu;
        const bool keepsDepth = state.zbuf[2] != 0u || ((test & 1u) != 0u && ((method == 5u && reference != 0u) || method == 6u) && ((test >> 12) & 3u) <= 1u);
        const bool from = (flags & (kFastPrim | 2u)) == (kFastPrim | 2u) && (pipe & GSGpuFlags::kAbe) != 0u && (sel & 0xFFu) == 0x44u && state.frame[2] == 1u && keepsDepth &&
                          (state.tex[3] & 0xFFu) != 0u && ((state.tex[3] >> 8) & 0xFFu) == 0u && state.tex[0] == cleared.frame[0] && state.tex[1] == cleared.frame[1] && state.tex[2] == 0u &&
                          (state.tex2[2] & 3u) == 1u && ((state.tex2[2] >> 8) & 3u) == 1u && state.tex2[0] != 0u && state.tex2[1] != 0u &&
                          static_cast<int32_t>(state.tex2[0]) - 1 <= cleared.right && static_cast<int32_t>(state.tex2[1]) - 1 <= cleared.bottom;
        return from ? Shadow::From : Shadow::None;
    }

    // Makes the triangle's box as small as the part that can get anything of what was drawn into `cleared`. S, T and Q are linear
    // across the screen, so "right of texel u" (S >= u * Q, Q being positive) is one side of a straight line: the triangle is cut
    // along the four sides of the used part. The shader draws within the box only.
    void GSVkRaster::LeaveOutEmpty(GSGpuPrim &prim, const GSGpuState &state, const int32_t (&used)[4])
    {
        constexpr float kMargin = 2.0f; // texels: the filter's reach, and more than the rounding of the weights
        if (prim.hdr[0] != 2u || prim.box[0] > prim.box[2] || prim.box[1] > prim.box[3])
            return;
        if (used[2] < used[0])
        {
            std::memcpy(prim.box, kNowhere, sizeof(kNowhere));
            return;
        }
        if (!(prim.vy[3] <= 1.0f / 64.0f) || !(prim.q[0] > 1.0e-6f && prim.q[1] > 1.0e-6f && prim.q[2] > 1.0e-6f))
            return; // slivers have weights too coarse to rely on
        struct Corner
        {
            float x, y, c[2], q;
        };
        Corner now[8], next[8];
        size_t n = 3u;
        for (size_t i = 0; i < 3u; ++i)
            now[i] = {prim.vx[i], prim.vy[i], {prim.s[i] * static_cast<float>(state.tex2[0]), prim.t[i] * static_cast<float>(state.tex2[1])}, prim.q[i]};
        for (uint32_t side = 0; side < 4u; ++side)
        {
            const uint32_t axis = side & 1u;
            const bool upper = side >= 2u;
            const float size = static_cast<float>(state.tex2[axis]);
            const float limit = upper ? static_cast<float>(used[axis + 2u]) + 1.0f + kMargin : static_cast<float>(used[axis]) - kMargin;
            if (upper ? limit >= size - 1.0f : limit <= 1.0f)
                continue; // beyond the texture's edge its last texel goes on
            const auto inside = [&](const Corner &c) { return upper ? limit * c.q - c.c[axis] : c.c[axis] - limit * c.q; };
            size_t m = 0u;
            for (size_t i = 0; i < n; ++i)
            {
                const Corner &a = now[i], &b = now[(i + 1u) % n];
                const float da = inside(a), db = inside(b);
                if (da >= 0.0f)
                    next[m++] = a;
                if ((da >= 0.0f) != (db >= 0.0f))
                {
                    const float k = da / (da - db);
                    next[m++] = {a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, {a.c[0] + (b.c[0] - a.c[0]) * k, a.c[1] + (b.c[1] - a.c[1]) * k}, a.q + (b.q - a.q) * k};
                }
            }
            n = m;
            std::copy(next, next + m, now);
            if (n == 0u)
            {
                std::memcpy(prim.box, kNowhere, sizeof(kNowhere));
                return;
            }
        }
        float x0 = now[0].x, y0 = now[0].y, x1 = x0, y1 = y0;
        for (size_t i = 1u; i < n; ++i)
            x0 = std::min(x0, now[i].x), y0 = std::min(y0, now[i].y), x1 = std::max(x1, now[i].x), y1 = std::max(y1, now[i].y);
        if (!(x0 > -1.0e6f && y0 > -1.0e6f && x1 < 1.0e6f && y1 < 1.0e6f))
            return;
        prim.box[0] = std::max(prim.box[0], static_cast<int32_t>(std::floor(x0)) - 1), prim.box[1] = std::max(prim.box[1], static_cast<int32_t>(std::floor(y0)) - 1);
        prim.box[2] = std::min(prim.box[2], static_cast<int32_t>(std::floor(x1)) + 1), prim.box[3] = std::min(prim.box[3], static_cast<int32_t>(std::floor(y1)) + 1);
        if (prim.box[0] > prim.box[2] || prim.box[1] > prim.box[3])
            std::memcpy(prim.box, kNowhere, sizeof(kNowhere));
    }

    size_t GSVkRaster::QueueSame(const GSPreparedPrim *prims, size_t count)
    {
        // Same state, so the same pages, texture copy, palette and target as the last one queued: what Queue() finds out about those
        // is in that primitive's header already. What is left is where this one lies and what it covers.
        if (pendingPrims.empty() || scale <= 1u || RtActive())
            return 0u;
        const GSGpuState &state = pendingStates.back();
        const uint32_t stateAt = pendingPrims.back().hdr[1], clutAt = pendingPrims.back().hdr[2], keep = pendingPrims.back().hdr[3] & 2u;
        if (stateAt != pendingStates.size() - 1u || (pendingPrims.back().hdr[3] & 4u) != 0u)
            return 0u;
        const uint32_t *const clut = clutAt != 0xFFFFFFFFu ? pendingCluts.data() + clutAt : nullptr;
        const uint64_t clutKey = front.clutKey;
        const uint32_t frameBits = lastBox[10], depthBits = lastBox[11];
        size_t i = 0u;
        for (; i < count && prims[i].sameState; ++i)
        {
            if (!prims[i].drawsAny)
                continue;
            if (pendingPrims.size() >= kMaxBatchPrims)
                break;
            const GSGpuPrim &prim = prims[i].prim;
            const int32_t *const reach = prims[i].reach;
            const uint32_t flags = (prim.hdr[3] & (8u | kMoving | kEachReady)) | keep | FrontFlags(prim, state, clut, clutKey);
            pendingPrims.push_back(prim);
            GSGpuPrim &queued = pendingPrims.back();
            queued.hdr[1] = stateAt;
            queued.hdr[2] = clutAt;
            queued.hdr[3] = flags;
            if (shadowState == Shadow::Into)
                ClearedGrows(reach);
            else if (shadowState == Shadow::From)
                LeaveOut(queued, state);
            if (bodies > 1u)
            {
                SourceOf(queued) = prims[i].index;
                FrontAt(queued) = static_cast<uint32_t>(pendingFronts.size()) - 1u;
                UsedAt(queued) = shadowState == Shadow::From ? NoteUsed() : 0u;
            }
            const uint32_t now[4] = {static_cast<uint32_t>(reach[0] >> 6), static_cast<uint32_t>(reach[1] >> 5), static_cast<uint32_t>(reach[2] >> 6), static_cast<uint32_t>(reach[3] >> 5)};
            const uint32_t none = reach[2] < reach[0] || reach[3] < reach[1] ? 1u : 0u;
            if (((now[0] ^ lastBox[0]) | (now[1] ^ lastBox[1]) | (now[2] ^ lastBox[2]) | (now[3] ^ lastBox[3]) | (none ^ lastBox[13])) == 0u)
                continue;
            std::memcpy(lastBox.data(), now, sizeof(now));
            lastBox[13] = none;
            ForBoxPages(state.frame[0], state.frame[1], state.frame[2], reach, [&](uint32_t p) { hiResPage[p] |= frameBits, pendingNativeWrite[p] = 1u; });
            if (state.zbuf[2] == 0u)
                ForBoxPages(state.zbuf[0], state.frame[1], state.zbuf[1], reach, [&](uint32_t p) { hiResPage[p] |= depthBits, pendingNativeWrite[p] = 1u; });
        }
        return i;
    }

    void GSVkRaster::SetAniso(uint32_t samples)
    {
        samples = std::clamp<uint32_t>(samples, 1u, 16u);
        if (samples == aniso)
            return;
        Draw();
        aniso = samples;
        if (aniso > 1u && statsEnabled() && scale > 1u)
            WaitPipe(static_cast<Pipe>(kPipeAniso2 + scale - 2u)); // recordings must be drawn with it from the start
        std::fprintf(stderr, "[gs:hires] anisotropic filtering %ux\n", aniso);
    }

    uint32_t GSVkRaster::SetScale(uint32_t want)
    {
        want = std::clamp<uint32_t>(want, 1u, gshires::kMaxScale);
        while (want > 1u && static_cast<VkDeviceSize>(want) * want * kVramBytes > dev->props.limits.maxStorageBufferRange)
            --want;
        if (want == scale)
            return scale;
        Draw();
        if (SharpOnly()) // GS memory gets what only the planes hold, before they go
        {
            for (uint32_t page = 0u; page < kPageCount; ++page)
                if (gpuNewer[page] != 0u)
                    cpuNewer[page] = 1u, anyCpuNewer = true;
            Readback(0u, kPageCount);
        }
        const bool wasSharpOnly = SharpOnly();
        cleared.valid = false;
        shadowState = Shadow::None;
        UploadCpuNewer();
        ReleaseRing();
        bodies = 1u; // the others are made again when they are asked for
        for (Body &b : others)
            Retire(b.planes);
        Retire(planes);
        Retire(resolveOut);
        Retire(resolveStaging);
        hiResPage.fill(0u);
        loadGen.fill(++genCounter);
        scale = 1u;
        if (wasSharpOnly) // the GPU's GS memory was not kept up to date
        {
            const Part whole = Upload(vram, kVramBytes);
            if (whole.ptr)
                Copy(native, whole.buffer, vramBuffer.buffer, {{whole.offset, 0u, kVramBytes}});
            MarkUploads();
        }
        if (want == 1u)
        {
            std::fprintf(stderr, "[gs:hires] internal resolution native\n");
            return 1u;
        }
        CompileFor(want);
        if (!WaitPipe(static_cast<Pipe>(kPipeSharp2 + want - 2u)))
            return 1u;
        constexpr VkBufferUsageFlags kStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!mirror.buffer && !MakeBuffer(mirror, planesOnly ? kBanks * static_cast<VkDeviceSize>(kVramBytes) : kVramBytes, kStorage, 0u))
            return 1u;
        for (uint32_t s = want; s >= 2u && scale == 1u; --s)
            if (pipes[kPipeSharp2 + s - 2u].load() && MakeBuffer(planes, static_cast<VkDeviceSize>(s) * s * kVramBytes, kStorage, 0u))
                scale = s;
        if (scale == 1u)
        {
            std::fprintf(stderr, "[gs:hires] not enough GPU memory, staying at native resolution\n");
            return 1u;
        }
        // Every plane starts as the current picture.
        Readback(0u, kPageCount);
        const Part all = Upload(vram, kVramBytes);
        if (!all.ptr)
        {
            scale = 1u;
            return 1u;
        }
        Copy(sharp, all.buffer, mirror.buffer, {{all.offset, 0u, kVramBytes}});
        bankOf.fill(0u);
        mirrorStale.fill(0u);
        for (auto &b : bankGen)
            b.fill(0u);
        bankGen[0] = loadGen;
        copyPlanes.clear();
        for (uint32_t plane = 0; plane < scale * scale; ++plane)
            copyPlanes.push_back({all.offset, static_cast<VkDeviceSize>(plane) * kVramBytes, kVramBytes});
        Copy(sharp, all.buffer, planes.buffer, copyPlanes);
        MarkUploads();
        std::fprintf(stderr, "[gs:hires] internal resolution %ux (%u MiB of planes, Vulkan)\n", scale, scale * scale * 4u);
        return scale;
    }

    bool GSVkRaster::DispatchResolve(GpuQueue &q, const Buffer &planes, bool toImage, VkImageView image, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        const VkPipeline pipe = WaitPipe(toImage ? kPipeResolveImage : kPipeResolveBuffer);
        if (!pipe)
            return false;
        Barrier(q);
        const VkCommandBuffer cmd = Cmd(q);
        const VkPipelineLayout layout = toImage ? imagePipeLayout : pipeLayout;
        const VkDescriptorBufferInfo buffers[3] = {{swzBuffer.buffer, 0u, swzBuffer.size}, {planes.buffer, 0u, planes.size}, {resolveOut.buffer, 0u, resolveOut.size}};
        const VkDescriptorImageInfo target{VK_NULL_HANDLE, image, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet writes[3];
        const uint32_t bindings[3] = {kBindSwz, kBindVram, kBindOut};
        for (uint32_t i = 0; i < 3u; ++i)
        {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstBinding = bindings[i];
            writes[i].descriptorCount = 1u;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &buffers[i];
        }
        if (toImage)
        {
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[2].pBufferInfo = nullptr;
            writes[2].pImageInfo = &target;
        }
        const uint32_t constants[12] = {scale, 0u, 0u, 0u, x, y, w, h, psm, baseBlock, std::max<uint32_t>(bw, 1u), 0u};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0u, 3u, writes);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(constants), constants);
        vkCmdDispatch(cmd, (w * scale + 15u) / 16u, (h * scale + 15u) / 16u, 1u);
        q.dirty = true;
        return true;
    }

    bool resolvable(uint32_t psm) { return psm == 0u || psm == 1u || psm == 2u || psm == 10u; }

    bool GSVkRaster::Resolve(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint8_t> &out)
    {
        if (scale <= 1u || !planes.buffer || w == 0u || h == 0u || !resolvable(psm))
            return false;
        if (RtActive())
            RtBeforeShown(baseBlock);
        Draw();
        UploadCpuNewer();
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * scale * h * scale * 4u;
        if (bytes > resolveOut.size || !resolveStaging.buffer)
        {
            Retire(resolveOut);
            Retire(resolveStaging);
            if (!MakeBuffer(resolveOut, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0u) || !MakeReadback(resolveStaging, bytes))
                return false;
        }
        if (!DispatchResolve(sharp, planes, false, VK_NULL_HANDLE, psm, baseBlock, bw, x, y, w, h))
            return false;
        Copy(sharp, resolveOut.buffer, resolveStaging.buffer, {{0u, 0u, bytes}});
        HostBarrier(sharp);
        const uint64_t value = NextValue(sharp);
        Submit(sharp);
        if (!Wait(sharp, value))
            return false;
        Invalidate(resolveStaging);
        out.resize(static_cast<size_t>(bytes));
        std::memcpy(out.data(), resolveStaging.mapped, out.size());
        return true;
    }

    bool GSVkRaster::EnsureShareRing(uint32_t width, uint32_t height)
    {
        if (scale <= 1u || width == 0u || height == 0u)
            return false;
        if (ring && ring->width >= width && ring->height >= height)
            return true;
        if (ring) // grow only, as the Direct3D ring
        {
            width = std::max(width, ring->width);
            height = std::max(height, ring->height);
        }
        ReleaseRing();
        auto made = std::make_shared<Ring>();
        made->gpu = gpu;
        made->width = width;
        made->height = height;
        std::vector<uint32_t> families = {dev->graphicsFamily};
        if (sharp.family != dev->graphicsFamily)
            families.push_back(sharp.family);
        for (Ring::Slot &slot : made->slots)
        {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {width, height, 1u};
            ici.mipLevels = 1u;
            ici.arrayLayers = 1u;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if (families.size() > 1u) // written by the compute queue, sampled by the graphics queue
            {
                ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
                ici.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
                ici.pQueueFamilyIndices = families.data();
            }
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if (vmaCreateImage(gpu->vma, &ici, &ai, &slot.image, &slot.memory, nullptr) != VK_SUCCESS)
                return false;
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = slot.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = ici.format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            if (vkCreateImageView(device, &vci, nullptr, &slot.view) != VK_SUCCESS)
                return false;
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = slot.image;
            b.subresourceRange = vci.subresourceRange;
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1u;
            di.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(Cmd(sharp), &di);
        }
        const uint64_t value = NextValue(sharp);
        Submit(sharp);
        if (!Wait(sharp, value))
            return false;
        {
            std::lock_guard<std::mutex> lock(shareMutex);
            ring = std::move(made);
            ++ringGen;
        }
        std::fprintf(stderr, "[gs:hires] picture ring %ux%u x%u on the window's own Vulkan device\n", width, height, kShareSlots);
        return true;
    }

    bool GSVkRaster::ResolveToSlot(uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t &fenceValue)
    {
        if (slot >= kShareSlots || !ring || scale <= 1u || !planes.buffer || w == 0u || h == 0u || !resolvable(psm) || w * scale > ring->width || h * scale > ring->height)
            return false;
        if (RtActive())
            RtBeforeShown(baseBlock);
        Draw();
        UploadCpuNewer();
        // At most two displayed frames behind.
        const uint64_t oldest = frameFence[frameFenceAt % frameFence.size()];
        if (!Reached(sharp, oldest))
        {
            const auto t0 = Clock::now();
            Wait(sharp, oldest, 250'000'000ull);
            const double waited = msSince(t0);
            stats.throttleMs += waited;
            load_.waitMs += waited;
            ++stats.throttles;
        }
        if (!DispatchResolve(sharp, planes, true, ring->slots[slot].view, psm, baseBlock, bw, x, y, w, h))
            return false;
        fenceValue = NextValue(sharp);
        frameFence[frameFenceAt++ % frameFence.size()] = fenceValue;
        Submit(sharp);
        return true;
    }

    uint32_t GSVkRaster::SetBodies(uint32_t count, const GSPreparedPrim *const (&list)[kMaxBodies - 1u])
    {
        // Ray tracing adds its shadows to the planes of the first one only.
        count = !SharpOnly() || RtActive() ? 1u : std::clamp<uint32_t>(count, 1u, kMaxBodies);
        if (count != bodies)
        {
            Draw();
            UploadCpuNewer();
            Submit(sharp);
        }
        for (; bodies < count; ++bodies)
        {
            Body &b = others[bodies - 1u];
            constexpr VkBufferUsageFlags kStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            // On the queue of the first, so that each sees what was submitted before it. The queue's number is the one Init chose.
            if (!b.q.timeline && !InitQueue(b.q, sharpQueue))
                break;
            if (b.planes.buffer && b.planes.size != planes.size)
                Retire(b.planes);
            if ((!b.planes.buffer && !MakeBuffer(b.planes, planes.size, kStorage, 0u)) || (!b.mirror.buffer && !MakeBuffer(b.mirror, mirror.size, kStorage, 0u)))
                break;
            // Now, not with its picture: the first one goes on drawing.
            Copy(b.q, mirror.buffer, b.mirror.buffer, {{0u, 0u, mirror.size}});
            b.q.dirty = false; // different buffers
            Copy(b.q, planes.buffer, b.planes.buffer, {{0u, 0u, planes.size}});
            Submit(b.q);
        }
        bodies = std::min(bodies, count);
        for (uint32_t i = 0; i < others.size(); ++i)
            others[i].list = i + 1u < bodies ? list[i] : nullptr;
        return bodies;
    }

    bool GSVkRaster::SetMoving(const float *at, const GSPreparedPrim *lead, const GSOlderPrim *from)
    {
        if (!pendingPrims.empty())
            Draw();
        older = nullptr;
        if (!at || bodies <= 1u || !pipes[kPipeMove].load())
            return false;
        for (uint32_t k = 0; k < bodies; ++k)
        {
            if (!movedPrims[k].buffer && !MakeBuffer(movedPrims[k], uploads.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0u))
                return false;
            movedTo[k] = at[k];
        }
        leadList = lead;
        older = from;
        return true;
    }

    namespace
    {
        // gs_vk_move.hlsl for one triangle, but for the box around no more than its own pixels, which is all that differs.
        void moveOnCpu(GSGpuPrim &p, const GSOlderPrim &o, const GSGpuState &st, float at)
        {
            const float back = 1.0f - at;
            const auto mixBytes = [&](uint32_t was, uint32_t is) {
                uint32_t r = 0u;
                for (uint32_t k = 0; k < 32u; k += 8u)
                {
                    const float n = static_cast<float>(is >> k & 255u), a = static_cast<float>(was >> k & 255u);
                    r |= static_cast<uint32_t>(std::lround(n + (a - n) * back)) << k;
                }
                return r;
            };
            const bool stq = (o.how & 1u) != 0u;
            double z[3];
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const float nq = p.q[i], oq = o.q[i];
                const float weight = stq && nq > 0.0f && oq > 0.0f ? back * nq / (back * nq + at * oq) : back;
                p.vx[i] = (p.vx[i] + o.dx[i] * weight) - static_cast<float>(o.shift & 0xFFFFu);
                p.vy[i] = (p.vy[i] + o.dy[i] * weight) - static_cast<float>(o.shift >> 16);
                const uint64_t is = p.zlo[i] | static_cast<uint64_t>(p.zhi[i]) << 32, was = o.zlo[i] | static_cast<uint64_t>(o.zhi[i]) << 32;
                double nz, oz;
                std::memcpy(&nz, &is, 8), std::memcpy(&oz, &was, 8);
                z[i] = nz + (oz - nz) * weight;
                uint64_t bits;
                std::memcpy(&bits, &z[i], 8);
                p.zlo[i] = static_cast<uint32_t>(bits), p.zhi[i] = static_cast<uint32_t>(bits >> 32);
                if (stq && nq * oq > 0.0f)
                {
                    const float q = nq + (oq - nq) * weight;
                    if ((o.how & 2u) != 0u)
                        p.s[i] += (o.s[i] - p.s[i]) * weight, p.t[i] += (o.t[i] - p.t[i]) * weight;
                    else
                        p.s[i] *= q / nq, p.t[i] *= q / nq;
                    p.q[i] = q;
                }
                p.col[i] = mixBytes(o.col[i], p.col[i]);
            }
            p.col[3] = mixBytes(o.col[3], p.col[3]) & 0xFFFFFFu;
            const int x0 = static_cast<int>(st.scissor[0]), x1 = static_cast<int>(st.scissor[1]), y0 = static_cast<int>(st.scissor[2]), y1 = static_cast<int>(st.scissor[3]);
            const float lowX = std::min({p.vx[0], p.vx[1], p.vx[2]}), highX = std::max({p.vx[0], p.vx[1], p.vx[2]});
            const float lowY = std::min({p.vy[0], p.vy[1], p.vy[2]}), highY = std::max({p.vy[0], p.vy[1], p.vy[2]});
            int32_t box[4] = {std::clamp(static_cast<int>(std::floor(lowX)), x0, x1), std::clamp(static_cast<int>(std::floor(lowY)), y0, y1),
                              std::clamp(static_cast<int>(std::ceil(highX)), x0, x1), std::clamp(static_cast<int>(std::ceil(highY)), y0, y1)};
            const float denom = (p.vy[1] - p.vy[2]) * (p.vx[0] - p.vx[2]) + (p.vx[2] - p.vx[1]) * (p.vy[0] - p.vy[2]);
            if (highX - lowX <= 64.0f && highY - lowY <= 64.0f)
            {
                box[0] = std::max(box[0], static_cast<int>(std::ceil(lowX - 0.05f - 0.875f))), box[1] = std::max(box[1], static_cast<int>(std::ceil(lowY - 0.05f - 0.875f)));
                box[2] = std::min(box[2], static_cast<int>(std::floor(highX + 0.05f - 0.125f))), box[3] = std::min(box[3], static_cast<int>(std::floor(highY + 0.05f - 0.125f)));
            }
            const bool draws = !(std::fabs(denom) < 0.001f) && box[0] <= box[2] && box[1] <= box[3];
            constexpr int32_t kNone[4] = {0, 0, -1, -1};
            std::memcpy(p.box, draws ? box : kNone, sizeof(p.box));
            std::memcpy(p.aux2, p.box, sizeof(p.box));
            p.vx[3] = denom < 0.0f ? -1.0f : 1.0f;
            p.vy[3] = 1.0f / std::fabs(denom);
            const double zb = z[2] + 0.5, whole = std::clamp(std::floor(zb), 0.0, 4294967295.0);
            const uint32_t base = static_cast<uint32_t>(whole);
            std::memcpy(&p.aux[0], &base, 4);
            p.aux[1] = static_cast<float>(z[0] - z[2]), p.aux[2] = static_cast<float>(z[1] - z[2]), p.aux[3] = static_cast<float>(zb - whole);
            p.hdr[3] &= ~GSGpuRaster::kMoving;
        }
    }

    // Primitive `which` of the batch as each body draws it, for the shader's list of finished ones; its box becomes one around all of them.
    void GSVkRaster::MakeReady(uint32_t which, uint32_t slot, GSGpuPrim *out)
    {
        GSGpuPrim &lead = pendingPrims[which];
        const uint32_t at = SourceOf(lead), used = UsedAt(lead), count = static_cast<uint32_t>(readyAt.size());
        const GSGpuState &st = pendingStates[lead.hdr[1]];
        const uint32_t keep = lead.hdr[3] & (2u | 4u | 512u);
        int32_t around[4] = {0x7FFFFFFF, 0x7FFFFFFF, -1, -1};
        for (uint32_t k = 0; k < bodies; ++k)
        {
            GSGpuPrim p = lead;
            if (at != kNoSource && (lead.hdr[3] & kMoving) != 0u)
                moveOnCpu(p, older[at], st, movedTo[k]);
            else if (at != kNoSource)
            {
                const GSPreparedPrim &own = (k == 0u ? leadList : others[k - 1u].list)[at];
                p = own.prim;
                if (!own.draws)
                    std::memcpy(p.box, kNowhere, sizeof(kNowhere));
            }
            p.hdr[1] = lead.hdr[1], p.hdr[2] = lead.hdr[2];
            p.hdr[3] &= 8u;
            p.hdr[3] |= keep | FrontFlags(p, st, pendingFronts[FrontAt(lead)]);
            if (used != 0u)
            {
                int32_t rect[4];
                std::memcpy(rect, pendingUsed[used - 1u].data(), sizeof(rect));
                LeaveOutEmpty(p, st, rect);
            }
            if (p.box[0] <= p.box[2] && p.box[1] <= p.box[3])
                for (uint32_t c = 0; c < 2u; ++c)
                    around[c] = std::min(around[c], p.box[c]), around[c + 2u] = std::max(around[c + 2u], p.box[c + 2u]);
            std::memcpy(&out[k * count + slot], &p, sizeof(p));
        }
        std::memcpy(lead.box, around[2] < 0 ? kNowhere : around, sizeof(around));
        UsedAt(lead) = slot;
        lead.hdr[3] &= ~kMoving;
    }

    // Primitives from..to of the batch as another body draws them, into `out` (the batch's place in upload memory). Any thread.
    void GSVkRaster::BodyPrims(Body &b, uint32_t from, uint32_t to, uint8_t *out) const
    {
        for (uint32_t i = from; i < to; ++i)
        {
            GSGpuPrim lead = pendingPrims[i];
            const uint32_t at = SourceOf(lead);
            if (at != kNoSource && b.list[at].draws)
            {
                GSGpuPrim p = b.list[at].prim;
                const GSGpuState &st = pendingStates[lead.hdr[1]];
                p.hdr[1] = lead.hdr[1], p.hdr[2] = lead.hdr[2];
                p.hdr[3] = (p.hdr[3] & 8u) | (lead.hdr[3] & (2u | 4u | 512u)) | FrontFlags(p, st, pendingFronts[FrontAt(lead)]);
                if (const uint32_t used = UsedAt(lead))
                {
                    int32_t rect[4];
                    std::memcpy(rect, pendingUsed[used - 1u].data(), sizeof(rect));
                    LeaveOutEmpty(p, st, rect);
                }
                lead = p;
            }
            else if (at != kNoSource)
                std::memcpy(lead.box, kNowhere, sizeof(kNowhere));
            std::memcpy(b.boxes[i].data(), lead.box, sizeof(lead.box));
            std::memcpy(out + i * sizeof(GSGpuPrim), &lead, sizeof(lead));
        }
    }

    bool GSVkRaster::ResolveBodyToSlot(uint32_t body, uint32_t slot, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t &fenceValue)
    {
        if (body == 0u)
            return ResolveToSlot(slot, psm, baseBlock, bw, x, y, w, h, fenceValue);
        if (body >= bodies || slot >= kShareSlots || !ring || w == 0u || h == 0u || !resolvable(psm) || w * scale > ring->width || h * scale > ring->height)
            return false;
        Draw();
        UploadCpuNewer();
        Body &b = others[body - 1u];
        if (!DispatchResolve(b.q, b.planes, true, ring->slots[slot].view, psm, baseBlock, bw, x, y, w, h))
            return false;
        fenceValue = NextValue(b.q) | static_cast<uint64_t>(body) << kBodyShift;
        Submit(b.q);
        return true;
    }

    bool GSVkRaster::GetShareInfo(ShareInfo &out) const
    {
        std::lock_guard<std::mutex> lock(shareMutex);
        if (!ring)
            return false;
        out.generation = ringGen;
        out.width = ring->width;
        out.height = ring->height;
        for (uint32_t i = 0; i < kShareSlots; ++i)
            out.handles[i] = reinterpret_cast<void *>(ring->slots[i].image);
        out.adapterLuid = dev->luid;
        out.vulkanOwner = ring;
        return true;
    }

    bool GSVkRaster::FenceReached(uint64_t value) const
    {
        uint64_t now = 0u;
        return vkGetSemaphoreCounterValue(device, TimelineOf(value), &now) == VK_SUCCESS && now >= value;
    }

    bool GSVkRaster::WaitFence(uint64_t value, uint32_t milliseconds) const // window thread
    {
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1u;
        const VkSemaphore timeline = TimelineOf(value);
        wi.pSemaphores = &timeline;
        wi.pValues = &value;
        return vkWaitSemaphores(device, &wi, static_cast<uint64_t>(milliseconds) * 1'000'000ull) == VK_SUCCESS;
    }

    GSGpuRaster::Load GSVkRaster::TakeLoad()
    {
        measureLoad = true;
        PollTiming(native);
        PollTiming(sharp);
        for (Body &b : others)
            PollTiming(b.q);
        const Load load = load_;
        load_ = Load{};
        return load;
    }

    uint64_t GSVkRaster::SpanGeneration(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const
    {
        if (w == 0u || h == 0u)
            return 0u;
        const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
        uint64_t gen = 0u;
        ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) { gen = std::max(gen, pageGen[p]); });
        return gen;
    }

    uint32_t GSVkRaster::NativePages(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t &total) const
    {
        total = 0u;
        if (w == 0u || h == 0u)
            return 0u;
        const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
        uint32_t count = 0u;
        ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) { ++total; count += hiResPage[p] == 0u ? 1u : 0u; });
        return count;
    }

    uint32_t GSVkRaster::FirstNativePage(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) const
    {
        if (w == 0u || h == 0u)
            return ~0u;
        const int32_t box[4] = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(x + w - 1u), static_cast<int32_t>(y + h - 1u)};
        uint32_t first = ~0u;
        ForBoxPages(baseBlock, bw, psm, box, [&](uint32_t p) {
            if (first == ~0u && hiResPage[p] == 0u)
                first = p;
        });
        return first;
    }

    bool GSVkRaster::DeferRead(uint32_t first, uint32_t count, uint32_t busy, uint32_t &slotOut)
    {
        if (count == 0u || count > 4u)
            return false;
        bool pending = false, drawn = false;
        ForPages(first, count, [&](uint32_t p) {
            pending = pending || pendingNativeWrite[p] != 0u;
            drawn = drawn || gpuNewer[p] != 0u;
        });
        if (!pending && !drawn)
            return false;
        uint32_t next = deferNext;
        for (uint32_t i = 0; i < kDeferSlots; ++i)
        {
            next = (next + 1u) % kDeferSlots;
            if ((busy & (1u << next)) == 0u)
                break;
        }
        if ((busy & (1u << next)) != 0u)
            return false;
        DeferSlot &slot = deferSlots[next];
        if (SharpOnly())
        {
            // The game loads a palette from the picture being drawn for textures without one, and nothing uses it. Copying it
            // here ended the pass between the clear, the sky and the level, and drew all three in full.
            for (uint32_t i = 0; i < kDeferSlots; ++i)
                deferSlots[i].lazy = deferSlots[i].lazy && (busy & (1u << i)) != 0u;
            deferNext = next;
            slotOut = next;
            slot.count = 0u;
            slot.value = 0u;
            slot.lazy = true;
            slot.batch = batchNumber;
            ForPages(first, count, [&](uint32_t p) { slot.page[slot.count++] = p; });
            return true;
        }
        slot.lazy = false;
        slot.queue = &native;
        if (!slot.buffer.buffer && !MakeReadback(slot.buffer, 4u * kPageSize))
            return false;
        if (pending)
        {
            ++stats.flushCpuRead;
            Draw();
        }
        deferNext = next;
        slotOut = next;
        slot.count = 0u;
        slot.value = 0u;
        copyNative.clear();
        ForPages(first, count, [&](uint32_t p) {
            const uint32_t i = slot.count++;
            slot.page[i] = p;
            slot.fromGpu[i] = gpuNewer[p];
            if (gpuNewer[p])
                copyNative.push_back({p * kPageSize, i * kPageSize, kPageSize});
            else
                std::memcpy(slot.cpu[i].data(), vram + p * kPageSize, kPageSize);
        });
        if (!copyNative.empty())
        {
            Copy(native, vramBuffer.buffer, slot.buffer.buffer, copyNative);
            HostBarrier(native);
            slot.value = NextValue(native);
        }
        return true;
    }

    void GSVkRaster::TakeLazy(DeferSlot &slot)
    {
        ++stats.lazyTaken;
        slot.lazy = false;
        for (uint32_t i = 0; i < slot.count; ++i)
        {
            CpuRead(slot.page[i], 1u);
            std::memcpy(slot.cpu[i].data(), vram + slot.page[i] * kPageSize, kPageSize);
            slot.fromGpu[i] = 0u;
        }
    }
    void GSVkRaster::CopyLazy()
    {
        for (DeferSlot &slot : deferSlots)
        {
            if (!slot.lazy || slot.batch == batchNumber)
                continue;
            bool over = false;
            for (uint32_t i = 0; i < slot.count; ++i)
                over = over || pendingWriteMask[slot.page[i]] != 0u;
            if (!over || (!slot.buffer.buffer && !MakeReadback(slot.buffer, 4u * kPageSize)))
                continue;
            slot.lazy = false;
            slot.value = 0u;
            copyNative.clear();
            for (uint32_t i = 0; i < slot.count; ++i)
            {
                const uint32_t p = slot.page[i];
                slot.fromGpu[i] = gpuNewer[p];
                if (gpuNewer[p])
                    copyNative.push_back({MiddlePlane() + p * kPageSize, i * kPageSize, kPageSize});
                else
                    std::memcpy(slot.cpu[i].data(), vram + p * kPageSize, kPageSize);
            }
            if (copyNative.empty())
                continue;
            Copy(sharp, planes.buffer, slot.buffer.buffer, copyNative);
            HostBarrier(sharp);
            slot.queue = &sharp;
            slot.value = NextValue(sharp);
        }
    }
    void GSVkRaster::TakeLazy(uint32_t first, uint32_t count)
    {
        for (DeferSlot &slot : deferSlots)
            for (uint32_t i = 0; slot.lazy && i < slot.count; ++i)
                if ((slot.page[i] + kPageCount - first) % kPageCount < count)
                    TakeLazy(slot);
    }

    bool GSVkRaster::TakeDeferred(uint32_t slotIndex, uint8_t *image)
    {
        DeferSlot &slot = deferSlots[slotIndex % kDeferSlots];
        if (slot.lazy)
        {
            TakeLazy(slot);
            for (uint32_t i = 0; i < slot.count; ++i)
                std::memcpy(image + slot.page[i] * kPageSize, slot.cpu[i].data(), kPageSize);
            return true;
        }
        const auto t0 = Clock::now();
        if (!slot.buffer.buffer || (slot.value != 0u && !Wait(*slot.queue, slot.value)))
            return false;
        Invalidate(slot.buffer);
        for (uint32_t i = 0; i < slot.count; ++i)
            std::memcpy(image + slot.page[i] * kPageSize, slot.fromGpu[i] ? slot.buffer.mapped + i * kPageSize : slot.cpu[i].data(), kPageSize);
        stats.readbackPages += slot.count;
        NoteReadback(msSince(t0));
        return true;
    }

    bool GSVkRaster::CapturePages(const uint8_t (&want)[512], uint8_t *dst)
    {
        Draw();
        if (captureCopy.empty())
            captureCopy.resize(kVramBytes);
        for (uint32_t i = 0; i < captureSlots.size(); ++i) // finished copies, oldest first
        {
            CaptureSlot &slot = captureSlots[(captureNext + i) % captureSlots.size()];
            if (!slot.busy)
                continue;
            if (!Reached(*slot.queue, slot.value))
                break;
            Invalidate(slot.buffer);
            for (uint32_t p = 0u; p < kPageCount; ++p)
                if (slot.pages[p])
                {
                    std::memcpy(captureCopy.data() + p * kPageSize, slot.buffer.mapped + p * kPageSize, kPageSize);
                    captureHave[p] = 1u;
                }
            slot.busy = false;
        }
        bool complete = true;
        for (uint32_t p = 0u; p < kPageCount; ++p)
            if (want[p] && gpuNewer[p])
            {
                if (captureHave[p])
                    std::memcpy(dst + p * kPageSize, captureCopy.data() + p * kPageSize, kPageSize);
                else
                    complete = false;
            }
        CaptureSlot &next = captureSlots[captureNext];
        if (next.busy) // all in flight: skip this one
            return complete;
        if (!next.buffer.buffer && !MakeReadback(next.buffer, kVramBytes))
            return false;
        copyNative.clear();
        for (uint32_t p = 0u; p < kPageCount; ++p)
        {
            next.pages[p] = want[p] && gpuNewer[p] ? 1u : 0u;
            if (!next.pages[p])
                continue;
            if (!copyNative.empty() && copyNative.back().srcOffset + copyNative.back().size == p * kPageSize)
                copyNative.back().size += kPageSize;
            else
                copyNative.push_back({p * kPageSize, p * kPageSize, kPageSize});
        }
        if (!copyNative.empty())
        {
            GpuQueue &from = SharpOnly() ? sharp : native;
            if (SharpOnly())
                for (VkBufferCopy &c : copyNative)
                    c.srcOffset += MiddlePlane();
            Copy(from, SharpOnly() ? planes.buffer : vramBuffer.buffer, next.buffer.buffer, copyNative);
            HostBarrier(from);
            next.queue = &from;
            next.value = NextValue(from);
            next.busy = true;
            captureNext = (captureNext + 1u) % static_cast<uint32_t>(captureSlots.size());
            Submit(from);
        }
        return complete;
    }

    uint64_t GSVkRaster::HashPlanes()
    {
        if (scale <= 1u || !planes.buffer)
            return 0u;
        Draw();
        Buffer copy;
        if (!MakeReadback(copy, kVramBytes))
            return 0u;
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t plane = 0u; plane < scale * scale; ++plane)
        {
            Copy(sharp, planes.buffer, copy.buffer, {{static_cast<VkDeviceSize>(plane) * kVramBytes, 0u, kVramBytes}});
            HostBarrier(sharp);
            const uint64_t value = NextValue(sharp);
            Submit(sharp);
            if (!Wait(sharp, value))
            {
                hash = 0u;
                break;
            }
            Invalidate(copy);
            const uint64_t *words = reinterpret_cast<const uint64_t *>(copy.mapped);
            for (uint32_t i = 0u; i < kVramBytes / 8u; ++i)
                hash = (hash ^ words[i]) * 1099511628211ull;
            if (const char *path = std::getenv("PS2X_GS_PLANES_DUMP")) // to compare two renderers word by word
                if (FILE *f = std::fopen(path, plane == 0u ? "wb" : "ab"))
                {
                    std::fwrite(copy.mapped, 1, kVramBytes, f);
                    std::fclose(f);
                }
        }
        DestroyBuffer(copy);
        return hash;
    }

    void GSVkRaster::PrintStats(double perSecond)
    {
        PollTiming(native);
        PollTiming(sharp);
        const Stats &st = stats;
        std::fprintf(stderr,
                     "[gs:gpu] prims/s=%.0f batches/s=%.1f prims/batch=%.1f tiles/batch=%.1f prims/tile=%.1f flushes/s conflict=%.1f full=%.1f cpuRead=%.1f cpuWrite=%.1f other=%.1f\n",
                     st.prims * perSecond, st.batches * perSecond, st.batches ? double(st.prims) / st.batches : 0.0, st.batches ? double(st.tiles) / st.batches : 0.0,
                     st.tiles ? double(st.tilePrims) / st.tiles : 0.0, st.flushConflict * perSecond, st.flushFull * perSecond, st.flushCpuRead * perSecond, st.flushCpuWrite * perSecond,
                     st.flushOther * perSecond);
        std::vector<std::pair<std::array<uint32_t, 5>, std::pair<uint32_t, double>>> top(readbackBy.begin(), readbackBy.end());
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second.second > b.second.second; });
        static const char *const names[] = {"untagged", "palette", "upload", "copy", "clear", "feedback", "capture", "all pages", "cpu-drawn"};
        for (size_t i = 0; i < top.size() && i < 8u; ++i)
            std::fprintf(stderr, "[gs:readback] %s base=0x%x psm=0x%x %ux%u: %u, %.1f ms (of %zu kinds)\n", names[std::min<uint32_t>(top[i].first[0], 8u)], top[i].first[1], top[i].first[2],
                         top[i].first[3], top[i].first[4], top[i].second.first, top[i].second.second, top.size());
        readbackBy.clear();
        std::fprintf(stderr, "[gs:gpu] readbacks/s=%.1f (%.0f pages/s, %.2f ms/s) uploads/s=%.1f (%.0f pages/s) flush cpu ms/s=%.2f\n", st.readbacks * perSecond, st.readbackPages * perSecond,
                     st.readbackMs * perSecond, st.uploads * perSecond, st.uploadPages * perSecond, st.flushMs * perSecond);
        std::fprintf(stderr, "[gs:gpu] flush cpu ms/s: bin %.1f upload %.1f (map %.1f) submit %.1f | gpu ms/s: native %.1f high-res %.1f (%llu batches timed)\n", st.binMs * perSecond,
                     st.uploadMs * perSecond, st.uploadWaitMs * perSecond, st.submitMs * perSecond, st.gpuNativeMs * perSecond, st.gpuShadowMs * perSecond,
                     static_cast<unsigned long long>(st.gpuSamples));
        std::fprintf(stderr, "[gs:gpu] Vulkan: %.0f submits/s, %.1f MB/s of batch data, waits for the high-res queue %.1f/s (%.1f ms/s)\n", st.submits * perSecond,
                     st.uploadBytes * perSecond / 1.0e6, st.throttles * perSecond, st.throttleMs * perSecond);
        stats = Stats{};
    }
}

bool gsvk::DrawIfGpuIdle(GSGpuRaster &raster)
{
    if (raster.IsVulkan())
        return static_cast<GSVkRaster &>(raster).DrawIfGpuIdle();
    raster.Flush();
    return true;
}

size_t gsvk::QueueSame(GSGpuRaster &raster, const GSPreparedPrim *prims, size_t count)
{
    return raster.IsVulkan() ? static_cast<GSVkRaster &>(raster).QueueSame(prims, count) : 0u;
}

void gsvk::From(GSGpuRaster &raster, const GSPreparedPrim *prim)
{
    if (raster.IsVulkan())
        static_cast<GSVkRaster &>(raster).From(prim);
}

std::unique_ptr<GSGpuRaster> gsvk::Create(uint8_t *vram)
{
    if (!vram)
        return nullptr;
    auto r = std::make_unique<GSVkRaster>();
    if (!r->Init(vram))
        return nullptr;
    return r;
}

#endif
