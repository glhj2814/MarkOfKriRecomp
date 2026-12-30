#include "vk_presenter.h"

#include "vk_child_window.h"
#include "vk_context.h"
#include "vk_d3d11_import.h"
#include "vk_passes.h"
#include "vk_pipeline_cache.h"
#include "vk_swapchain.h"
#include "fg/vk_frame_gen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#if defined(_WIN32)
#include <intrin.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mokvk
{
    namespace
    {
        constexpr uint32_t kFramesInFlight = 2;
        // For Stats::lastRanMs: the thread's own processor cycles and the clock that counts always.
#if defined(_WIN32)
        uint64_t threadCycles()
        {
            ULONG64 cycles = 0;
            QueryThreadCycleTime(GetCurrentThread(), &cycles);
            return cycles;
        }
        uint64_t allCycles() { return __rdtsc(); }
#else
        uint64_t threadCycles() { return 0; }
        uint64_t allCycles() { return 0; }
#endif
        constexpr uint64_t kTimeoutNs = 2'000'000'000ull; // a GPU or window that hangs longer counts as failed

        struct Picture
        {
            VkImageView view = VK_NULL_HANDLE;
            uint32_t texW = 0, texH = 0; // texture size
            uint32_t w = 0, h = 0;       // used part (top-left)
            uint32_t beside = 0;         // SharedFrame::besideHeight
        };

        struct Release
        {
            int slot;
            uint32_t gen;
        };

        struct Frame
        {
            VkCommandPool pool = VK_NULL_HANDLE;
            VkCommandBuffer cmd = VK_NULL_HANDLE;
            VkFence fence = VK_NULL_HANDLE;
            VkSemaphore imageAvailable = VK_NULL_HANDLE;
            VkFence imageFence = VK_NULL_HANDLE; // the same moment, for the CPU: tells a wait for the display from one for the GPU
            bool imagePending = false;
            VkDescriptorPool descriptors = VK_NULL_HANDLE;
            // CPU picture upload (drawNative)
            VkBuffer staging = VK_NULL_HANDLE;
            VmaAllocation stagingAlloc = VK_NULL_HANDLE;
            void *stagingPtr = nullptr;
            VkDeviceSize stagingSize = 0;
            VkImage native = VK_NULL_HANDLE;
            VmaAllocation nativeAlloc = VK_NULL_HANDLE;
            VkImageView nativeView = VK_NULL_HANDLE;
            uint32_t nativeW = 0, nativeH = 0;
            // small picture over the frame (drawOverlay); one per frame in flight, so an upload never meets a read
            VkBuffer overlayStaging = VK_NULL_HANDLE;
            VmaAllocation overlayStagingAlloc = VK_NULL_HANDLE;
            void *overlayStagingPtr = nullptr;
            VkDeviceSize overlayStagingSize = 0;
            VkImage overlay = VK_NULL_HANDLE;
            VmaAllocation overlayAlloc = VK_NULL_HANDLE;
            VkImageView overlayView = VK_NULL_HANDLE;
            uint32_t overlayW = 0, overlayH = 0, overlayVersion = 0;
            bool overlayFilled = false;
            // screenshot readback
            VkBuffer readback = VK_NULL_HANDLE;
            VmaAllocation readbackAlloc = VK_NULL_HANDLE;
            void *readbackPtr = nullptr;
            VkDeviceSize readbackSize = 0;
            bool readbackPending = false;
            uint32_t readbackW = 0, readbackH = 0;
            VkFormat readbackFormat = VK_FORMAT_UNDEFINED;
            std::vector<Release> releases; // shared slots to hand back once this frame's fence signals
            ISharedFrameSource *releaseTo = nullptr;
            bool submitted = false;
        };

        void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                          VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess,
                          uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED)
        {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = srcStage;
            b.srcAccessMask = srcAccess;
            b.dstStageMask = dstStage;
            b.dstAccessMask = dstAccess;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = srcFamily;
            b.dstQueueFamilyIndex = dstFamily;
            b.image = image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &di);
        }
    }

    class VkPresenter final : public IPresenter
    {
    public:
        ~VkPresenter() override { shutdown(); }

        bool init(const InitParams &p) override
        {
            const double t0 = nowMs();
            params_ = p;
            if (!p.parentHwnd)
                return false;
            if (p.testFailFrame < 0)
            {
                logf("test: init failure requested");
                return false;
            }
            child_ = createChildWindow(p.parentHwnd, std::max(1, p.width), std::max(1, p.height));
            if (!child_)
            {
                logf("child window creation failed");
                return false;
            }
            if (!ctx_.create(p.adapterLuid, p.validation))
                return fail();
            std::snprintf(stats_.deviceName, sizeof(stats_.deviceName), "%s", ctx_.props.deviceName);
            const ImportSupport sup = probeD3D11Import(ctx_);
            stats_.kmtImportSupported = sup.kmtImportable;
            stats_.ntImportSupported = sup.ntImportable;
            if (!sup.kmtImportable && !ctx_.shared)
            {
                logf("this driver cannot import the GS renderer's shared textures");
                return fail();
            }
            if (!swap_.createSurface(ctx_, child_))
                return fail();
            if (!cache_.create(ctx_, p.cacheDir, Passes::shaderHash()))
                return fail();
            stats_.pipelineCacheHit = cache_.hit;
            if (!passes_.create(ctx_))
                return fail();
            for (Frame &f : frames_)
                if (!createFrame(f))
                    return fail();
            width_ = std::max(1, p.width);
            height_ = std::max(1, p.height);
            vsync_ = p.vsync;
            wantHdr_ = p.hdr;
            if (!recreateSwapchain())
            {
                if (swap_.createFailed)
                    return fail();
                logf("swapchain deferred (zero-size window)");
            }
            // Warm the common pipelines (SDR copy, HDR composite + mapping) so a later HDR toggle does not hitch;
            // the other passes are made on first use (pipeline cache hit after the first run).
            if (!passes_.pipelineFor(ctx_, cache_.cache, PassId::Blit, swap_.format != VK_FORMAT_UNDEFINED && !swap_.hdr ? swap_.format : VK_FORMAT_B8G8R8A8_UNORM) ||
                !passes_.pipelineFor(ctx_, cache_.cache, PassId::Blit, Passes::kTargetFormat) ||
                !passes_.pipelineFor(ctx_, cache_.cache, PassId::Hdr, VK_FORMAT_R16G16B16A16_SFLOAT))
                return fail();
            stats_.initMs = nowMs() - t0;
            ready_ = true;
            logf("presenter ready in %.1f ms", stats_.initMs);
            return true;
        }

        void resize(int width, int height) override
        {
            width = std::max(1, width);
            height = std::max(1, height);
            if (width == width_ && height == height_)
                return;
            width_ = width;
            height_ = height;
            resizeChildWindow(child_, width, height);
            dirty_ = true;
        }

        void setVsync(bool on) override
        {
            if (on != vsync_)
            {
                vsync_ = on;
                dirty_ = true;
            }
        }

        void setHdr(bool on) override
        {
            if (on != wantHdr_)
            {
                wantHdr_ = on;
                dirty_ = true;
            }
        }

        void beginFrame() override
        {
            if (!ready_ || failed_)
                return;
            frameStart_ = nowMs();
            threadStart_ = threadCycles();
            counterStart_ = allCycles();
            Frame &f = frames_[frameIndex_];
            stats_.lastWaitSlotMs = 0.0;
            const bool imageBack = waitImage(f);
            stats_.lastImageMs = nowMs() - frameStart_;
            const bool drawn = imageBack && (!f.submitted || waitFence(f));
            stats_.lastFenceMs = nowMs() - frameStart_;
            if (!drawn)
                return;
            f.submitted = false;
            finishFrame(f);
            vkResetDescriptorPool(ctx_.device, f.descriptors, 0);
            vkResetCommandPool(ctx_.device, f.pool, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(f.cmd, &bi);
            recording_ = true;
            picture_ = Picture{};
            showGenerated_ = false;
            overlayShown_ = false;
            stats_.lastResetMs = nowMs() - frameStart_ - stats_.lastFenceMs;
        }

        void drawNative(const uint8_t *rgba, uint32_t w, uint32_t h) override
        {
            if (!recording_ || !rgba || !w || !h)
                return;
            Frame &f = frames_[frameIndex_];
            if (heldSource_)
                dropHeld(f, *heldSource_); // the PS2-resolution picture replaces the hi-res one: hand the slot back
            const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;
            if (!ensureStaging(f, bytes) || !ensureNative(f, w, h))
            {
                setFailed("picture upload", VK_ERROR_OUT_OF_DEVICE_MEMORY);
                return;
            }
            std::memcpy(f.stagingPtr, rgba, static_cast<size_t>(bytes));
            vmaFlushAllocation(ctx_.allocator, f.stagingAlloc, 0, VK_WHOLE_SIZE);
            recordUpload(f.cmd, f.staging, f.native, w, h);
            picture_ = {f.nativeView, f.nativeW, f.nativeH, w, h};
        }

        void drawOverlay(const uint8_t *rgba, uint32_t w, uint32_t h, int x, int y, uint32_t version) override
        {
            if (!recording_ || !rgba || !w || !h)
                return;
            Frame &f = frames_[frameIndex_];
            if (!f.overlayFilled || f.overlayVersion != version || f.overlayW != w || f.overlayH != h)
            {
                const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;
                f.overlayFilled = false;
                if (!ensureHostBuffer(f.overlayStaging, f.overlayStagingAlloc, f.overlayStagingPtr, f.overlayStagingSize, bytes,
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false) ||
                    !ensureSampledImage(f.overlay, f.overlayAlloc, f.overlayView, f.overlayW, f.overlayH, w, h))
                    return; // the frame is shown without it
                std::memcpy(f.overlayStagingPtr, rgba, static_cast<size_t>(bytes));
                vmaFlushAllocation(ctx_.allocator, f.overlayStagingAlloc, 0, VK_WHOLE_SIZE);
                recordUpload(f.cmd, f.overlayStaging, f.overlay, w, h);
                f.overlayVersion = version;
                f.overlayFilled = true;
            }
            overlayX_ = x;
            overlayY_ = y;
            overlayShown_ = true;
        }

        bool drawHiRes(ISharedFrameSource &src) override
        {
            if (!recording_)
                return false;
            Frame &f = frames_[frameIndex_];
            SharedRing ring;
            if (!src.shareRing(ring))
            {
                dropHeld(f, src);
                return false;
            }
            if (!ring_.valid || ring.generation != ring_.generation)
            {
                // Earlier frames may still sample the old ring: wait for them, then hand back their slots.
                waitAllFrames();
                dropHeld(f, src);
                releaseNow(f);
                if (!ring_.import(ctx_, ring))
                {
                    setFailed("importing the shared picture ring", VK_ERROR_INVALID_EXTERNAL_HANDLE);
                    return false;
                }
                ++stats_.ringImports;
            }
            SharedFrame sf;
            const int r = src.takeLatchedSlot(sf);
            if (r < 0)
            {
                dropHeld(f, src);
                return false;
            }
            if (r > 0)
            {
                if (sf.ringGen != ring_.generation || sf.slot < 0 || static_cast<uint32_t>(sf.slot) >= ring_.count)
                {
                    src.releaseSlot(sf.slot, sf.ringGen);
                    return held_.slot >= 0 ? usePicture() : false;
                }
                if (held_.slot == sf.slot && held_.ringGen == sf.ringGen)
                {
                    // Unchanged picture (menus, pauses): the source latched the slot on screen again. It is already
                    // owned and readable here, so only the second pin goes back.
                    src.releaseSlot(sf.slot, sf.ringGen);
                    return usePicture();
                }
                const double tw = nowMs();
                const bool done = src.waitSlot(sf, 25);
                stats_.lastWaitSlotMs = nowMs() - tw;
                if (!done)
                {
                    src.releaseSlot(sf.slot, sf.ringGen); // not drawn yet: keep the previous picture, as OpenGL does
                    return held_.slot >= 0 ? usePicture() : false;
                }
                dropHeld(f, src);
                held_ = sf;
                heldSource_ = &src;
                // Acquire from the external (D3D11) owner. GENERAL as old layout keeps the D3D11 contents.
                imageBarrier(f.cmd, ring_.slots[sf.slot].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                             ring_.producerFamily, familyFor(ring_));
            }
            if (held_.slot < 0)
                return false;
            return usePicture();
        }

        void endFrame(const PresentParams &pp) override
        {
            if (!recording_)
                return;
            Frame &f = frames_[frameIndex_];
            recording_ = false;
            if (params_.testFailFrame > 0 && stats_.frames >= static_cast<uint64_t>(params_.testFailFrame))
                setFailed("test request", VK_ERROR_UNKNOWN);
            if (failed_)
            {
                vkEndCommandBuffer(f.cmd); // never submitted; shutdown() hands its slots back
                return;
            }
            if (dirty_ || !swap_.swapchain)
            {
                recordReleases(f);
                vkEndCommandBuffer(f.cmd);
                submit(f, VK_NULL_HANDLE, VK_NULL_HANDLE);
                waitAllFrames();
                if (recreateSwapchain())
                    createErrors_ = 0;
                else if (swap_.createFailed && ++createErrors_ >= 30)
                    setFailed("creating the swapchain", VK_ERROR_INITIALIZATION_FAILED);
                advance();
                return;
            }
            const double ta = nowMs();
            stats_.lastTakeMs = ta - frameStart_ - stats_.lastFenceMs - stats_.lastResetMs - stats_.lastWaitSlotMs;
            uint32_t imageIndex = 0;
            VkResult r = vkAcquireNextImageKHR(ctx_.device, swap_.swapchain, kTimeoutNs, f.imageAvailable, f.imageFence, &imageIndex);
            f.imagePending = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
            stats_.lastAcquireMs = nowMs() - ta;
            if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
            {
                // No image for 2 s: the window may be hidden by the system; three times in a row is a failure.
                const bool late = r == VK_TIMEOUT || r == VK_NOT_READY;
                if (late)
                    logf("no swapchain image for 2 s (%s)", resultName(r));
                if ((late && ++acquireTimeouts_ >= 3) || (!late && r != VK_ERROR_OUT_OF_DATE_KHR))
                    setFailed("vkAcquireNextImageKHR", r);
                dirty_ = true;
                recordReleases(f);
                vkEndCommandBuffer(f.cmd);
                submit(f, VK_NULL_HANDLE, VK_NULL_HANDLE);
                advance();
                return;
            }
            acquireTimeouts_ = 0;
            VkImage img = swap_.images[imageIndex];
            const uint32_t ew = swap_.extent.width, eh = swap_.extent.height;
            // Source-resolution passes (anti-aliasing, sharpening) first, then the frame into the swapchain
            // image, or with an HDR swapchain into the SDR composite that the HDR mapping reads (as GL does).
            Source pic{};
            const Target *composed = composedPicture(pp); // frame generation has it at the window's size already
            const bool havePic = composed || (picture_.view && prepareSource(f, pp, pic));
            PresentParams copyPp = pp;
            if (composed)
            {
                pic = {composed->view, int(composed->w), int(composed->h), Rect{0.0f, 0.0f, float(composed->w), float(composed->h)}, int(composed->w), int(composed->h)};
                copyPp.filter = Filter::Nearest;
                copyPp.bicubic = false;
            }
            const bool viaComposite = swap_.hdr;
            if (viaComposite && !composite_.ensure(ctx_, ew, eh))
            {
                setFailed("HDR composite", VK_ERROR_OUT_OF_DEVICE_MEMORY);
                vkEndCommandBuffer(f.cmd);
                return;
            }
            if (viaComposite)
            {
                beginTargetWrite(f.cmd, composite_);
                beginRender(f.cmd, composite_.view, ew, eh, true, pp.clearR, pp.clearG, pp.clearB, 1.0f);
                if (havePic)
                    drawFinal(f, copyPp, pic, Passes::kTargetFormat, ew, eh);
                drawOverlayPass(f, Passes::kTargetFormat);
                vkCmdEndRendering(f.cmd);
                endTargetWrite(f.cmd, composite_);
            }
            imageBarrier(f.cmd, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            if (viaComposite)
            {
                beginRender(f.cmd, swap_.views[imageIndex], ew, eh, false);
                drawHdrMapping(f, pp);
                vkCmdEndRendering(f.cmd);
            }
            else
            {
                beginRender(f.cmd, swap_.views[imageIndex], ew, eh, true, pp.clearR, pp.clearG, pp.clearB, 1.0f);
                if (havePic)
                    drawFinal(f, copyPp, pic, swap_.format, ew, eh);
                drawOverlayPass(f, swap_.format);
                vkCmdEndRendering(f.cmd);
            }

            const bool capture = screenshotWanted_ && ensureReadback(f, VkDeviceSize(swap_.extent.width) * swap_.extent.height * 4);
            if (capture && viaComposite)
            {
                imageBarrier(f.cmd, composite_.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                recordReadback(f, composite_.image, Passes::kTargetFormat);
                imageBarrier(f.cmd, composite_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            if (capture && !viaComposite)
            {
                imageBarrier(f.cmd, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                             VK_ACCESS_2_TRANSFER_READ_BIT);
                recordReadback(f, img, swap_.format);
                imageBarrier(f.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                             VK_PIPELINE_STAGE_2_NONE, 0);
            }
            else
                imageBarrier(f.cmd, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
            recordReleases(f);
            vkEndCommandBuffer(f.cmd);
            const double ts = nowMs();
            stats_.lastRecordMs = ts - ta - stats_.lastAcquireMs;
            submit(f, f.imageAvailable, swap_.renderDone[imageIndex]);
            stats_.lastSubmitMs = nowMs() - ts;
            if (failed_)
                return;

            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &swap_.renderDone[imageIndex];
            pi.swapchainCount = 1;
            pi.pSwapchains = &swap_.swapchain;
            pi.pImageIndices = &imageIndex;
            const double tp = nowMs();
            r = vkQueuePresentKHR(ctx_.queue, &pi);
            stats_.lastPresentMs = nowMs() - tp;
            if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
                dirty_ = true;
            else if (r != VK_SUCCESS)
                setFailed("vkQueuePresentKHR", r);
            ++stats_.frames;
            stats_.lastFrameCpuMs = nowMs() - frameStart_;
            const uint64_t counted = allCycles() - counterStart_;
            stats_.lastRanMs = counted ? stats_.lastFrameCpuMs * double(threadCycles() - threadStart_) / double(counted) : 0.0;
            if (stats_.frames == 2 && !cacheSaved_)
                cacheSaved_ = cache_.save(ctx_); // once after the first warm frames
            advance();
        }

        void requestScreenshot() override { screenshotWanted_ = true; }

        bool takeScreenshot(std::vector<uint8_t> &rgba, uint32_t &w, uint32_t &h) override
        {
            if (!ready_)
                return false;
            for (Frame &f : frames_)
            {
                if (!f.readbackPending)
                    continue;
                if (f.submitted && !waitFence(f))
                    return false;
                vmaInvalidateAllocation(ctx_.allocator, f.readbackAlloc, 0, VK_WHOLE_SIZE);
                w = f.readbackW;
                h = f.readbackH;
                rgba.resize(size_t(w) * h * 4);
                const uint8_t *s = static_cast<const uint8_t *>(f.readbackPtr);
                const bool bgra = f.readbackFormat == VK_FORMAT_B8G8R8A8_UNORM;
                for (size_t i = 0; i < size_t(w) * h; ++i)
                {
                    rgba[i * 4 + 0] = s[i * 4 + (bgra ? 2 : 0)];
                    rgba[i * 4 + 1] = s[i * 4 + 1];
                    rgba[i * 4 + 2] = s[i * 4 + (bgra ? 0 : 2)];
                    rgba[i * 4 + 3] = 255;
                }
                f.readbackPending = false;
                return true;
            }
            return false;
        }

        void shutdown() override
        {
            if (!ctx_.device)
            {
                swap_.destroy(ctx_); // init stopped early: the instance (and surface) may exist
                ctx_.destroy();
                destroyChildWindow(child_);
                child_ = nullptr;
                return;
            }
            if (recording_)
            {
                vkEndCommandBuffer(frames_[frameIndex_].cmd);
                recording_ = false;
            }
            ctx_.waitIdle();
            for (Frame &f : frames_)
            {
                f.submitted = false;
                finishFrame(f);
            }
            if (held_.slot >= 0 && heldSource_)
                heldSource_->releaseSlot(held_.slot, held_.ringGen);
            held_ = SharedFrame{};
            if (ready_)
                cache_.save(ctx_);
            ring_.destroy(ctx_);
            destroyGeneration();
            for (Frame &f : frames_)
                destroyFrame(f);
            for (PassTargets &set : passTargets_)
                set.destroy(ctx_);
            composite_.destroy(ctx_);
            passes_.destroy(ctx_);
            cache_.destroy(ctx_);
            swap_.destroy(ctx_);
            ctx_.destroy();
            destroyChildWindow(child_);
            child_ = nullptr;
            ready_ = false;
        }

#include "fg/vk_presenter_fg.inl" // generate() and what belongs to it

        const Stats &stats() const override { return stats_; }
        bool hdrActive() const override { return swap_.hdr; }
        bool failed() const override { return failed_; }
        const char *name() const override { return "Vulkan"; }

    private:
        struct PassTargets // of prepareSource(), all of one size
        {
            Target a, b, edges, weights;
            uint64_t used = 0;
            void destroy(Context &ctx)
            {
                for (Target *t : {&a, &b, &edges, &weights})
                    t->destroy(ctx);
                used = 0;
            }
        };

        bool fail()
        {
            shutdown();
            return false;
        }

        // First unrecoverable error: logged once; from here on every call is a no-op until shutdown().
        void setFailed(const char *what, VkResult r)
        {
            if (failed_)
                return;
            failed_ = true;
            logf("%s failed (%s): the Vulkan presenter stops", what, resultName(r));
        }

        // Until the display has given back the image this frame drew into. The frame's own fence comes after it.
        bool waitImage(Frame &f)
        {
            if (!f.imagePending)
                return true;
            const VkResult r = vkWaitForFences(ctx_.device, 1, &f.imageFence, VK_TRUE, kTimeoutNs);
            if (r != VK_SUCCESS)
            {
                setFailed("waiting for the display", r);
                return false;
            }
            f.imagePending = false;
            vkResetFences(ctx_.device, 1, &f.imageFence);
            return true;
        }

        bool waitFence(Frame &f)
        {
            const VkResult r = vkWaitForFences(ctx_.device, 1, &f.fence, VK_TRUE, kTimeoutNs);
            if (r != VK_SUCCESS)
                setFailed("waiting for the GPU", r);
            return r == VK_SUCCESS;
        }

        void recordReadback(Frame &f, VkImage image, VkFormat format)
        {
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {swap_.extent.width, swap_.extent.height, 1};
            vkCmdCopyImageToBuffer(f.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.readback, 1, &c);
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1;
            di.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(f.cmd, &di);
            f.readbackPending = true;
            f.readbackW = swap_.extent.width;
            f.readbackH = swap_.extent.height;
            f.readbackFormat = format;
            screenshotWanted_ = false;
        }

        bool createFrame(Frame &f)
        {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pci.queueFamilyIndex = ctx_.queueFamily;
            MOKVK_CHECK(vkCreateCommandPool(ctx_.device, &pci, nullptr, &f.pool));
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = f.pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            MOKVK_CHECK(vkAllocateCommandBuffers(ctx_.device, &ai, &f.cmd));
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            MOKVK_CHECK(vkCreateFence(ctx_.device, &fci, nullptr, &f.fence));
            MOKVK_CHECK(vkCreateFence(ctx_.device, &fci, nullptr, &f.imageFence));
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            MOKVK_CHECK(vkCreateSemaphore(ctx_.device, &sci, nullptr, &f.imageAvailable));
            // Up to 8 passes a frame (SMAA copy/edge/weight/blend, CAS, final, overlay, HDR mapping); room to spare.
            const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLER, 32}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64}};
            VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dpi.maxSets = 16;
            dpi.poolSizeCount = 2;
            dpi.pPoolSizes = ps;
            MOKVK_CHECK(vkCreateDescriptorPool(ctx_.device, &dpi, nullptr, &f.descriptors));
            return true;
        }

        void destroyFrame(Frame &f)
        {
            if (f.nativeView)
                vkDestroyImageView(ctx_.device, f.nativeView, nullptr);
            if (f.native)
                vmaDestroyImage(ctx_.allocator, f.native, f.nativeAlloc);
            if (f.staging)
                vmaDestroyBuffer(ctx_.allocator, f.staging, f.stagingAlloc);
            if (f.overlayView)
                vkDestroyImageView(ctx_.device, f.overlayView, nullptr);
            if (f.overlay)
                vmaDestroyImage(ctx_.allocator, f.overlay, f.overlayAlloc);
            if (f.overlayStaging)
                vmaDestroyBuffer(ctx_.allocator, f.overlayStaging, f.overlayStagingAlloc);
            if (f.readback)
                vmaDestroyBuffer(ctx_.allocator, f.readback, f.readbackAlloc);
            if (f.descriptors)
                vkDestroyDescriptorPool(ctx_.device, f.descriptors, nullptr);
            if (f.imageAvailable)
                vkDestroySemaphore(ctx_.device, f.imageAvailable, nullptr);
            if (f.fence)
                vkDestroyFence(ctx_.device, f.fence, nullptr);
            if (f.imageFence)
                vkDestroyFence(ctx_.device, f.imageFence, nullptr);
            if (f.pool)
                vkDestroyCommandPool(ctx_.device, f.pool, nullptr);
            f = Frame{};
        }

        bool ensureHostBuffer(VkBuffer &buf, VmaAllocation &alloc, void *&ptr, VkDeviceSize &have, VkDeviceSize bytes, VkBufferUsageFlags usage,
                              bool readback)
        {
            if (buf && have >= bytes)
                return true;
            if (buf)
                vmaDestroyBuffer(ctx_.allocator, buf, alloc);
            buf = VK_NULL_HANDLE;
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = bytes;
            bci.usage = usage;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                        (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
            VmaAllocationInfo info{};
            MOKVK_CHECK(vmaCreateBuffer(ctx_.allocator, &bci, &aci, &buf, &alloc, &info));
            ptr = info.pMappedData;
            have = bytes;
            return true;
        }

        bool ensureStaging(Frame &f, VkDeviceSize bytes)
        {
            return ensureHostBuffer(f.staging, f.stagingAlloc, f.stagingPtr, f.stagingSize, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
        }

        bool ensureReadback(Frame &f, VkDeviceSize bytes)
        {
            return ensureHostBuffer(f.readback, f.readbackAlloc, f.readbackPtr, f.readbackSize, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        }

        bool ensureNative(Frame &f, uint32_t w, uint32_t h)
        {
            return ensureSampledImage(f.native, f.nativeAlloc, f.nativeView, f.nativeW, f.nativeH, w, h);
        }

        // Staging buffer -> whole image, left readable by the fragment shader.
        static void recordUpload(VkCommandBuffer cmd, VkBuffer staging, VkImage image, uint32_t w, uint32_t h)
        {
            imageBarrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                         0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {w, h, 1};
            vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            imageBarrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        // An RGBA8 image that is uploaded to and sampled, made again when its size changes.
        bool ensureSampledImage(VkImage &image, VmaAllocation &alloc, VkImageView &view, uint32_t &haveW, uint32_t &haveH, uint32_t w, uint32_t h)
        {
            if (image && view && haveW == w && haveH == h)
                return true;
            if (view)
                vkDestroyImageView(ctx_.device, view, nullptr);
            if (image)
                vmaDestroyImage(ctx_.allocator, image, alloc);
            image = VK_NULL_HANDLE;
            view = VK_NULL_HANDLE;
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {w, h, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            MOKVK_CHECK(vmaCreateImage(ctx_.allocator, &ici, &aci, &image, &alloc, nullptr));
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = VK_FORMAT_R8G8B8A8_UNORM;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            MOKVK_CHECK(vkCreateImageView(ctx_.device, &vci, nullptr, &view));
            haveW = w;
            haveH = h;
            return true;
        }

        // A picture that is enlarged beside larger ones that are shrunk (3x beside 4x at 1440p) shows its sharpening more: with
        // three quarters of it both are equally sharp. Where both are enlarged or both are shrunk they need the same.
        float sharpenShare(const PresentParams &pp) const
        {
            const float shown = (pp.dst.height > 0.0f ? pp.dst.height : static_cast<float>(swap_.extent.height)) * 1.05f;
            return static_cast<float>(picture_.beside) > shown && static_cast<float>(picture_.h) <= shown ? 0.75f : 1.0f;
        }
        bool usePicture()
        {
            const ImportedImage &s = ring_.slots[held_.slot];
            const uint32_t w = held_.width ? std::min(held_.width, ring_.width) : ring_.width;
            const uint32_t h = held_.height ? std::min(held_.height, ring_.height) : ring_.height;
            picture_ = {s.view, ring_.width, ring_.height, w, h, held_.besideHeight};
            return true;
        }

        // The held slot leaves the screen: its ownership goes back to D3D11 at the end of this frame and the slot
        // is handed back to the source once this frame's fence signals (queue order covers all earlier frames).
        void dropHeld(Frame &f, ISharedFrameSource &src)
        {
            if (held_.slot < 0)
                return;
            f.releases.push_back({held_.slot, held_.ringGen});
            f.releaseTo = &src;
            heldSource_ = &src;
            held_ = SharedFrame{};
        }

        void recordReleases(Frame &f)
        {
            for (const Release &r : f.releases)
                if (ring_.valid && r.gen == ring_.generation && static_cast<uint32_t>(r.slot) < ring_.count)
                    imageBarrier(f.cmd, ring_.slots[r.slot].image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_NONE, 0, familyFor(ring_), ring_.producerFamily);
        }

        // Our side of an ownership transfer; none for the GS renderer's own images (shared between the queue families).
        uint32_t familyFor(const ImportedRing &r) const { return r.producerFamily == VK_QUEUE_FAMILY_IGNORED ? VK_QUEUE_FAMILY_IGNORED : ctx_.queueFamily; }

        void releaseNow(Frame &f)
        {
            if (f.releaseTo)
                for (const Release &r : f.releases)
                    f.releaseTo->releaseSlot(r.slot, r.gen);
            f.releases.clear();
        }

        // After the frame's fence: hand back slots.
        void finishFrame(Frame &f) { releaseNow(f); }

        void waitAllFrames()
        {
            for (Frame &f : frames_)
                if (f.submitted && &f != &frames_[frameIndex_])
                {
                    if (!waitFence(f))
                        return; // shutdown() waits for the device and hands the slots back
                    f.submitted = false;
                    finishFrame(f);
                }
            vkQueueWaitIdle(ctx_.queue);
        }

        void submit(Frame &f, VkSemaphore wait, VkSemaphore signal)
        {
            VkSemaphoreSubmitInfo ws{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            ws.semaphore = wait;
            ws.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSemaphoreSubmitInfo ss{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            ss.semaphore = signal;
            ss.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkCommandBufferSubmitInfo cs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cs.commandBuffer = f.cmd;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.waitSemaphoreInfoCount = wait ? 1u : 0u;
            si.pWaitSemaphoreInfos = &ws;
            si.signalSemaphoreInfoCount = signal ? 1u : 0u;
            si.pSignalSemaphoreInfos = &ss;
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cs;
            vkResetFences(ctx_.device, 1, &f.fence);
            const VkResult r = vkQueueSubmit2(ctx_.queue, 1, &si, f.fence);
            if (r != VK_SUCCESS)
                setFailed("vkQueueSubmit2", r);
            f.submitted = r == VK_SUCCESS;
        }

        void advance() { frameIndex_ = (frameIndex_ + 1) % kFramesInFlight; }

        bool recreateSwapchain()
        {
            ctx_.waitIdle();
            const bool ok = swap_.create(ctx_, static_cast<uint32_t>(width_), static_cast<uint32_t>(height_), vsync_, wantHdr_);
            if (ok)
            {
                dirty_ = false;
                ++stats_.swapchainRecreates;
                stats_.hdrActive = swap_.hdr;
                std::snprintf(stats_.presentMode, sizeof(stats_.presentMode), "%s", presentModeName(swap_.presentMode));
            }
            return ok;
        }

        // A picture to sample: the view, its texture size and the rectangle of it that holds the frame.
        struct Source
        {
            VkImageView view = VK_NULL_HANDLE;
            int texW = 1, texH = 1;
            Rect src;
            int w = 1, h = 1; // frame size in pixels (GL: w, h of presentFrame)
        };

        // GL setPassUniforms + the DrawTexturePro source rectangle (Vulkan images are top-down: no flip).
        static MokPresentPush sourcePush(const Source &in, float sharp = 0.0f)
        {
            MokPresentPush p{};
            fillPassPush(p, in.texW, in.texH, in.w, in.h, sharp);
            const float tw = static_cast<float>(in.texW), th = static_cast<float>(in.texH);
            p.uvXform = PushF4{in.src.x / tw, in.src.y / th, in.src.width / tw, in.src.height / th};
            return p;
        }

        void targetPass(Frame &f, Target &t, PassId id, const VkImageView *srcs, uint32_t count, VkSampler sampler, const MokPresentPush &push,
                        bool clearToZero)
        {
            beginTargetWrite(f.cmd, t);
            beginRender(f.cmd, t.view, t.w, t.h, clearToZero, 0.0f, 0.0f, 0.0f, 0.0f);
            const VkViewport vp{0.0f, 0.0f, float(t.w), float(t.h), 0.0f, 1.0f};
            const VkRect2D sc{{0, 0}, {t.w, t.h}};
            if (!passes_.draw(ctx_, cache_.cache, f.cmd, f.descriptors, id, Passes::kTargetFormat, srcs, count, sampler, push, vp, sc))
                setFailed("picture pass", VK_ERROR_INITIALIZATION_FAILED);
            vkCmdEndRendering(f.cmd);
            endTargetWrite(f.cmd, t);
        }

        // The pass targets for a picture of this size. The real pictures and the extra ones between them can have different
        // resolutions and take turns many times a second, so each size keeps its own. Only a size that has none takes the
        // set unused for longest; an earlier frame may still read that one's images, so wait for those frames first.
        PassTargets &targetsFor(uint32_t w, uint32_t h)
        {
            PassTargets *found = &passTargets_[0];
            for (PassTargets &set : passTargets_)
            {
                if (set.a.image && set.a.w == w && set.a.h == h)
                {
                    found = &set;
                    break;
                }
                if (set.used < found->used)
                    found = &set;
            }
            if (found->a.image && (found->a.w != w || found->a.h != h))
            {
                waitAllFrames();
                found->destroy(ctx_);
            }
            found->used = ++passTurn_;
            return *found;
        }

        // presentFrame's source-resolution part: SMAA, then CAS, ping-ponging the targets a/b like
        // g_passTarget[0]/[1]. Recorded outside any rendering scope.
        bool prepareSource(Frame &f, const PresentParams &pp, Source &out)
        {
            Rect s = pp.src;
            if (s.width <= 0.0f || s.height <= 0.0f)
                s = {0.0f, 0.0f, float(picture_.w), float(picture_.h)};
            out.view = picture_.view;
            out.texW = static_cast<int>(std::max(1u, picture_.texW));
            out.texH = static_cast<int>(std::max(1u, picture_.texH));
            out.src = s;
            out.w = std::max(1, static_cast<int>(s.width));
            out.h = std::max(1, static_cast<int>(s.height));
            const uint32_t w = static_cast<uint32_t>(out.w), h = static_cast<uint32_t>(out.h);
            const bool doSmaa = pp.aa == AntiAlias::Smaa;
            if (doSmaa && !passes_.ensureSmaaTables(ctx_))
            {
                setFailed("SMAA lookup tables", VK_ERROR_OUT_OF_DEVICE_MEMORY);
                return true;
            }
            const bool doSharpen = pp.sharpen > 0.0f;
            if (!doSmaa && !doSharpen)
                return true;
            PassTargets &set = targetsFor(w, h);
            Target &passA = set.a, &passB = set.b, &edges = set.edges, &weights = set.weights;
            if (!passA.ensure(ctx_, w, h) || !passB.ensure(ctx_, w, h) || (doSmaa && (!edges.ensure(ctx_, w, h) || !weights.ensure(ctx_, w, h))))
            {
                setFailed("picture pass targets", VK_ERROR_OUT_OF_DEVICE_MEMORY);
                return true;
            }
            Target *targets[2] = {&passA, &passB};
            int target = 0;
            const Source whole{VK_NULL_HANDLE, out.w, out.h, Rect{0.0f, 0.0f, float(out.w), float(out.h)}, out.w, out.h};
            if (doSmaa)
            {
                // 0: the picture at its own size; 1: edges; 2: blending weights; 3: neighbourhood blending -> passB.
                // The OpenGL passes work on a bottom-up copy. SMAA is not symmetric (edges belong to a pixel's top and
                // left), so the copy is mirrored here too and the result read back mirrored: same pixels as OpenGL.
                MokPresentPush copy = sourcePush(out);
                copy.uvXform.y += copy.uvXform.w;
                copy.uvXform.w = -copy.uvXform.w;
                targetPass(f, passA, PassId::Blit, &out.view, 1, passes_.linear, copy, false);
                MokPresentPush sp{};
                sp.smaaMetrics = PushF4{1.0f / float(w), 1.0f / float(h), float(w), float(h)};
                targetPass(f, edges, PassId::SmaaEdge, &passA.view, 1, VK_NULL_HANDLE, sp, true);
                const VkImageView wsrc[3] = {edges.view, passes_.areaView, passes_.searchView};
                targetPass(f, weights, PassId::SmaaWeight, wsrc, 3, VK_NULL_HANDLE, sp, true);
                const VkImageView bsrc[2] = {passA.view, weights.view};
                targetPass(f, passB, PassId::SmaaBlend, bsrc, 2, VK_NULL_HANDLE, sp, false);
                out = whole;
                out.src = {0.0f, float(out.h), float(out.w), -float(out.h)};
                out.view = passB.view;
                target = 0;
            }
            if (doSharpen)
            {
                Target &t = *targets[target];
                targetPass(f, t, PassId::Cas, &out.view, 1, passes_.linear, sourcePush(out, pp.sharpen * sharpenShare(pp)), false);
                out = whole;
                out.view = t.view;
            }
            return true;
        }

        // presentFrame's last draw into dst: supersampling downsample, bicubic, or a bilinear / point copy.
        void drawFinal(Frame &f, const PresentParams &pp, const Source &pic, VkFormat format, uint32_t ew, uint32_t eh)
        {
            Rect d = pp.dst;
            if (d.width <= 0.0f || d.height <= 0.0f)
                d = {0.0f, 0.0f, float(ew), float(eh)};
            const bool minify = pic.src.width > d.width * 1.05f || std::fabs(pic.src.height) > d.height * 1.05f;
            MokPresentPush push = sourcePush(pic);
            PassId id = PassId::Blit;
            VkSampler sampler = pp.filter == Filter::Nearest ? passes_.point : passes_.linear;
            if (minify)
            {
                id = PassId::Down;
                sampler = passes_.linear;
                push.ratio = PushF2{std::fabs(pic.src.width) / std::max(1.0f, d.width), std::fabs(pic.src.height) / std::max(1.0f, d.height)};
            }
            else if (pp.bicubic)
            {
                id = PassId::Bicubic;
                sampler = passes_.point;
            }
            const VkViewport vp{d.x, d.y, d.width, d.height, 0.0f, 1.0f};
            const int32_t x0 = std::max(0, int32_t(d.x)), y0 = std::max(0, int32_t(d.y));
            const int32_t x1 = std::min(int32_t(ew), int32_t(d.x + d.width + 0.5f));
            const int32_t y1 = std::min(int32_t(eh), int32_t(d.y + d.height + 0.5f));
            if (x1 <= x0 || y1 <= y0)
                return;
            const VkRect2D sc{{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}};
            if (!passes_.draw(ctx_, cache_.cache, f.cmd, f.descriptors, id, format, &pic.view, 1, sampler, push, vp, sc))
                setFailed("final picture pass", VK_ERROR_INITIALIZATION_FAILED);
        }

        // The small picture of drawOverlay(), pixel for pixel, inside the render scope of the final picture.
        void drawOverlayPass(Frame &f, VkFormat format)
        {
            const int32_t ew = int32_t(swap_.extent.width), eh = int32_t(swap_.extent.height);
            if (!overlayShown_)
                return;
            const int32_t w = int32_t(f.overlayW), h = int32_t(f.overlayH);
            const int32_t x0 = std::max(0, overlayX_), y0 = std::max(0, overlayY_);
            const int32_t x1 = std::min(ew, overlayX_ + w), y1 = std::min(eh, overlayY_ + h);
            if (x1 <= x0 || y1 <= y0)
                return;
            MokPresentPush push{};
            fillPassPush(push, w, h, w, h, 0.0f);
            const VkViewport vp{float(overlayX_), float(overlayY_), float(w), float(h), 0.0f, 1.0f};
            const VkRect2D sc{{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}};
            if (!passes_.draw(ctx_, cache_.cache, f.cmd, f.descriptors, PassId::Blit, format, &f.overlayView, 1, passes_.point, push, vp, sc))
                setFailed("overlay pass", VK_ERROR_INITIALIZATION_FAILED);
        }

        // hdrFrameEnd: SDR composite -> scRGB with highlight expansion (or flat at paper white when pp.hdr is off).
        void drawHdrMapping(Frame &f, const PresentParams &pp)
        {
            const uint32_t ew = swap_.extent.width, eh = swap_.extent.height;
            MokPresentPush push{};
            fillPassPush(push, int(ew), int(eh), int(ew), int(eh), 0.0f);
            push.uvXform = PushF4{0.0f, 0.0f, 1.0f, 1.0f};
            const float paper = std::max(1.0f, pp.paperNits);
            push.paperScale = paper / 80.0f;
            push.peakRatio = pp.hdr ? std::max(1.0f, pp.peakNits / paper) : 1.0f;
            push.knee = std::clamp(pp.knee, 0.0f, 0.99f);
            push.srgb = pp.srgbCurve ? 1.0f : 0.0f;
            const VkViewport vp{0.0f, 0.0f, float(ew), float(eh), 0.0f, 1.0f};
            const VkRect2D sc{{0, 0}, {ew, eh}};
            if (!passes_.draw(ctx_, cache_.cache, f.cmd, f.descriptors, PassId::Hdr, swap_.format, &composite_.view, 1, passes_.point, push, vp, sc))
                setFailed("HDR mapping pass", VK_ERROR_INITIALIZATION_FAILED);
        }

        InitParams params_{};
        Context ctx_;
        Swapchain swap_;
        PipelineCache cache_;
        Passes passes_;
        PassTargets passTargets_[3]; // the resolutions of the extra pictures: 4X, 3X, 2X
        uint64_t passTurn_ = 0;
        Target composite_;
        ImportedRing ring_;
        Frame frames_[kFramesInFlight];
        uint64_t threadStart_ = 0, counterStart_ = 0;
        uint32_t frameIndex_ = 0;
        void *child_ = nullptr;
        int width_ = 1, height_ = 1;
        bool vsync_ = true, wantHdr_ = false, dirty_ = false, ready_ = false, recording_ = false;
        bool screenshotWanted_ = false, cacheSaved_ = false, failed_ = false;
        int createErrors_ = 0, acquireTimeouts_ = 0;
        Picture picture_;
        bool overlayShown_ = false;
        int overlayX_ = 0, overlayY_ = 0;
        SharedFrame held_;
        ISharedFrameSource *heldSource_ = nullptr;
        double frameStart_ = 0.0;
        Stats stats_;
    };

    std::unique_ptr<IPresenter> createVulkanPresenter() { return std::make_unique<VkPresenter>(); }
}
