#pragma once
// The on-screen FPS counter (fps_counter in pc_settings.ini: 0 off, 1 FPS, 2 FPS with details).
//
// What is counted: the game's own picture flips. The game's thread reports every change of the displayed frame buffer
// (FlipRing::push; the same event as game_fps in PS2X_PERF_LOG, but counted where it happens instead of sampled once per
// window frame), with its time and the vblank count. The window thread reads the ring and works the numbers out.
// No locks: one writer, one reader.
//
// The FlipRing / FpsMeter part has no dependencies, so it can be tested offline.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

struct Rectangle;

namespace mokfps
{
    constexpr int64_t kSecondNs = 1'000'000'000;
    constexpr int64_t kWindowNs = kSecondNs;      // the numbers cover the last second
    constexpr int64_t kRefreshNs = kSecondNs / 4; // and change at most four times a second
    constexpr double kVblanksPerSecond = 1.0e6 / 16667.0; // EeScheduler's vblank period

    struct Flip
    {
        int64_t ns = 0;    // steady clock
        uint64_t tick = 0; // vblanks so far
    };

    class FlipRing
    {
    public:
        static constexpr uint32_t kSize = 512; // seconds of flips: the reader never meets the writer

        void push(int64_t ns, uint64_t tick) // the game's thread only
        {
            const uint64_t n = m_count.load(std::memory_order_relaxed);
            m_ns[n % kSize].store(ns, std::memory_order_relaxed);
            m_tick[n % kSize].store(tick, std::memory_order_relaxed);
            m_count.store(n + 1, std::memory_order_release);
        }
        uint64_t count() const { return m_count.load(std::memory_order_acquire); }
        Flip at(uint64_t i) const
        {
            return {m_ns[i % kSize].load(std::memory_order_relaxed), m_tick[i % kSize].load(std::memory_order_relaxed)};
        }

    private:
        std::atomic<uint64_t> m_count{0};
        std::atomic<int64_t> m_ns[kSize] = {};
        std::atomic<uint64_t> m_tick[kSize] = {};
    };

    struct Reading
    {
        double fps = 0.0;     // new pictures per second
        double shown = 0.0;   // with the generated ones (frame generation), 0 = none
        double frameMs = 0.0; // average time per picture, 0 = none
        double vps = 0.0;     // vblanks per second (60 = full speed)
        double speed = 0.0;   // per cent of the PS2's speed
    };

    class FpsMeter // window thread only
    {
    public:
        // Once per window frame. Returns true when the reading was worked out again.
        bool update(const FlipRing &ring, int64_t now, uint64_t tick)
        {
            if (m_valid && now - m_last < kRefreshNs)
                return false;
            m_last = now;
            m_valid = true;
            m_reading = Reading{};

            // Flips of the second before the newest one.
            const uint64_t count = ring.count();
            const Flip newest = count ? ring.at(count - 1) : Flip{};
            if (count && now - newest.ns < kWindowNs)
            {
                Flip first = newest;
                uint64_t intervals = 0;
                const uint64_t most = std::min<uint64_t>(count, FlipRing::kSize / 2);
                // Half a vblank of slack, so that the flip exactly one second back is not in and out by turns.
                while (intervals + 1 < most)
                {
                    const Flip f = ring.at(count - 2 - intervals);
                    if (newest.ns - f.ns > kWindowNs + 8'000'000)
                        break;
                    first = f;
                    ++intervals;
                }
                // Flip to flip is exact. When the next flip is clearly overdue the time since counts too, so a stall
                // brings the number down at once.
                Flip end = newest;
                const int64_t average = intervals ? (newest.ns - first.ns) / static_cast<int64_t>(intervals) : 0;
                if (!intervals || now - newest.ns > 2 * average + 20'000'000)
                    end = {now, tick};
                const double seconds = static_cast<double>(end.ns - first.ns) / kSecondNs;
                if (intervals && seconds > 0.0)
                {
                    m_reading.fps = static_cast<double>(intervals) / seconds;
                    m_reading.frameMs = 1000.0 / m_reading.fps;
                    m_reading.vps = static_cast<double>(end.tick - first.tick) / seconds;
                }
            }
            // No flips to go by (a still picture): vblanks since the reading of about a second ago.
            if (m_reading.fps == 0.0 && m_snaps)
            {
                const Flip &old = m_snap[m_snaps >= kSnaps ? m_snaps % kSnaps : 0];
                if (now > old.ns && tick >= old.tick)
                    m_reading.vps = static_cast<double>(tick - old.tick) * kSecondNs / static_cast<double>(now - old.ns);
            }
            m_snap[m_snaps++ % kSnaps] = {now, tick};
            m_reading.speed = 100.0 * m_reading.vps / kVblanksPerSecond;
            return true;
        }
        const Reading &reading() const { return m_reading; }
        void reset()
        {
            m_valid = false;
            m_snaps = 0;
        }

