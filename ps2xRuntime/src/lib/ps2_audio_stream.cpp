#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"
#include "runtime/mok_volume.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t targetLatencyFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_targetLatency(std::min(targetLatencyFrames, capacityFrames))
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    if (count < frames)
        m_pushDroppedFrames.fetch_add(frames - count, std::memory_order_relaxed);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    m_pushedTotal.fetch_add(count, std::memory_order_relaxed);
    return count;
}

size_t Spu2FrameRing::popPlain(int16_t *out, size_t frames)
{
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;

    if (m_starving && queued < m_prebuffer)
    {
        std::memset(out, 0, frames * 2u * sizeof(int16_t));
        return 0u;
    }
    m_starving = false;

    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
    }

    // Playback rate: 1.0 within 10% of the target, otherwise up to 5% faster (queue long) or slower
    // (queue short). The rate only moves with the fill level, so steady producers converge quietly.
    // PS2X_AUDIO_SMOOTH_RATE slews the rate instead of recomputing it per callback, and keeps the
    // fractional phase across the whole stream, removing the small discontinuities at deadband edges.
    static const bool smoothRate = std::getenv("PS2X_AUDIO_SMOOTH_RATE") != nullptr;
    double targetRatio = 1.0;
    if (m_targetLatency != 0u)
    {
        constexpr double kDeadBand = 0.1;
        constexpr double kMaxDeviation = 0.05;
        const double deviation = (static_cast<double>(queued) - static_cast<double>(m_targetLatency)) /
                                 static_cast<double>(m_targetLatency);
        if (deviation > kDeadBand || deviation < -kDeadBand)
            targetRatio = 1.0 + std::clamp(deviation, -1.0, 1.0) * kMaxDeviation;
    }

    double ratio = targetRatio;
    if (smoothRate)
    {
        constexpr double kSlewPerCallback = 0.0002;
        m_smoothedRatio += std::clamp(targetRatio - m_smoothedRatio, -kSlewPerCallback, kSlewPerCallback);
        ratio = m_smoothedRatio;
    }

    size_t produced = 0u;
    const bool keepPhase = smoothRate || ratio != 1.0;
    double phase = keepPhase ? m_phase : 0.0;
    while (produced < frames)
    {
        const size_t base = static_cast<size_t>(phase);
        const double frac = phase - static_cast<double>(base);
        if (base >= queued || (frac > 0.0 && base + 1u >= queued))
            break;
        const size_t index0 = (read + base) % m_capacity;
        const size_t index1 = (read + base + 1u) % m_capacity;
        for (size_t channel = 0; channel < 2u; ++channel)
        {
            const int16_t s0 = m_samples[index0 * 2u + channel];
            const int16_t s1 = (frac > 0.0) ? m_samples[index1 * 2u + channel] : s0;
            out[produced * 2u + channel] = static_cast<int16_t>(std::lrint(s0 + (s1 - s0) * frac));
        }
        ++produced;
        phase += ratio;
    }
    size_t consumed = static_cast<size_t>(phase);
    if (consumed > queued)
        consumed = queued;
    m_phase = keepPhase ? phase - static_cast<double>(consumed) : 0.0;
    m_readIndex.store((read + consumed) % m_capacity, std::memory_order_release);

    if (produced < frames)
    {
        std::memset(out + produced * 2u, 0, (frames - produced) * 2u * sizeof(int16_t));
        m_starving = true;
        m_phase = 0.0;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    return produced;
}

// ---- Time-stretch path --------------------------------------------------------------------------
// WSOLA: 1024-frame Hann windows, 512-frame synthesis hop. Each step takes the next window from
// the input at `nominal` (advanced by hop * tempo), shifted by up to +-kSearch frames to the offset
// that best continues the previous window, and overlap-adds it. At tempo 1 the best offset is 0 and
// the input passes through unchanged; below 1 the same audio is spread over more time, pitch kept.
struct Spu2FrameRing::Stretch
{
    static constexpr size_t kWindow = 1024u;
    static constexpr size_t kHop = kWindow / 2u;
    static constexpr size_t kSearch = 256u;

