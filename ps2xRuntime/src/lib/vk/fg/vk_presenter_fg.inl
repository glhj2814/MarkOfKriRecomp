// Part of class VkPresenter (vk_presenter.cpp): pictures between two real ones by frame generation.
//
// Real pictures are composed once at the size they have in the window (anti-aliasing, sharpening and scaling as always)
// into composed_[], generation works from those, and showing them is then only a copy.

        struct Composed
        {
            Target target;
            SharedFrame of;
            PresentParams how;
            bool valid = false;
        };

        static uint32_t shownW(const PresentParams &pp) { return static_cast<uint32_t>(std::max(0.0f, pp.dst.width + 0.5f)); }
        static uint32_t shownH(const PresentParams &pp) { return static_cast<uint32_t>(std::max(0.0f, pp.dst.height + 0.5f)); }
        static bool isOf(const Composed &c, const SharedFrame &f, const PresentParams &pp)
        {
            const PresentParams &a = c.how;
            return c.valid && c.of.slot == f.slot && c.of.ringGen == f.ringGen && c.of.fence == f.fence && c.target.w == shownW(pp) && c.target.h == shownH(pp) &&
                   a.filter == pp.filter && a.bicubic == pp.bicubic && a.aa == pp.aa && a.sharpen == pp.sharpen && pp.src.width <= 0.0f;
        }
        const Target *composedPicture(const PresentParams &pp) const
        {
            if (showGenerated_)
                return &gen_->out();
            if (!gen_ || held_.slot < 0 || !ring_.valid || picture_.view != ring_.slots[held_.slot].view)
                return nullptr;
            for (const Composed &c : composed_)
                if (isOf(c, held_, pp))
                    return &c.target;
            return nullptr;
        }

        bool canGenerate(const char **why) override
        {
            if (genBroken_ && why)
                *why = "it could not start";
            return !genBroken_ && FrameGen::supported(ctx_, why);
        }

        bool generate(ISharedFrameSource &src, const SharedFrame &newer, const FrameMotion &motion, const PresentParams &given) override
        {
            genPending_ = false;
            if (!ready_ || failed_ || recording_ || genBroken_ || !ring_.valid || newer.ringGen != ring_.generation || held_.slot < 0 || newer.slot < 0 ||
                static_cast<uint32_t>(newer.slot) >= ring_.count)
                return false;
            PresentParams pp = given;
            pp.src = Rect{};
            const uint32_t w = shownW(pp), h = shownH(pp);
            if (w < 256u || h < 256u || w > 8192u || h > 8192u || !src.waitSlot(newer, 12))
                return false;
            if (!gen_ || !gen_->sizeIs(w, h))
            {
                destroyGeneration();
                gen_ = std::make_unique<FrameGen>();
                bool made = FrameGen::supported(ctx_) && gen_->create(ctx_, cache_.cache, w, h);
                for (Frame &f : genFrames_)
                    made = made && createFrame(f);
                for (Composed &c : composed_)
                    made = made && c.target.ensure(ctx_, w, h);
                if (!made)
                {
                    logf("frame generation is off for this run");
                    destroyGeneration();
                    genBroken_ = true;
                    return false;
                }
            }
            const uint32_t at = genIndex_;
            Frame &f = genFrames_[at];
            if (f.submitted && !waitFence(f))
                return false;
            // The SDK gives up what the picture before used while this one is recorded.
            if (genFrames_[genLast_].submitted && !waitFence(genFrames_[genLast_]))
                return false;
            f.submitted = false;
            gen_->times(ctx_, at, stats_.generateMs);
            vkResetDescriptorPool(ctx_.device, f.descriptors, 0);
            vkResetCommandPool(ctx_.device, f.pool, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(f.cmd, &bi);

            Composed &older = composed_[newest_], &next = composed_[newest_ ^ 1u];
            const bool restart = !motion.usable || !isOf(older, held_, pp);
            const VkImage image = ring_.slots[newer.slot].image;
            imageBarrier(f.cmd, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            const Picture shown = picture_;
            picture_ = {ring_.slots[newer.slot].view, ring_.width, ring_.height, newer.width ? std::min(newer.width, ring_.width) : ring_.width,
                        newer.height ? std::min(newer.height, ring_.height) : ring_.height};
            Source pic{};
            prepareSource(f, pp, pic);
            picture_ = shown;
            PresentParams whole = pp;
            whole.dst = {0.0f, 0.0f, float(w), float(h)};
            beginTargetWrite(f.cmd, next.target);
            beginRender(f.cmd, next.target.view, w, h, true);
            drawFinal(f, whole, pic, Passes::kTargetFormat, w, h);
            vkCmdEndRendering(f.cmd);
            endTargetWrite(f.cmd, next.target);
            imageBarrier(f.cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0);
            next.of = newer;
            next.how = pp;
            next.valid = true;
            const bool recorded = gen_->record(ctx_, f.cmd, at, older.valid ? older.target : next.target, next.target, motion, restart);
            vkEndCommandBuffer(f.cmd);
            if (!recorded || failed_)
            {
                older.valid = next.valid = false;
                genBroken_ = true; // nothing was submitted: only this feature stops
                return false;
            }
            submit(f, VK_NULL_HANDLE, VK_NULL_HANDLE);
            newest_ ^= 1u;
            genLast_ = at;
            genIndex_ = (genIndex_ + 1u) % FrameGen::kFrames;
            genPending_ = !restart && !failed_;
            stats_.generated += genPending_ ? 1u : 0u;
            return genPending_;
        }

        bool generatedReady(uint32_t ms) override
        {
            return genPending_ && gen_ && genFrames_[genLast_].submitted &&
                   vkWaitForFences(ctx_.device, 1, &genFrames_[genLast_].fence, VK_TRUE, uint64_t(ms) * 1'000'000ull) == VK_SUCCESS;
        }

        void drawGenerated() override
        {
            if (recording_ && gen_ && genPending_)
                showGenerated_ = true;
        }

        void destroyGeneration()
        {
            if (!gen_)
                return;
            ctx_.waitIdle();
            gen_->destroy(ctx_);
            gen_.reset();
            for (Frame &f : genFrames_)
                destroyFrame(f);
            for (Composed &c : composed_)
            {
                c.target.destroy(ctx_);
                c = Composed{};
            }
            genPending_ = showGenerated_ = false;
        }

        std::unique_ptr<FrameGen> gen_;
        Frame genFrames_[FrameGen::kFrames];
        Composed composed_[2];
        uint32_t newest_ = 0, genIndex_ = 0, genLast_ = 0;
        bool genPending_ = false, showGenerated_ = false, genBroken_ = false;