    private:
        static constexpr uint32_t kSnaps = 4; // x kRefreshNs = one second
        Reading m_reading;
        Flip m_snap[kSnaps] = {};
        uint32_t m_snaps = 0;
        int64_t m_last = 0;
        bool m_valid = false;
    };

    constexpr int kMaxLines = 4;
    // The lines shown for a mode (0 off, 1 FPS, 2 details). Returns how many.
    inline int formatLines(const Reading &r, int mode, std::string (&lines)[kMaxLines])
    {
        if (mode <= 0)
            return 0;
        char t[32];
        const auto whole = [](double v) { return static_cast<int>(std::lround(std::clamp(v, 0.0, 999.0))); };
        std::snprintf(t, sizeof(t), "%d FPS", whole(r.fps));
        if (r.shown > 0.0)
            std::snprintf(t, sizeof(t), "%d FPS / %d REAL", whole(r.shown), whole(r.fps));
        lines[0] = t;
        if (mode == 1)
            return 1;
        if (r.frameMs > 0.0)
            std::snprintf(t, sizeof(t), "%.1f MS", std::min(r.frameMs, 999.9));
        else
            std::snprintf(t, sizeof(t), "-- MS");
        lines[1] = t;
        std::snprintf(t, sizeof(t), "%d VBLANK/S", whole(r.vps));
        lines[2] = t;
        std::snprintf(t, sizeof(t), "SPEED %d%%", whole(r.speed));
        lines[3] = t;
        return 4;
    }

    // Font pixels to window pixels: 20 pixel letters at 1080p, 40 at 4K.
    inline int textScale(float pictureHeight)
    {
        return pictureHeight < 600.0f ? 1 : std::clamp(static_cast<int>(std::lround(pictureHeight / 540.0f)), 2, 8);
    }
}

// Implemented in mok_pc_settings.cpp.
namespace mokpc
{
    // The game shows a new picture (the game's thread). tick: vblanks so far.
    void fpsNoteFlip(uint64_t tick);
    uint64_t fpsFlipCount(); // flips so far

    // The counter as a small opaque picture, drawn the same way by both renderers.
    struct FpsPanel
    {
        const uint8_t *rgba = nullptr; // width x height RGBA8; valid until the next fpsPanel()
        int width = 0, height = 0;
        int x = 0, y = 0;     // top left corner in window pixels
        uint32_t version = 0; // changes with the pixels
    };
    // Window thread, once per frame. pic: where the game's picture is drawn. hdr: the frame is mapped to HDR afterwards.
    // Returns false when there is nothing to draw (setting off).
    bool fpsPanel(const Rectangle &pic, float screenWidth, float screenHeight, uint64_t tick, bool hdr, FpsPanel &out);
    // Draws it with OpenGL into the current frame.
    void fpsDrawGl(const Rectangle &pic, float screenWidth, float screenHeight, uint64_t tick);
    // Window pictures (PS2X_SHOT_FILE) are taken without the counter; PS2X_FPS_IN_SHOTS=1 keeps it, to check it.
    bool fpsInShots();
}