    unsigned int sampleRate = 48000u;
    bool active = false;
    std::vector<float> window = std::vector<float>(kWindow);
    std::vector<float> in;       // interleaved stereo input not yet consumed
    double nominal = 0.0;        // frame index in `in` of the next nominal window start
    size_t prev = 0u;            // start of the previous chosen window
    bool havePrev = false;
    std::vector<float> tail = std::vector<float>(kHop * 2u, 0.0f);
    std::vector<float> out;      // produced, not yet delivered
    size_t outPos = 0u;
    bool starving = true;

    // Producer-rate estimate, frames per wall second.
    std::chrono::steady_clock::time_point rateStamp{};
    uint64_t ratePushed = 0u;
    double rate = 0.0;

    Stretch()
    {
        for (size_t i = 0; i < kWindow; ++i)
            window[i] = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * 3.14159265358979323846 * static_cast<double>(i) / kWindow));
    }

    size_t inFrames() const { return in.size() / 2u; }
    size_t pending() const
    {
        const double rest = static_cast<double>(inFrames()) - nominal;
        return rest > 0.0 ? static_cast<size_t>(rest) : 0u;
    }

    void reset()
    {
        in.clear();
        out.clear();
        outPos = 0u;
        nominal = 0.0;
        prev = 0u;
        havePrev = false;
        std::fill(tail.begin(), tail.end(), 0.0f);
        starving = true;
    }

    bool step(double tempo)
    {
        const size_t frames = inFrames();
        const size_t base = static_cast<size_t>(nominal);
        if (base + kSearch + kWindow > frames)
            return false;
        size_t chosen = base;
        if (havePrev && prev + 2u * kHop <= frames)
        {
            // Reference: the input that naturally follows the previous window's first half.
            const float *ref = &in[(prev + kHop) * 2u];
            double best = -1.0e300;
            const size_t lo = base >= kSearch ? base - kSearch : 0u;
            for (size_t c = lo; c <= base + kSearch; c += 2u)
            {
                const float *cand = &in[c * 2u];
                double dot = 0.0, energy = 1.0e-9;
                for (size_t i = 0; i < kHop; i += 2u)
                {
                    const float a = ref[i * 2u] + ref[i * 2u + 1u];
                    const float b = cand[i * 2u] + cand[i * 2u + 1u];
                    dot += static_cast<double>(a) * b;
                    energy += static_cast<double>(b) * b;
                }
                const double score = dot / std::sqrt(energy);
                if (score > best)
                {
                    best = score;
                    chosen = c;
                }
            }
        }
        const float *seg = &in[chosen * 2u];
        const size_t start = out.size();
        out.resize(start + kHop * 2u);
        for (size_t i = 0; i < kHop; ++i)
        {
            for (size_t ch = 0; ch < 2u; ++ch)
            {
                out[start + i * 2u + ch] = tail[i * 2u + ch] + seg[i * 2u + ch] * window[i];
                tail[i * 2u + ch] = seg[(kHop + i) * 2u + ch] * window[kHop + i];
            }
        }
        prev = chosen;
        havePrev = true;
        nominal += static_cast<double>(kHop) * tempo;

        // Drop input no later window can use.
        const size_t keepFrom = std::min(prev, static_cast<size_t>(nominal) >= kSearch ? static_cast<size_t>(nominal) - kSearch : 0u);
        if (keepFrom >= 8192u)
        {
            in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(keepFrom * 2u));
            prev -= keepFrom;
            nominal -= static_cast<double>(keepFrom);
        }
        return true;
    }
};

Spu2FrameRing::~Spu2FrameRing() = default;

