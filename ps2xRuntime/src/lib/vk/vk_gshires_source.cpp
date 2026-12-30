#include "vk_gshires_source.h"

#include "runtime/gs/gs_hires.h"

namespace mokvk
{
    namespace
    {
        static_assert(gshires::kShareSlots <= kMaxShareSlots, "ring larger than the presenter supports");

        class GsHiresSource final : public ISharedFrameSource
        {
        public:
            bool shareRing(SharedRing &out) override
            {
                gshires::ShareRing r;
                if (!gshires::shareRing(r))
                    return false;
                out.generation = r.generation;
                out.width = r.width;
                out.height = r.height;
                out.count = gshires::kShareSlots;
                for (uint32_t i = 0; i < gshires::kShareSlots; ++i)
                    out.handles[i] = r.handles[i];
                out.vulkanOwner[0] = r.vulkanOwner;
                return true;
            }
            int takeLatchedSlot(SharedFrame &out) override
            {
                gshires::LatchedSlot s;
                const int r = gshires::takeLatchedSlot(s);
                out.slot = s.slot;
                out.ringGen = s.ringGen;
                out.fence = s.fence;
                out.width = s.width;
                out.height = s.height;
                return r;
            }
            bool waitSlot(const SharedFrame &f, uint32_t ms) override { return gshires::waitSlot(f.fence, ms); }
            void releaseSlot(int slot, uint32_t ringGen) override { gshires::releaseSlot(slot, ringGen); }
        };
    }

    ISharedFrameSource &gshiresSource()
    {
        static GsHiresSource s;
        return s;
    }
}
