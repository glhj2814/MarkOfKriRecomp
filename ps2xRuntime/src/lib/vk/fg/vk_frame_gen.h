#pragma once
// Makes the picture halfway between two composed pictures with AMD FSR 3.1 frame interpolation (FidelityFX SDK 1.1.4).
// The presenter owns one and records it into its own command buffers; the SDK's swapchain is not used.
//
//   record(): motion and depth of the newer picture through the graphics pipeline (small target), then optical flow and
//   interpolation in compute, then the 2D items over it. Cost follows the output size, not the internal resolution.
#include "../vk_passes.h"
#include "frame_motion.h"

#include <memory>

namespace mokvk
{
    class FrameGen
    {
    public:
        static constexpr uint32_t kFrames = 2;                  // recorded and not finished at a time
        static constexpr uint32_t kMotionW = 1024, kMotionH = 896; // the PS2 picture, twice

        FrameGen();
        ~FrameGen();
        static bool supported(const Context &ctx, const char **why = nullptr);
        bool create(Context &ctx, VkPipelineCache cache, uint32_t width, uint32_t height); // false: logged, unusable
        void destroy(Context &ctx); // the GPU is done with it
        bool sizeIs(uint32_t width, uint32_t height) const;

        // older, newer: composed pictures of the created size, readable by shaders. restart: `newer` only becomes the
        // starting point (first picture, after a cut); out() then holds nothing useful.
        bool record(Context &ctx, VkCommandBuffer cmd, uint32_t frame, const Target &older, const Target &newer, const FrameMotion &motion, bool restart);
        const Target &out() const; // readable by fragment shaders after the recorded commands
        // GPU time of the frame recorded in this slot before, in ms: motion, FSR, 2D items. The GPU must have finished it.
        bool times(Context &ctx, uint32_t frame, double (&ms)[3]);

    private:
        struct Impl;
        std::unique_ptr<Impl> m;
    };
}
