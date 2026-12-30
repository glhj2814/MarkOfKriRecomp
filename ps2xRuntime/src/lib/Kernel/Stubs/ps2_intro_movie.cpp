// Boot-pipeline intro movie: plays the disc's studio logo + intro cinematic
// (MOVIES\STUDIO.PSS, MOVIES2\INTRO.PSS) before the guest reaches the menu.
//
// The guest executable statically links Sony's libmpeg and drives the IPU
// hardware directly, which the recompiled runtime does not emulate. So instead
// of waiting for the guest movie path, the runtime decodes the same PSS data
// with the FFmpeg already linked into ps2_runtime and presents it on the host
// window, then hands control to the guest boot.
//
// The PSS bytes are read from the mounted CD image via ps2_stubs::readCdFile.

#include "CD.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(PS2X_HAS_FFMPEG)
#define PS2X_HAS_FFMPEG 1
#endif

#if PS2X_HAS_FFMPEG && !defined(PLATFORM_VITA)

#include <raylib.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace
{
    constexpr int kAudioSampleRate = 48000;
    constexpr int kAudioChannels = 2;
    constexpr double kLeadingSilenceSeconds = 0.5;

    // Small lock-protected stereo ring feeding the raylib audio stream.
    class AudioRing
    {
    public:
        explicit AudioRing(size_t capacityFrames)
            : m_samples(static_cast<size_t>(capacityFrames) * static_cast<size_t>(kAudioChannels))
        {
        }

        size_t freeFrames() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return capacityFramesLocked() - availableFramesLocked();
        }

        size_t availableFrames() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return availableFramesLocked();
        }

        void push(const int16_t *interleaved, size_t frames)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const size_t capacity = capacityFramesLocked();
            for (size_t i = 0; i < frames; ++i)
            {
                if (availableFramesLocked() >= capacity)
                {
                    break; // drop oldest-newest on overflow
                }
                const size_t base = (m_writeFrame % capacity) * kAudioChannels;
                m_samples[base + 0u] = interleaved[i * kAudioChannels + 0u];
                m_samples[base + 1u] = interleaved[i * kAudioChannels + 1u];
                m_writeFrame = (m_writeFrame + 1u) % capacity;
                m_count += 1u;
            }
        }

        void pop(int16_t *out, size_t frames)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const size_t capacity = capacityFramesLocked();
            size_t produced = 0u;
            while (produced < frames && m_count > 0u)
            {
                const size_t base = (m_readFrame % capacity) * kAudioChannels;
                out[produced * kAudioChannels + 0u] = m_samples[base + 0u];
                out[produced * kAudioChannels + 1u] = m_samples[base + 1u];
                m_readFrame = (m_readFrame + 1u) % capacity;
                m_count -= 1u;
                produced += 1u;
            }
            if (produced < frames)
            {
                std::memset(out + produced * kAudioChannels, 0,
                            (frames - produced) * kAudioChannels * sizeof(int16_t));
            }
        }

        void clear()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_readFrame = 0u;
            m_writeFrame = 0u;
            m_count = 0u;
        }

    private:
        size_t capacityFramesLocked() const { return m_samples.size() / kAudioChannels; }
        size_t availableFramesLocked() const { return m_count; }

        mutable std::mutex m_mutex;
        std::vector<int16_t> m_samples;
        size_t m_readFrame = 0u;
        size_t m_writeFrame = 0u;
        size_t m_count = 0u;
    };

    AudioRing *g_activeRing = nullptr;
    std::atomic<uint64_t> g_audioCallbackFrames{0};
    std::mutex g_captureMutex;
    std::vector<int16_t> g_capture;
    bool g_captureEnabled = false;
    AudioStream g_introStream{};
    bool g_introStreamReady = false;

    // Direct PCM pull: the audio callback reads straight from the active movie's
    // sample buffer at the device's own rate, so playback never depends on the
    // video present loop keeping a ring buffer topped up (which caused stalls).
    std::vector<int16_t> g_pcmStorage;
    std::atomic<const int16_t *> g_pcmData{nullptr};
    std::atomic<size_t> g_pcmFrames{0};
    std::atomic<size_t> g_pcmReadFrame{0};
    std::atomic<bool> g_pcmActive{false};

    void audioCallback(void *buffer, unsigned int frames)
    {
        g_audioCallbackFrames.fetch_add(frames, std::memory_order_relaxed);
        int16_t *out = static_cast<int16_t *>(buffer);
        if (g_pcmActive.load(std::memory_order_acquire))
        {
            const int16_t *data = g_pcmData.load(std::memory_order_acquire);
            const size_t total = g_pcmFrames.load(std::memory_order_relaxed);
            const size_t start = g_pcmReadFrame.fetch_add(frames, std::memory_order_relaxed);
            for (unsigned int f = 0u; f < frames; ++f)
            {
                const size_t fr = start + f;
                if (data != nullptr && fr < total)
                {
                    out[f * kAudioChannels + 0u] = data[fr * kAudioChannels + 0u];
                    out[f * kAudioChannels + 1u] = data[fr * kAudioChannels + 1u];
                }
                else
                {
                    out[f * kAudioChannels + 0u] = 0;
                    out[f * kAudioChannels + 1u] = 0;
                }
            }
            if (g_captureEnabled)
            {
                std::lock_guard<std::mutex> lock(g_captureMutex);
                const size_t maxSamples = static_cast<size_t>(kAudioSampleRate) * kAudioChannels * 30u;
                size_t n = static_cast<size_t>(frames) * kAudioChannels;
                if (g_capture.size() + n > maxSamples)
                {
                    n = maxSamples - g_capture.size();
                }
                if (n > 0u)
                {
                    g_capture.insert(g_capture.end(), out, out + n);
                }
            }
            return;
        }
        if (g_activeRing == nullptr)
        {
            std::memset(out, 0, static_cast<size_t>(frames) * kAudioChannels * sizeof(int16_t));
            return;
        }
        g_activeRing->pop(out, frames);
        if (g_captureEnabled)
        {
            std::lock_guard<std::mutex> lock(g_captureMutex);
            const size_t maxSamples = static_cast<size_t>(kAudioSampleRate) * kAudioChannels * 30u;
            size_t n = static_cast<size_t>(frames) * kAudioChannels;
            if (g_capture.size() + n > maxSamples)
            {
                n = maxSamples - g_capture.size();
            }
            if (n > 0u)
            {
                g_capture.insert(g_capture.end(), out, out + n);
            }
        }
    }

    void writeCaptureWav(const char *path)
    {
        std::lock_guard<std::mutex> lock(g_captureMutex);
        FILE *file = std::fopen(path, "wb");
        if (file == nullptr)
        {
            return;
        }
        const uint32_t dataBytes = static_cast<uint32_t>(g_capture.size() * sizeof(int16_t));
        const uint16_t channels = static_cast<uint16_t>(kAudioChannels);
        const uint32_t rate = static_cast<uint32_t>(kAudioSampleRate);
        uint8_t hdr[44] = {};
        std::memcpy(hdr, "RIFF", 4);
        uint32_t riff = 36u + dataBytes;
        std::memcpy(hdr + 4, &riff, 4);
        std::memcpy(hdr + 8, "WAVE", 4);
        std::memcpy(hdr + 12, "fmt ", 4);
        uint32_t fmtLen = 16u;
        std::memcpy(hdr + 16, &fmtLen, 4);
        uint16_t pcm = 1u;
        std::memcpy(hdr + 20, &pcm, 2);
        std::memcpy(hdr + 22, &channels, 2);
        std::memcpy(hdr + 24, &rate, 4);
        uint32_t byteRate = rate * channels * 2u;
        std::memcpy(hdr + 28, &byteRate, 4);
        uint16_t blockAlign = static_cast<uint16_t>(channels * 2u);
        std::memcpy(hdr + 32, &blockAlign, 2);
        uint16_t bits = 16u;
        std::memcpy(hdr + 34, &bits, 2);
        std::memcpy(hdr + 36, "data", 4);
        std::memcpy(hdr + 40, &dataBytes, 4);
        std::fwrite(hdr, 1, 44, file);
        std::fwrite(g_capture.data(), sizeof(int16_t), g_capture.size(), file);
        std::fclose(file);
        std::cout << "[intro] audio capture wrote " << path << " (" << dataBytes << " bytes)" << std::endl;
    }

    struct PssAudio
    {
        std::vector<int16_t> samples;
        int sampleRate = 0;
        int channels = 0;
    };

    // Extracts the soundtrack from a PS2 PSS (MPEG-PS) stream. Audio lives in
    // private_stream_1 (0xBD) PES packets: a 13-byte PES header, then a
    // constant 4-byte Sony sub-header (ff a0 00 00), then elementary data. The
    // concatenated elementary stream is "SShd" (header: sample rate, channels)
    // followed by "SSbd" + u32 size + raw little-endian int16 PCM. FFmpeg's
    // mpegps demuxer does not expose this stream, so we do it ourselves.
    PssAudio extractPssPcm(const std::vector<uint8_t> &bytes)
    {
        PssAudio out;
        const uint8_t *d = bytes.data();
        const size_t n = bytes.size();
        std::vector<uint8_t> elementary;

        size_t i = 0u;
        while (i + 6u <= n)
        {
            if (!(d[i] == 0x00 && d[i + 1u] == 0x00 && d[i + 2u] == 0x01))
            {
                ++i;
                continue;
            }
            const uint8_t sid = d[i + 3u];
            if (sid == 0xBA)
            {
                if (i + 14u > n)
                {
                    break;
                }
                const size_t stuffing = d[i + 13u] & 0x07u;
                i += 14u + stuffing;
                continue;
            }
            const uint16_t pesLen = static_cast<uint16_t>((d[i + 4u] << 8) | d[i + 5u]);
            const size_t pesEnd = i + 6u + pesLen;
            if (sid == 0xBD && pesLen >= 17u && pesEnd <= n)
            {
                const size_t headerLen = 3u + d[i + 8u];
                const size_t audioStart = i + 6u + headerLen + 4u;
                if (audioStart <= pesEnd)
                {
                    elementary.insert(elementary.end(), d + audioStart, d + pesEnd);
                }
            }
            i = pesEnd;
        }

        if (elementary.size() < 40u)
        {
            return out;
        }
        const uint8_t *e = elementary.data();
        const size_t en = elementary.size();
        if (!(e[0] == 'S' && e[1] == 'S' && e[2] == 'h' && e[3] == 'd'))
        {
            return out;
        }
        out.sampleRate = static_cast<int>(e[12] | (e[13] << 8) | (e[14] << 16) | (e[15] << 24));
        out.channels = static_cast<int>(e[16] | (e[17] << 8) | (e[18] << 16) | (e[19] << 24));

        size_t body = 32u;
        bool found = false;
        for (; body + 8u <= en; ++body)
        {
            if (e[body] == 'S' && e[body + 1u] == 'S' && e[body + 2u] == 'b' && e[body + 3u] == 'd')
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            return out;
        }
        const uint32_t declared = static_cast<uint32_t>(
            e[body + 4u] | (e[body + 5u] << 8) | (e[body + 6u] << 16) | (e[body + 7u] << 24));
        const size_t pcmStart = body + 8u;
        size_t pcmBytes = en - pcmStart;
        if (declared < pcmBytes)
        {
            pcmBytes = declared;
        }
        pcmBytes &= ~static_cast<size_t>(1u);
        if (pcmBytes == 0u)
        {
            return out;
        }
        // The PCM is NOT sample-interleaved. It uses the SPU2 streaming layout:
        // per-channel blocks of `interleave` bytes (e.g. 512 bytes = 256
        // samples), alternating channels. De-interleave into L,R,L,R frames.
        const int channels = out.channels > 0 ? out.channels : 1;
        size_t interleave = 0u;
        if (en >= 24u)
        {
            interleave = static_cast<size_t>(
                e[20] | (e[21] << 8) | (e[22] << 16) | (e[23] << 24));
        }
        if (interleave < 2u || (interleave & 1u) != 0u)
        {
            interleave = 512u;
        }

        const uint8_t *pcm = e + pcmStart;
        const size_t perBlockSamples = interleave / 2u;
        const size_t totalBlocks = pcmBytes / interleave;
        if (totalBlocks == 0u)
        {
            return out;
        }
        const size_t frames =
            (totalBlocks / static_cast<size_t>(channels)) * perBlockSamples;
        if (frames == 0u)
        {
            return out;
        }
        out.samples.assign(frames * static_cast<size_t>(channels), 0);
        for (size_t block = 0u; block < totalBlocks; ++block)
        {
            const size_t ch = block % static_cast<size_t>(channels);
            const size_t blockFrame =
                (block / static_cast<size_t>(channels)) * perBlockSamples;
            const uint8_t *src = pcm + block * interleave;
            for (size_t s = 0u; s < perBlockSamples; ++s)
            {
                const size_t frame = blockFrame + s;
                if (frame >= frames)
                {
                    break;
                }
                const int16_t v = static_cast<int16_t>(
                    static_cast<uint16_t>(src[s * 2u] | (src[s * 2u + 1u] << 8)));
                out.samples[frame * static_cast<size_t>(channels) + ch] = v;
            }
        }
        return out;
    }

    struct MemoryReader
    {
        const uint8_t *data = nullptr;
        int64_t size = 0;
        int64_t position = 0;
    };

    int readPacket(void *opaque, uint8_t *buffer, int bufferSize)
    {
        auto *reader = static_cast<MemoryReader *>(opaque);
        if (reader->position >= reader->size)
        {
            return AVERROR_EOF;
        }
        const int64_t remaining = reader->size - reader->position;
        const int count = static_cast<int>(std::min<int64_t>(remaining, bufferSize));
        std::memcpy(buffer, reader->data + reader->position, static_cast<size_t>(count));
        reader->position += count;
        return count;
    }

    bool playSingleMovie(const std::vector<uint8_t> &bytes, const char *label)
    {
        if (bytes.empty())
        {
            return false;
        }

        PssAudio pss = extractPssPcm(bytes);
        const bool usingPcm = !pss.samples.empty() &&
                              pss.sampleRate == kAudioSampleRate &&
                              pss.channels == kAudioChannels;

        if (usingPcm)
        {
            const char *gainEnv = std::getenv("PS2X_INTRO_GAIN");
            double gain = 1.0;
            if (gainEnv != nullptr && *gainEnv != '\0')
            {
                gain = std::atof(gainEnv);
            }
            else if (label != nullptr && std::strstr(label, "INTRO") != nullptr)
            {
                // The in-game cinematic track is intrinsically ~10 dB quieter
                // than the studio logo; lift it so it is clearly audible, using
                // tanh saturation below to stay smooth (no hard clipping).
                gain = 2.0;
            }
            if (gain != 1.0 && gain > 0.0)
            {
                for (int16_t &s : pss.samples)
                {
                    const double x = (static_cast<double>(s) / 32768.0) * gain;
                    const double y = std::tanh(x);
                    int iv = static_cast<int>(y * 32767.0 + (y >= 0.0 ? 0.5 : -0.5));
                    if (iv > 32767) iv = 32767;
                    else if (iv < -32768) iv = -32768;
                    s = static_cast<int16_t>(iv);
                }
                std::cout << "[intro] applied gain x" << gain << " to PCM" << std::endl;
            }
        }

        MemoryReader reader;
        reader.data = bytes.data();
        reader.size = static_cast<int64_t>(bytes.size());

        AVFormatContext *format = avformat_alloc_context();
        if (format == nullptr)
        {
            return false;
        }
        unsigned char *avioBuffer = static_cast<unsigned char *>(av_malloc(64 * 1024));
        AVIOContext *avio = avio_alloc_context(avioBuffer, 64 * 1024, 0, &reader,
                                               &readPacket, nullptr, nullptr);
        if (avio == nullptr)
        {
            avformat_free_context(format);
            av_free(avioBuffer);
            return false;
        }
        format->pb = avio;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;

        bool ok = false;
        AVCodecContext *videoCtx = nullptr;
        AVCodecContext *audioCtx = nullptr;
        SwsContext *sws = nullptr;
        SwrContext *swr = nullptr;
        AVPacket *packet = nullptr;
        AVFrame *frame = nullptr;
        Texture2D texture{};
        AudioStream stream{};
        Sound pcmSound{};
        bool textureReady = false;
        bool audioReady = false;
        bool pcmSoundReady = false;
        uint8_t *rgba = nullptr;
        int rgbaWidth = 0;
        int rgbaHeight = 0;
        int64_t firstVideoPts = AV_NOPTS_VALUE;
        AVRational videoTimeBase{1, 30};
        size_t pushedAudioFrames = 0u;
        size_t pcmCursor = 0u;
        int audioIndex = -1;

        do
        {
            if (avformat_open_input(&format, nullptr, nullptr, nullptr) < 0)
            {
                break;
            }
            if (avformat_find_stream_info(format, nullptr) < 0)
            {
                break;
            }

            const int videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (videoIndex < 0)
            {
                break;
            }
            AVStream *videoStream = format->streams[videoIndex];
            videoTimeBase = videoStream->time_base;

            const AVCodec *videoCodec = avcodec_find_decoder(videoStream->codecpar->codec_id);
            if (videoCodec == nullptr)
            {
                break;
            }
            videoCtx = avcodec_alloc_context3(videoCodec);
            if (videoCtx == nullptr ||
                avcodec_parameters_to_context(videoCtx, videoStream->codecpar) < 0 ||
                avcodec_open2(videoCtx, videoCodec, nullptr) < 0)
            {
                break;
            }

            if (usingPcm)
            {
                std::cout << "[intro] audio: PSS PCM " << pss.sampleRate << " Hz "
                          << pss.channels << "ch (" << pss.samples.size() << " samples, "
                          << (static_cast<double>(pss.samples.size()) /
                              (static_cast<double>(pss.channels) * pss.sampleRate))
                          << " s)" << std::endl;
                if (IsAudioDeviceReady())
                {
                    // Play the whole track as a Sound: raylib's internal mixer
                    // streams it reliably, avoiding a hand-rolled AudioStream
                    // callback (which glitched under load).
                    Wave wav{};
                    wav.frameCount = static_cast<unsigned int>(
                        pss.samples.size() / static_cast<size_t>(kAudioChannels));
                    wav.sampleRate = static_cast<unsigned int>(kAudioSampleRate);
                    wav.sampleSize = 16u;
                    wav.channels = static_cast<unsigned int>(kAudioChannels);
                    wav.data = pss.samples.data();
                    pcmSound = LoadSoundFromWave(wav);
                    pcmSoundReady = IsSoundValid(pcmSound);
                    audioReady = pcmSoundReady;
                    if (!pcmSoundReady)
                    {
                        std::cout << "[intro] could not create Sound for PCM"
                                  << std::endl;
                    }
                }
            }
            else
            {
                audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
                if (audioIndex >= 0)
                {
                    AVStream *audioStream = format->streams[audioIndex];
                    const AVCodec *audioCodec = avcodec_find_decoder(audioStream->codecpar->codec_id);
                    if (audioCodec != nullptr)
                    {
                        audioCtx = avcodec_alloc_context3(audioCodec);
                        if (audioCtx != nullptr &&
                            avcodec_parameters_to_context(audioCtx, audioStream->codecpar) >= 0 &&
                            avcodec_open2(audioCtx, audioCodec, nullptr) >= 0)
                        {
                            // Configure resampling to 48 kHz stereo S16.
                            AVChannelLayout outLayout;
                            av_channel_layout_default(&outLayout, kAudioChannels);
                            AVChannelLayout inLayout;
                            if (audioCtx->ch_layout.nb_channels > 0)
                            {
                                av_channel_layout_copy(&inLayout, &audioCtx->ch_layout);
                            }
                            else
                            {
                                av_channel_layout_default(&inLayout, 2);
                            }
                            if (swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_S16, kAudioSampleRate,
                                                    &inLayout, audioCtx->sample_fmt, audioCtx->sample_rate,
                                                    0, nullptr) == 0 &&
                                swr_init(swr) == 0)
                            {
                                audioReady = true;
                            }
                            av_channel_layout_uninit(&inLayout);
                        }
                    }
                }

                if (audioReady && IsAudioDeviceReady())
                {
                    stream = LoadAudioStream(kAudioSampleRate, 16u, static_cast<unsigned int>(kAudioChannels));
                    if (IsAudioStreamValid(stream))
                    {
                        SetAudioStreamCallback(stream, &audioCallback);
                        PlayAudioStream(stream);
                    }
                    else
                    {
                        audioReady = false;
                    }
                }
                else
                {
                    audioReady = false;
                }
            }

            packet = av_packet_alloc();
            frame = av_frame_alloc();
            if (packet == nullptr || frame == nullptr)
            {
                break;
            }

            const double startTime = GetTime() + kLeadingSilenceSeconds;
            double lastPresented = 0.0;
            bool stop = false;
            bool audioPumpLogged = false;
            const bool audioDebug = std::getenv("PS2X_INTRO_AUDIO_DEBUG") != nullptr;
            int audioDebugFrames = 0;

            auto presentFrame = [&]() -> bool
            {
                if (frame->width <= 0 || frame->height <= 0)
                {
                    return true;
                }
                if (sws == nullptr || rgbaWidth != frame->width || rgbaHeight != frame->height)
                {
                    if (sws != nullptr)
                    {
                        sws_freeContext(sws);
                    }
                    sws = sws_getContext(frame->width, frame->height,
                                         static_cast<AVPixelFormat>(frame->format),
                                         frame->width, frame->height, AV_PIX_FMT_RGBA,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
                    rgbaWidth = frame->width;
                    rgbaHeight = frame->height;
                    if (rgba != nullptr)
                    {
                        av_free(rgba);
                        rgba = nullptr;
                    }
                    rgba = static_cast<uint8_t *>(av_malloc(
                        static_cast<size_t>(av_image_get_buffer_size(AV_PIX_FMT_RGBA, rgbaWidth, rgbaHeight, 1))));
                    if (sws == nullptr || rgba == nullptr)
                    {
                        return false;
                    }
                    if (textureReady)
                    {
                        UnloadTexture(texture);
                        textureReady = false;
                    }
                }

                uint8_t *dstData[4] = {rgba, nullptr, nullptr, nullptr};
                int dstLines[4] = {rgbaWidth * 4, 0, 0, 0};
                sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dstData, dstLines);

                if (!textureReady)
                {
                    Image image{};
                    image.data = rgba;
                    image.width = rgbaWidth;
                    image.height = rgbaHeight;
                    image.mipmaps = 1;
                    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                    texture = LoadTextureFromImage(image);
                    textureReady = IsTextureValid(texture);
                    if (!textureReady)
                    {
                        return false;
                    }
                }
                else
                {
                    UpdateTexture(texture, rgba);
                }

                // Pace to presentation time.
                double targetTime = lastPresented;
                const int64_t pts = frame->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE && videoTimeBase.num > 0)
                {
                    if (firstVideoPts == AV_NOPTS_VALUE)
                    {
                        firstVideoPts = pts;
                    }
                    targetTime = static_cast<double>(pts - firstVideoPts) *
                                 static_cast<double>(videoTimeBase.num) /
                                 static_cast<double>(videoTimeBase.den);
                }
                else
                {
                    targetTime = lastPresented + (1.0 / 30.0);
                }
                double now = GetTime() - startTime;
                if (targetTime > now)
                {
                    std::this_thread::sleep_for(
                        std::chrono::duration<double>(targetTime - now));
                }
                lastPresented = targetTime;

                // Feed the PSS PCM soundtrack in step with wall-clock playback
                // (small lead so the ring does not underrun).
                if (!usingPcm && audioReady && g_activeRing != nullptr)
                {
                    const double audioElapsed = GetTime() - startTime + 0.12;
                    if (audioElapsed > 0.0)
                    {
                        const size_t totalSamples = pss.samples.size();
                        size_t wanted = static_cast<size_t>(
                                            audioElapsed * static_cast<double>(kAudioSampleRate)) *
                                        static_cast<size_t>(kAudioChannels);
                        if (wanted > totalSamples)
                        {
                            wanted = totalSamples;
                        }
                        while (pcmCursor < wanted)
                        {
                            const size_t framesLeft =
                                (wanted - pcmCursor) / static_cast<size_t>(kAudioChannels);
                            const size_t freeFrames = g_activeRing->freeFrames();
                            const size_t frames = std::min(framesLeft, freeFrames);
                            if (frames == 0u)
                            {
                                break;
                            }
                            g_activeRing->push(pss.samples.data() + pcmCursor, frames);
                            pcmCursor += frames * static_cast<size_t>(kAudioChannels);
                        }
                        if (!audioPumpLogged && pcmCursor > 0u)
                        {
                            audioPumpLogged = true;
                            std::cout << "[intro] audio pump live (pushedSamples=" << pcmCursor
                                      << ", cbFrames="
                                      << g_audioCallbackFrames.load(std::memory_order_relaxed)
                                      << ")" << std::endl;
                        }
                    }
                }

                if (audioDebug && (++audioDebugFrames % 60) == 0 && g_activeRing != nullptr)
                {
                    std::cout << "[intro] audio status t=" << lastPresented
                              << " pcmCursor=" << pcmCursor
                              << " cbFrames=" << g_audioCallbackFrames.load(std::memory_order_relaxed)
                              << " ringAvail=" << g_activeRing->availableFrames() << std::endl;
                }

                {
                    static int captureFlush = 0;
                    const char *capPathNow = std::getenv("PS2X_INTRO_AUDIO_CAPTURE");
                    if (capPathNow != nullptr && *capPathNow != '\0' && g_captureEnabled &&
                        (++captureFlush % 90) == 0)
                    {
                        writeCaptureWav(capPathNow);
                    }
                }

                const int screenWidth = GetScreenWidth();
                const int screenHeight = GetScreenHeight();
                const float scale = std::min(
                    static_cast<float>(screenWidth) / static_cast<float>(rgbaWidth),
                    static_cast<float>(screenHeight) / static_cast<float>(rgbaHeight));
                const float drawWidth = static_cast<float>(rgbaWidth) * scale;
                const float drawHeight = static_cast<float>(rgbaHeight) * scale;
                const Rectangle src{0.0f, 0.0f, static_cast<float>(rgbaWidth), static_cast<float>(rgbaHeight)};
                const Rectangle dst{(static_cast<float>(screenWidth) - drawWidth) * 0.5f,
                                    (static_cast<float>(screenHeight) - drawHeight) * 0.5f,
                                    drawWidth, drawHeight};

                BeginDrawing();
                ClearBackground(BLACK);
                DrawTexturePro(texture, src, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                EndDrawing();

                if (WindowShouldClose() ||
                    IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_SPACE) ||
                    IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER) ||
                    IsKeyPressed(KEY_BACKSPACE) || IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                {
                    stop = true;
                }
                return true;
            };

            auto drainVideo = [&]() -> bool
            {
                for (;;)
                {
                    const int receive = avcodec_receive_frame(videoCtx, frame);
                    if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
                    {
                        return true;
                    }
                    if (receive < 0)
                    {
                        return false;
                    }
                    const bool presented = presentFrame();
                    av_frame_unref(frame);
                    if (!presented || stop)
                    {
                        return presented;
                    }
                }
            };

            auto drainAudio = [&]()
            {
                for (;;)
                {
                    const int receive = avcodec_receive_frame(audioCtx, frame);
                    if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
                    {
                        return;
                    }
                    if (receive < 0)
                    {
                        return;
                    }
                    if (audioReady && swr != nullptr && g_activeRing != nullptr)
                    {
                        const int outCapacity = static_cast<int>(
                            av_rescale_rnd(swr_get_delay(swr, audioCtx->sample_rate) + frame->nb_samples,
                                           kAudioSampleRate, audioCtx->sample_rate, AV_ROUND_UP));
                        std::vector<int16_t> out(static_cast<size_t>(outCapacity) * kAudioChannels);
                        uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(out.data())};
                        const uint8_t * const *inPlanes =
                            (const uint8_t * const *)frame->extended_data;
                        const int converted = swr_convert(swr, outPlanes, outCapacity,
                                                          inPlanes, frame->nb_samples);
                        if (converted > 0)
                        {
                            // Throttle so we don't run far ahead of playback.
                            for (;;)
                            {
                                if (g_activeRing->freeFrames() >= static_cast<size_t>(converted))
                                {
                                    break;
                                }
                                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                if (WindowShouldClose())
                                {
                                    break;
                                }
                            }
                            g_activeRing->push(out.data(), static_cast<size_t>(converted));
                            pushedAudioFrames += static_cast<size_t>(converted);
                        }
                    }
                    av_frame_unref(frame);
                }
            };

            if (usingPcm && pcmSoundReady)
            {
                PlaySound(pcmSound);
            }

            while (!stop)
            {
                const int read = av_read_frame(format, packet);
                if (read < 0)
                {
                    break;
                }
                if (packet->stream_index == videoIndex)
                {
                    if (avcodec_send_packet(videoCtx, packet) >= 0)
                    {
                        if (!drainVideo())
                        {
                            break;
                        }
                    }
                }
                else if (audioReady && audioCtx != nullptr && packet->stream_index == audioIndex)
                {
                    if (avcodec_send_packet(audioCtx, packet) >= 0)
                    {
                        drainAudio();
                    }
                }
                av_packet_unref(packet);
            }

            if (!stop)
            {
                // Flush decoders.
                avcodec_send_packet(videoCtx, nullptr);
                drainVideo();
                if (audioReady && audioCtx != nullptr)
                {
                    avcodec_send_packet(audioCtx, nullptr);
                    drainAudio();
                }
                // Let the remaining audio play out briefly.
                const double drainStart = GetTime();
                while (audioReady && !WindowShouldClose() &&
                       (GetTime() - drainStart) < 5.0 &&
                       ((usingPcm && pcmSoundReady && IsSoundPlaying(pcmSound)) ||
                        (!usingPcm && g_activeRing != nullptr &&
                         g_activeRing->availableFrames() > 0)))
                {
                    BeginDrawing();
                    ClearBackground(BLACK);
                    if (textureReady)
                    {
                        const int screenWidth = GetScreenWidth();
                        const int screenHeight = GetScreenHeight();
                        const float scale = std::min(
                            static_cast<float>(screenWidth) / static_cast<float>(rgbaWidth),
                            static_cast<float>(screenHeight) / static_cast<float>(rgbaHeight));
                        const Rectangle src{0.0f, 0.0f, static_cast<float>(rgbaWidth), static_cast<float>(rgbaHeight)};
                        const Rectangle dst{(static_cast<float>(screenWidth) - static_cast<float>(rgbaWidth) * scale) * 0.5f,
                                            (static_cast<float>(screenHeight) - static_cast<float>(rgbaHeight) * scale) * 0.5f,
                                            static_cast<float>(rgbaWidth) * scale, static_cast<float>(rgbaHeight) * scale};
                        DrawTexturePro(texture, src, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                    }
                    EndDrawing();
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
            }

            ok = true;
        } while (false);

        if (pcmSoundReady)
        {
            StopSound(pcmSound);
            UnloadSound(pcmSound);
            pcmSoundReady = false;
        }

        if (textureReady)
        {
            UnloadTexture(texture);
        }
        if (audioReady && !usingPcm)
        {
            StopAudioStream(stream);
            UnloadAudioStream(stream);
        }
        g_activeRing = nullptr;
        if (swr != nullptr)
        {
            swr_free(&swr);
        }
        if (sws != nullptr)
        {
            sws_freeContext(sws);
        }
        if (rgba != nullptr)
        {
            av_free(rgba);
        }
        if (frame != nullptr)
        {
            av_frame_free(&frame);
        }
        if (packet != nullptr)
        {
            av_packet_free(&packet);
        }
        if (videoCtx != nullptr)
        {
            avcodec_free_context(&videoCtx);
        }
        if (audioCtx != nullptr)
        {
            avcodec_free_context(&audioCtx);
        }
        if (format != nullptr)
        {
            avformat_close_input(&format);
        }
        if (avio != nullptr)
        {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
        std::cout << "[intro] " << label << " finished (pushedSamples=" << pcmCursor
                  << " audioCbFrames=" << g_audioCallbackFrames.load(std::memory_order_relaxed)
                  << " audioReady=" << (audioReady ? 1 : 0) << ")" << std::endl;
        return ok;
    }
} // namespace

