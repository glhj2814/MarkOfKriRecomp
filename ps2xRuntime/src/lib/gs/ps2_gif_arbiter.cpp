#include "runtime/gs/ps2_gif_arbiter.h"
#include "../mok_mem_log.h"
#include <algorithm>
#include <cstring>

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
    return flg == 2u || flg == 3u;
}

namespace
{
    // Packet buffers are reused across drains: allocating one per GIF packet showed up in
    // gameplay profiles (operator new on the EE thread for every XGKICK).
    thread_local std::vector<std::vector<uint8_t>> t_gifBufferPool;
}

// Set by PS2Memory::submitGifPacket when it drains right after this packet: alone in the queue, the packet needs no
// copy (several hundred thousand small packets a second in a fight).
thread_local bool t_mokGifDrainsNext = false;

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    if (t_mokGifDrainsNext && m_queue.empty())
    {
        m_processFn(data, sizeBytes);
        return;
    }

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    if (!t_gifBufferPool.empty())
    {
        pkt.data = std::move(t_gifBufferPool.back());
        mokpc::g_mem.gifPoolBytes.fetch_sub(pkt.data.capacity(), std::memory_order_relaxed);
        t_gifBufferPool.pop_back();
    }
    pkt.data.resize(sizeBytes);
    std::memcpy(pkt.data.data(), data, sizeBytes);
    m_queue.push_back(std::move(pkt));
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    if (m_queue.size() > 1u)
    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [](const GifArbiterPacket &a, const GifArbiterPacket &b)
                     {
                         // DIRECTHL cannot preempt PATH3 IMAGE transfers.
                         if (a.path2DirectHl != b.path2DirectHl || a.path3Image != b.path3Image)
                         {
                             if (a.path3Image && b.path2DirectHl)
                                 return true;
                             if (a.path2DirectHl && b.path3Image)
                                 return false;
                         }
                         return pathPriority(a.pathId) < pathPriority(b.pathId);
                     });

    for (size_t i = 0; i < m_queue.size(); ++i)
    {
        auto &pkt = m_queue[i];
        if (!pkt.data.empty())
        {
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
        }
    }
    for (auto &pkt : m_queue)
    {
        // At most 64 x 64 KB = 4 MB per thread (with 1 MB buffers it was 64 MB, kept until exit).
        if (pkt.data.capacity() != 0u && pkt.data.capacity() <= (64u << 10) && t_gifBufferPool.size() < 64u)
        {
            pkt.data.clear();
            mokpc::g_mem.gifPoolBytes.fetch_add(pkt.data.capacity(), std::memory_order_relaxed);
            t_gifBufferPool.push_back(std::move(pkt.data));
        }
    }
    m_queue.clear();
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}
