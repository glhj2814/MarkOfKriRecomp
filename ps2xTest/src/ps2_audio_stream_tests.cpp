#include "MiniTest.h"
#include "ps2_audio_stream.h"
#include "runtime/mok_auto_steps.h"
#include "runtime/gs/gs_hires.h"
#include "runtime/mok_volume.h"
#include "runtime/mok_hud_aspect.h"
#include "ps2x/iop/iop_subsystem.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <cmath>
#include <vector>

namespace
{
    std::vector<int16_t> rampFrames(size_t frames, int16_t first)
    {
        std::vector<int16_t> samples(frames * 2u);
        for (size_t i = 0; i < frames; ++i)
        {
            samples[i * 2u] = static_cast<int16_t>(first + static_cast<int16_t>(i));
            samples[i * 2u + 1u] = static_cast<int16_t>(-(first + static_cast<int16_t>(i)));
        }
        return samples;
    }
}

void register_ps2_audio_stream_tests()
{
    MiniTest::Case("Menus and HUD in widescreen", [](TestCase &tc)
    {
        tc.Run("the 2D overlay keeps its shape, full-screen pictures and the 3D world stay as they are", [](TestCase &t)
        {
            // One GIF packet with a sprite: its two corners (XYZ2) from x0 to x1 in picture pixels.
            constexpr int kOffset = 2048 - 256;
            const auto corners = [&](uint32_t program, float squeeze, int x0, int x1) {
                std::vector<uint8_t> packet(48u, 0u), out;
                const uint64_t lo = 2u | (1ull << 15) | (1ull << 46) | (6ull << 47) | (1ull << 60), hi = 5u;
                std::memcpy(packet.data(), &lo, 8u);
                std::memcpy(packet.data() + 8u, &hi, 8u);
                const uint16_t a = static_cast<uint16_t>((kOffset + x0) * 16), b = static_cast<uint16_t>((kOffset + x1) * 16);
                std::memcpy(packet.data() + 16u, &a, 2u);
                std::memcpy(packet.data() + 32u, &b, 2u);
                mokhud::noteXyOffset(kOffset * 16);
                mokhud::noteVu1Program(program);
                mokhud::setSqueeze(squeeze);
                const std::vector<uint8_t> &p = mokhud::transformPath1(packet.data(), 48u, out) ? out : packet;
                uint16_t c, d;
                std::memcpy(&c, p.data() + 16u, 2u);
                std::memcpy(&d, p.data() + 32u, 2u);
                return std::pair<int, int>(c / 16 - kOffset, d / 16 - kOffset);
            };
            t.IsTrue(corners(0x0590u, 0.75f, 0, 64) == std::pair<int, int>(64, 112), "an icon at the left edge moves in and gets narrower");
            t.IsTrue(corners(0x0590u, 0.75f, 224, 288) == std::pair<int, int>(232, 280), "one in the middle stays in the middle");
            t.IsTrue(corners(0x0590u, 0.75f, 0, 512) == std::pair<int, int>(0, 512), "a full-screen picture still fills the screen");
            t.IsTrue(corners(0x0590u, 1.0f, 0, 64) == std::pair<int, int>(0, 64), "WIDE changes nothing");
            t.IsTrue(corners(0x0100u, 0.75f, 0, 64) == std::pair<int, int>(0, 64), "the 3D world is not touched");
            mokhud::setSqueeze(1.0f);
            mokhud::noteVu1Program(0xFFFFFFFFu);
        });
    });

    MiniTest::Case("Automatic resolution", [](TestCase &tc)
    {
        tc.Run("5x to 8x are offered only where they fit", [](TestCase &t)
        {
            constexpr uint64_t GB = 1ull << 30, all = 0xFFFFFFFFu;
            t.IsTrue(gshires::highestScale(false, 10 * GB, all) == 8u, "10 GB: 8x");
            t.IsTrue(gshires::highestScale(false, 8 * GB - (200ull << 20), all) == 8u, "a card of 8 GB that reports a little less");
            t.IsTrue(gshires::highestScale(false, 6 * GB, all) == 4u, "6 GB: 4x");
            t.IsTrue(gshires::highestScale(true, 16 * GB, all) == 3u, "integrated: 3x, whatever memory it reports");
            t.IsTrue(gshires::highestScale(false, 10 * GB, 256ull << 20) == 8u, "8x is 256 MB in one buffer");
            t.IsTrue(gshires::highestScale(false, 10 * GB, (256ull << 20) - 1u) == 6u, "one byte short: 6x");
            t.IsTrue(gshires::highestScale(false, 10 * GB, 128ull << 20) == 5u, "128 MB: 5x");
            t.IsTrue(gshires::highestScale(false, 10 * GB, 64ull << 20) == 4u, "64 MB: 4x");
        });
        tc.Run("extra pictures one step sharper cost in line with the scale", [](TestCase &t)
        {
            t.IsTrue(std::abs(mokauto::costAt(8.0f, 2u, 3u) - 12.0f) < 0.001f, "8 ms at 2x are 12 ms at 3x");
            t.IsTrue(mokauto::costAt(8.0f, 0u, 3u) == 0.0f, "nothing measured yet");
        });
        tc.Run("a step up waits half a minute, and longer after one that did not hold", [](TestCase &t)
        {
            const auto wait = [](mokauto::StepUp &s) { double at = 0.0; while (at < 1000.0) { at += 0.5; if (s.update(0.5, true, true)) break; } return at; };
            mokauto::StepUp s;
            t.IsTrue(wait(s) == 30.0, "the first");
            s.update(0.5, false, true);
            s.wentDown();
            t.IsTrue(wait(s) == 60.0, "taken back at once: twice as long");
            for (int i = 0; i < 5; ++i) { s.wentDown(); (void)wait(s); }
            s.wentDown();
            t.IsTrue(wait(s) == 300.0, "never more than five minutes");
            for (int i = 0; i < 130; ++i) s.update(0.5, false, true);
            s.wentDown();
            t.IsTrue(wait(s) == 30.0, "a step that held is no failure");
        });
        tc.Run("one moment without room starts the wait again", [](TestCase &t)
        {
            mokauto::StepUp s;
            for (int i = 0; i < 59; ++i) t.IsTrue(!s.update(0.5, true, true), "too early");
            s.update(0.5, false, true);
            for (int i = 0; i < 59; ++i) t.IsTrue(!s.update(0.5, true, true), "again from the start");
            t.IsTrue(s.update(0.5, true, true), "then up");
        });
    });
    MiniTest::Case("Volume", [](TestCase &tc)
    {
        tc.Run("full volume leaves every sample as it is", [](TestCase &t)
        {
            std::vector<int16_t> s = {32767, -32768, 1, -1, 0, 12345}, was = s;
            mokvol::Fader f;
            f.apply(s.data(), 3u, mokvol::target(10, 10, true, true, true));
            t.IsTrue(s == was, "nothing changed");
        });
        tc.Run("off is silent, half is quieter, and a change has no jump", [](TestCase &t)
        {
            std::vector<int16_t> s(2000u * 2u, 20000);
            mokvol::Fader f;
            f.apply(s.data(), 2000u, 0.0f);
            int biggest = 0;
            for (size_t i = 2; i < s.size(); i += 2)
                biggest = std::max(biggest, std::abs(s[i] - s[i - 2]));
            t.IsTrue(biggest <= 22, "no step above a thousandth");
            t.IsTrue(s[1919] == 0 && s.back() == 0, "silent after 20 ms");
            std::vector<int16_t> up(2000u * 2u, 20000);
            f.apply(up.data(), 2000u, mokvol::gainOf(5));
            t.Equals(static_cast<int>(up.back()), 5000, "5 of 10 is a quarter of the amplitude");
        });
        tc.Run("movies and the background have their own rules", [](TestCase &t)
        {
            t.Equals(mokvol::target(10, 0, false, false, true), 1.0f, "movie volume means nothing outside movies");
            t.Equals(mokvol::target(10, 0, true, false, true), 0.0f, "movies off");
            t.Equals(mokvol::target(5, 5, true, false, true), 0.0625f, "movie volume comes on top of the master volume");
            t.Equals(mokvol::target(10, 10, false, true, false), 0.0f, "silent in the background");
            t.Equals(mokvol::target(10, 10, false, false, false), 1.0f, "plays on in the background");
            t.Equals(mokvol::target(-3, 99, true, false, true), 0.0f, "out of range is clamped");
        });
    });

    MiniTest::Case("Spu2FrameRing", [](TestCase &tc)
    {
        tc.Run("playback waits for the prebuffer, then keeps frame order", [](TestCase &t)
        {
            Spu2FrameRing ring(64u, 8u, 64u);
            std::vector<int16_t> out(8u, 7);
            const std::vector<int16_t> first = rampFrames(4u, 100);
            ring.push(first.data(), 4u);
            t.Equals(ring.pop(out.data(), 4u), size_t{0}, "a short queue must not start playback");
            t.Equals(out[0], int16_t{0}, "waiting for the prebuffer plays silence");

            const std::vector<int16_t> second = rampFrames(4u, 104);
            ring.push(second.data(), 4u);
            t.Equals(ring.pop(out.data(), 4u), size_t{4}, "a full prebuffer starts playback");
            t.Equals(out[0], int16_t{100}, "the oldest frame plays first");
            t.Equals(out[1], int16_t{-100}, "channels stay interleaved");
            t.Equals(out[6], int16_t{103}, "frames come out in order");
        });

        tc.Run("an underrun pads silence and rebuffers before resuming", [](TestCase &t)
        {
            Spu2FrameRing ring(64u, 8u, 64u);
            const std::vector<int16_t> frames = rampFrames(10u, 1);
            ring.push(frames.data(), 10u);
            std::vector<int16_t> out(32u, 7);
            t.Equals(ring.pop(out.data(), 16u), size_t{10}, "every queued frame should play");
            t.Equals(out[19], int16_t{-10}, "the last queued frame is intact");
            t.Equals(out[20], int16_t{0}, "the missing tail is silence");
            t.Equals(ring.underruns(), uint64_t{1}, "running dry is counted");

            const std::vector<int16_t> trickle = rampFrames(2u, 50);
            ring.push(trickle.data(), 2u);
            t.Equals(ring.pop(out.data(), 2u), size_t{0}, "a trickle after an underrun must wait for the prebuffer");
        });

        tc.Run("a queue far above its target plays faster, far below it slower, and near it unchanged", [](TestCase &t)
        {
            Spu2FrameRing ring(4096u, 8u, 4096u, 64u);
            const std::vector<int16_t> frames = rampFrames(256u, 0);
            ring.push(frames.data(), 256u);
            std::vector<int16_t> out(200u);
            t.Equals(ring.pop(out.data(), 100u), size_t{100}, "the callback is always filled");
            const size_t afterFast = ring.available();
            t.IsTrue(afterFast >= 150u && afterFast <= 152u, "a queue four times the target is consumed 5% faster than it plays");
            t.IsTrue(out[0] == 0 && out[2] > out[0] && out[198] > out[2], "faster playback keeps the ramp monotonic");

            Spu2FrameRing low(4096u, 8u, 4096u, 64u);
            low.push(frames.data(), 40u);
            t.Equals(low.pop(out.data(), 32u), size_t{32}, "the callback is filled from a short queue");
            t.Equals(low.available(), size_t{9}, "a queue below the target is stretched: 32 frames out, 31 consumed");

            Spu2FrameRing near(4096u, 8u, 4096u, 64u);
            near.push(frames.data(), 66u);
            t.Equals(near.pop(out.data(), 16u), size_t{16}, "playback starts");
            t.Equals(out[30], int16_t{15}, "within the dead band samples pass through untouched");
            t.Equals(near.available(), size_t{50}, "within the dead band one frame is consumed per frame played");
        });

        tc.Run("a full ring drops new frames and a long queue is trimmed to the latency cap", [](TestCase &t)
        {
            Spu2FrameRing ring(16u, 1u, 8u);
            const std::vector<int16_t> frames = rampFrames(20u, 0);
            t.Equals(ring.push(frames.data(), 20u), size_t{16}, "frames beyond capacity are dropped");
            std::vector<int16_t> out(8u);
            t.Equals(ring.pop(out.data(), 4u), size_t{4}, "playback starts");
            t.Equals(out[0], int16_t{8}, "audio more than the latency cap behind is skipped");
        });
    });

    MiniTest::Case("IopSpu2Output", [](TestCase &tc)
    {
        tc.Run("the IOP delivers SPU2 frames at 48 kHz of emulated time", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            // 0.1 s of EE time at 294.912 MHz.
            for (int i = 0; i < 100; ++i)
                subsystem.runEeCycles(294912u);
            t.IsTrue(host.audioFrames >= 4800u - 512u && host.audioFrames <= 4800u,
                     "0.1 s should yield 4800 frames, flushed in blocks of at most 512");
        });
    });
}
