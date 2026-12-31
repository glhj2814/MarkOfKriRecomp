#pragma once
// High frame rates (graphics.frame_rate above 60): extra pictures between the game's own.
//
// The game keeps running at 60 steps a second. What it sends to the GS for picture N is recorded on the GS thread
// and drawn again by a second GS renderer with its own GS memory, each primitive's corners moved part of the way back
// to where the same primitive was in picture N-1. The game, its GS memory and its timing never see any of it.
// Primitives that cannot be found again in picture N-1 are drawn where picture N has them; when the two pictures do
// not belong together (a cut, a slow frame, a repeated picture) no extra picture is made and the real one is shown.
//
// The window shows real pictures one vblank late, so that both ends of an interval are known. Vulkan window only.
// Design, costs and tests: audits/high_fps/IMPLEMENTATION_PLAN.md.

#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#include <vector>

namespace mokvk
{
    class ISharedFrameSource;
    struct SharedFrame;
    struct FrameMotion;
}

// Everything in a GS backend that the next command can depend on.
struct GSSecondaryState
{
    std::vector<uint8_t> vram;
    std::array<uint16_t, 512> clut{};
    std::array<uint32_t, 2> clutCbp{};
    GSTransferCommand transfer{};
    GSTransferSnapshot transferState{};
    std::array<uint8_t, 4> uploadCarry{};
    uint32_t uploadCarryBytes = 0u;
};

namespace mokhfps
{
    // ---- Settings (any thread) ----
    constexpr int kDisplayRate = -1; // as many as the display shows
    void setTarget(int hz);          // 60 or less: off
    bool selected();                 // a rate above 60 is chosen and the display can show it

    // Whether the game's GS renderer draws on the GPU (Direct3D 11 or Vulkan compute; the second one is of the same kind).
    // Set when the renderer is made. False: everything here stands aside and the window uses the game's own source.
    void setSupported(bool gpuRenderer);
    bool supported();

    // Automatic resolution (GS thread) goes before the rate: while the resolution can go down, extra pictures that come
    // late ask for that, and only then does the rate step down.
    void setCanLowerResolution(bool can);
    bool takeLowerResolution(); // asked for since the last call
    void gpuBehind();           // the game's own drawing waits for the GPU: the extra pictures must give way
    bool holdsEasily();         // the present rate, with hardly a picture late and none of the game's own
    bool roomForScale(uint32_t real);  // for the extra pictures, if the real ones went up to this resolution
    void scaleGoesUp(uint32_t real);   // the real ones do: the extra pictures start a step below them
    int currentRate();          // pictures a second drawn by GS renderers now; 0: off or stepped down to 60

    // Frame generation (graphics.frame_generation; vk/fg/): the picture halfway between two real ones is made from them on
    // the GPU instead of drawn again: 60 -> 120. While on it takes the place of the frame rate setting. The window's
    // presenter does the work and says whether it can.
    void setFrameGeneration(bool on);
    bool frameGeneration();
    bool generating();                    // it runs: shownPerSecond() counts its pictures too
    const char *frameGenerationBlocked(); // why it cannot run now, for the settings page; null: it can
    class Generator
    {
    public:
        virtual ~Generator() = default;
        virtual const char *blocked() = 0;
        virtual bool generate(const mokvk::SharedFrame &newer, const mokvk::FrameMotion &motion) = 0;
        virtual bool ready(uint32_t milliseconds) = 0;
    };
    void setGenerator(Generator *generator); // window thread; null: gone

    // ---- GS thread: the game's command stream, in order ----
    bool tapping();
    void tapPrims(std::vector<uint8_t> &&records); // GSPrimitiveBatch records, already drawn by the game's renderer
    void tapPrim(const GSPrimitiveBatch &batch);
    void tapLoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    void tapTransfer(const GSTransferCommand &command);
    void tapUpload(std::vector<uint8_t> &&bytes);
    void tapTextureFlush();
    void tapClear(const GSContext &context, uint32_t rgba);
    void tapWriteVram(const uint32_t (&args)[6]);
    // A vblank in the stream. scale, aniso: what the game's renderer draws at. True: call giveState with the
    // renderer's state as it is now, before the next command.
    bool tapCapture(const GSPresentationRequest &display, uint32_t scale, uint32_t aniso);
    void giveState(GSSecondaryState &&state);

    // ---- Window thread ----
    void noteLatched(uint64_t tick);             // vblank of the high-resolution picture latched last
    void setDisplay(int refreshHz, void *window); // the monitor the window (HWND) is on; 0 Hz: unknown
    void lowPriorityThread();                    // the calling thread steps back behind the game's own
    void windowReady(bool vulkan);               // the Vulkan presenter runs (true) or is about to stop (false)
    bool enabled();                              // a rate above 60 is on: loopEnd replaces the window's own wait
    mokvk::ISharedFrameSource &source();         // for the window whenever supported(), also with the rate off
    // One pass of the window loop: loopBegin; draw a picture if it says so; while nextExtra(): draw one more;
    // loopEnd, which holds the pass at one vblank. After each present: presented, with how long it waited for the display.
    bool loopBegin(bool nativeOnly);
    bool nextExtra();
    bool extraIsGenerated();                     // the picture nextExtra asked for is the generator's
    void presented(double waitedMs);
    void mark(const char *what, double fence = 0.0, double slot = 0.0, double send = 0.0, double all = 0.0, double reset = 0.0, double take = 0.0, double record = 0.0, double ran = 0.0, double image = 0.0); // PS2X_HFPS_TRACE
    void loopEnd();
    double shownPerSecond();                     // new pictures shown in the last second; 0 when off
}