void Spu2FrameRing::enableTimeStretch(unsigned int sampleRate)
{
    if (std::getenv("PS2X_AUDIO_NO_STRETCH") != nullptr)
        return;
    m_stretch = std::make_unique<Stretch>();
    m_stretch->sampleRate = sampleRate;
    m_stretch->rate = static_cast<double>(sampleRate);
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    if (!m_stretch)
        return popPlain(out, frames);

    Stretch &st = *m_stretch;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t pushed = m_pushedTotal.load(std::memory_order_relaxed);
    if (st.rateStamp.time_since_epoch().count() == 0)
    {
        st.rateStamp = now;
        st.ratePushed = pushed;
    }
    const double dt = std::chrono::duration<double>(now - st.rateStamp).count();
    if (dt >= 0.25)
    {
        const double measured = static_cast<double>(pushed - st.ratePushed) / dt;
        st.rate += (measured - st.rate) * 0.5;
        st.rateStamp = now;
        st.ratePushed = pushed;
    }

    const double full = static_cast<double>(st.sampleRate);
    const size_t ringQueued = (m_writeIndex.load(std::memory_order_acquire) + m_capacity -
                               m_readIndex.load(std::memory_order_relaxed)) % m_capacity;
    // Engage early: once the producer is clearly slow, or the plain queue is already half drained while
    // it is a little slow. The plain path only slows playback by 5%, so waiting for a deep, smoothed
    // rate drop let the 100 ms queue run dry (an underrun at the start of every slow stretch).
    if (!st.active && (st.rate < 0.92 * full || (st.rate < 0.97 * full && !m_starving && m_targetLatency != 0u &&
                                                  ringQueued < m_targetLatency / 2u)))
    {
        st.reset();
        st.active = true;
        // Start from what the plain path had queued instead of refilling a prebuffer from silence.
        st.starving = false;
    }
    else if (st.active && st.rate > 0.97 * full && st.outPos >= st.out.size())
    {
        // Back at full speed: return to the plain path. The stretcher's unplayed input is still in the
        // ring just behind the read index (the producer writes ahead of the write index and only reaches
        // those frames after filling the rest of the ring), so step the read index back over it instead
        // of dropping it. A margin keeps clear of a push in progress.
        constexpr size_t kPushMargin = 2400u;
        size_t keep = st.pending();
        const size_t room = m_capacity > ringQueued + 1u + kPushMargin ? m_capacity - ringQueued - 1u - kPushMargin : 0u;
        keep = std::min(keep, room);
        if (keep != 0u)
        {
            const size_t read = m_readIndex.load(std::memory_order_relaxed);
            m_readIndex.store((read + m_capacity - keep) % m_capacity, std::memory_order_release);
            m_starving = false;
            m_phase = 0.0;
        }
        st.active = false;
        st.reset();
    }
    if (!st.active)
        return popPlain(out, frames);
    return popStretched(out, frames);
}