bool PlayMarkOfKriBootIntroMovie()
{
    // The game plays its own movies (STUDIO cards in-engine, then INTRO.PSS via
    // MovieManager::play) once cdrom0: files resolve from the CD image, matching
    // PCSX2's order. The host-side pre-boot player is therefore opt-in only.
    if (std::getenv("PS2X_HOST_INTRO") == nullptr || std::getenv("PS2X_SKIP_INTRO") != nullptr)
    {
        std::cout << "[intro] host pre-boot player disabled (set PS2X_HOST_INTRO=1 to enable)" << std::endl;
        return true;
    }

    static const char *kCandidates[] = {
        "\\MOVIES\\STUDIO.PSS;1",
        "\\MOVIES2\\INTRO.PSS;1",
    };

    static AudioRing ring(static_cast<size_t>(kAudioSampleRate) * 2u);
    g_activeRing = &ring;
    ring.clear();

    const char *capturePath = std::getenv("PS2X_INTRO_AUDIO_CAPTURE");
    const bool captureRequested = (capturePath != nullptr && *capturePath != '\0');
    if (captureRequested)
    {
        std::lock_guard<std::mutex> lock(g_captureMutex);
        g_capture.clear();
        g_captureEnabled = true;
    }

    bool playedAny = false;
    for (const char *candidate : kCandidates)
    {
        std::vector<uint8_t> bytes;
        if (!ps2_stubs::readCdFile(candidate, bytes, 512u * 1024u * 1024u) || bytes.empty())
        {
            std::cout << "[intro] " << candidate << " not available, skipping" << std::endl;
            continue;
        }
        std::cout << "[intro] playing " << candidate << " (" << bytes.size() << " bytes)" << std::endl;
        g_activeRing = &ring;
        ring.clear();
        if (playSingleMovie(bytes, candidate))
        {
            playedAny = true;
        }
        if (captureRequested)
        {
            g_captureEnabled = false;
            writeCaptureWav(capturePath);
            {
                std::lock_guard<std::mutex> lock(g_captureMutex);
                g_capture.clear();
            }
            g_captureEnabled = true;
        }
        ring.clear();
    }

    g_captureEnabled = false;
    g_activeRing = nullptr;
    return playedAny;
}

#else

bool PlayMarkOfKriBootIntroMovie()
{
    return false;
}

#endif
