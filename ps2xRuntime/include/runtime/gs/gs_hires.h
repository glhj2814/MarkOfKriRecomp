#pragma once

// Higher internal resolution hand-off between the settings (window thread), the GS thread (which
// draws and resolves at S times the resolution) and the presenter (which shows the result).

#include <cstdint>
#include <memory>
#include <vector>

namespace gshires
{
    // Wanted scale (1..4) from the Graphics page; the GS thread applies it at its next frame capture.
    inline constexpr uint32_t kMaxScale = 8u;
    // The highest scale offered. Above 4x a card needs 8 GB (some call 7.7 that): the GS memory is there scale x scale times for each of up
    // to four pictures drawn at once, and with it come the finished pictures. The largest buffer decides as well.
    constexpr uint32_t highestScale(bool lowEnd, uint64_t cardBytes, uint64_t largestBuffer)
    {
        uint32_t s = lowEnd ? 3u : cardBytes >= 7700ull << 20 ? kMaxScale : 4u;
        while (s > 4u && uint64_t{s} * s * (4u << 20) > largestBuffer)
            s = s == 8u ? 6u : s - 1u;
        return s;
    }
    uint32_t highestScale(); // of this PC's card
    void setWantedScale(uint32_t scale);
    uint32_t wantedScale();
    // Anisotropic filtering samples (1 = off, 2..16); applies only at a scale of 2 or more.
    void setWantedAniso(uint32_t samples);
    // Automatic resolution: the GS thread may draw below the wanted scale while the GPU falls behind. Off: always the
    // wanted scale, from the next frame capture on. PS2X_AUTO_RES=0/1 overrides it.
    void setAutoRes(bool on);
    // Scale in effect and whether the GPU renderer exists / is a slower or integrated GPU.
    uint32_t activeScale();
    bool available();
    bool lowEnd();

    // ---- Zero-copy path (window thread): the picture stays on the GPU in shared textures ----
    constexpr uint32_t kShareSlots = 8u; // at 240 pictures a second five were often all taken
    struct ShareRing
    {
        uint32_t generation = 0u, width = 0u, height = 0u;
        void *handles[kShareSlots] = {}; // legacy shared handles of the GS device's ring textures
        std::shared_ptr<void> vulkanOwner; // set: they are VkImages, see GSGpuRaster::ShareInfo
    };
    struct LatchedSlot
    {
        int slot = -1;
        uint32_t ringGen = 0u;
        uint64_t fence = 0u;
        uint32_t width = 0u, height = 0u;
    };
    void setZeroCopy(bool on); // the window opened the ring: the GS thread stops reading pictures back
    bool zeroCopy();
    uint64_t adapterLuid();    // LUID of the GPU the GS renderer runs on (0 = none)
    bool vulkanRaster();       // the GS renderer is the Vulkan one: only the Vulkan presenter can open its pictures
    bool shareRing(ShareRing &out);
    // 1: a new slot for the frame latched last (pinned until releaseSlot); -1: that frame is shown at the
    // PS2 resolution; 0: nothing latched since the last call.
    int takeLatchedSlot(LatchedSlot &out);
    void releaseSlot(int slot, uint32_t ringGen);
    bool waitSlot(uint64_t fence, uint32_t milliseconds); // the GS GPU finished the slot's picture

    // Presenter: the higher-resolution picture of the frame latched last, if there is one.
    // Returns false when that frame has none (it is then shown at the PS2 resolution).
    bool takeLatched(std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height, uint32_t &scale);
}