size_t Spu2FrameRing::popStretched(int16_t *out, size_t frames)
{
    Stretch &st = *m_stretch;

    // Move everything queued in the ring into the stretcher.
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t queued = (write + m_capacity - read) % m_capacity;
    const size_t base = st.in.size();
    st.in.resize(base + queued * 2u);
    for (size_t i = 0; i < queued; ++i)
    {
        const size_t index = (read + i) % m_capacity;
        st.in[base + i * 2u] = static_cast<float>(m_samples[index * 2u]);
        st.in[base + i * 2u + 1u] = static_cast<float>(m_samples[index * 2u + 1u]);
    }
    m_readIndex.store((read + queued) % m_capacity, std::memory_order_release);

    // Never fall further behind the game than the latency budget.
    if (m_maxLatency != 0u && st.pending() > m_maxLatency)
    {
        const size_t skip = st.pending() - m_maxLatency;
        m_latencyDroppedFrames.fetch_add(skip, std::memory_order_relaxed);
        st.nominal += static_cast<double>(skip);
        st.havePrev = false;
    }

    // After running dry, wait for a prebuffer plus one search window before resuming.
    const size_t need = m_prebuffer + Stretch::kWindow + Stretch::kSearch;
    if (st.starving && st.pending() < need && st.outPos >= st.out.size())
    {
        std::memset(out, 0, frames * 2u * sizeof(int16_t));
        return 0u;
    }
    st.starving = false;

    // Tempo follows the producer, nudged toward the target queue so latency stays bounded.
    const double full = static_cast<double>(st.sampleRate);
    double dev = 0.0;
    if (m_targetLatency != 0u)
        dev = std::clamp((static_cast<double>(st.pending()) - static_cast<double>(m_targetLatency)) /
                             static_cast<double>(m_targetLatency), -1.0, 1.0);
    const double tempo = std::clamp(st.rate / full * (1.0 + 0.5 * dev), 0.1, 1.05);

    while ((st.out.size() - st.outPos) / 2u < frames)
    {
        if (!st.step(tempo))
            break;
    }

    const size_t ready = (st.out.size() - st.outPos) / 2u;
    const size_t produced = std::min(ready, frames);
    for (size_t i = 0; i < produced * 2u; ++i)
    {
        const float v = std::clamp(st.out[st.outPos + i], -32768.0f, 32767.0f);
        out[i] = static_cast<int16_t>(std::lrint(v));
    }
    st.outPos += produced * 2u;
    if (st.outPos >= st.out.size())
    {
        st.out.clear();
        st.outPos = 0u;
    }
    else if (st.outPos >= 16384u)
    {
        st.out.erase(st.out.begin(), st.out.begin() + static_cast<std::ptrdiff_t>(st.outPos));
        st.outPos = 0u;
    }

    if (produced < frames)
    {
        std::memset(out + produced * 2u, 0, (frames - produced) * 2u * sizeof(int16_t));
        st.starving = true;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    return produced;
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    // 250 ms of headroom, 40 ms to (re)start, playback rate held around 100 ms of queue, and never more
    // than 200 ms behind the game. A 5% rate swing covers the few percent the IOP's emulated 48 kHz
    // drifts from the device (fast at the title, slow when the EE misses vblanks) without cutting audio.
    constexpr size_t kRingFrames = kSpu2SampleRate / 4u;
    constexpr size_t kPrebufferFrames = kSpu2SampleRate / 25u;
    constexpr size_t kTargetLatencyFrames = kSpu2SampleRate / 10u;
    constexpr size_t kMaxLatencyFrames = kSpu2SampleRate / 5u;

    // raylib audio callbacks carry no user pointer.
    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};

#if !defined(PLATFORM_VITA)
    // PS2X_AUDIO_HOST_CAPTURE=<file.pcm> records the post-ring, pre-device mix exactly as the
    // callback produced it (raw s16 stereo 48 kHz). Comparing it with PS2X_AUDIO_CAPTURE shows
    // whether the ring's resampling is audible. Raw PCM avoids per-callback header rewrites.
    class HostPcmCapture
    {
    public:
        HostPcmCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_HOST_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (m_file)
                std::fprintf(stderr, "[audio] host capture -> %s\n", path);
            else
                std::fprintf(stderr, "[audio] PS2X_AUDIO_HOST_CAPTURE: cannot open '%s'\n", path);
        }

        ~HostPcmCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (m_file && frames != 0u)
                std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
        }

    private:
        std::FILE *m_file = nullptr;
    };

    void fillHostAudio(void *buffer, unsigned int frames)
    {
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring)
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        ring->pop(static_cast<int16_t *>(buffer), frames);
        static mokvol::Fader volume;
        volume.apply(static_cast<int16_t *>(buffer), frames, mokvol::g_wanted.load(std::memory_order_relaxed));
        static HostPcmCapture capture;
        capture.append(static_cast<const int16_t *>(buffer), frames);
    }
#endif
}

namespace
{
    std::atomic<uint64_t> g_pushedFrames{0};
}

uint64_t spu2AudioPushedFrames()
{
    return g_pushedFrames.load(std::memory_order_relaxed);
}

uint64_t spu2AudioUnderruns()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->underruns() : 0u;
}

uint64_t spu2AudioLatencyDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->latencyDroppedFrames() : 0u;
}

uint64_t spu2AudioPushDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->pushDroppedFrames() : 0u;
}

struct Spu2AudioOutput::Impl
{
    Spu2FrameRing ring{kRingFrames, kPrebufferFrames, kMaxLatencyFrames, kTargetLatencyFrames};
    bool started = false;
    bool unavailable = false;
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        // The device is opened with the window; until then audio is dropped, like on a muted TV.
        if (!IsAudioDeviceReady())
            return;
        stream = LoadAudioStream(kSpu2SampleRate, 16u, 2u);
        if (!IsAudioStreamValid(stream))
        {
            unavailable = true;
            return;
        }
        ring.enableTimeStretch(kSpu2SampleRate);
        g_activeRing.store(&ring, std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())
{
}

Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    // PS2X_AUDIO_CAPTURE=<file.wav> records the SPU2 mix as the runtime produces it, independent
    // of the host device, so audio regressions can be compared offline.
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }

        ~Spu2WavCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u)
                return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            // Keep the header valid so a killed process still leaves a playable file.
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }

    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u);
            p[3] = static_cast<uint8_t>(v >> 24u);
        }

        void writeHeader()
        {
            uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                             16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                             'd', 'a', 't', 'a', 0, 0, 0, 0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }

        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (m_impl->started)
    {
        g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
        m_impl->ring.push(samples, frames);
    }
}
