#pragma once
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
    #include "WindowsMediaDecoder.hpp"
#endif
#define MA_NO_DEVICE_IO
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define STB_VORBIS_HEADER_ONLY
#include "../vendor/miniaudio/miniaudio.h"
#include "../vendor/miniaudio/extras/stb_vorbis.c"
#undef STB_VORBIS_HEADER_ONLY
#include <array>
#ifdef OBS_JUKEBOX_QA
    #include <atomic>
    #include <chrono>
    #include <thread>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
    #include <memory>
#endif
// A colon before any separator is a URL scheme, bar a drive letter.
inline bool localSongPath(std::string const& path) {
    auto separator = [](char c) {
        return c == '/' || c == '\\';
    };
    if (path.size() >= 2 && separator(path[0]) && separator(path[1])) return false;
    auto colon = path.find(':');
    if (colon != std::string::npos) {
        auto slash = path.find_first_of("/\\");
        bool drive = colon == 1 &&
            ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'));
        if (colon < slash && !drive) return false;
    }
    return true;
}

// Gives an MP3 decoder opened without seek points miniaudio's own `wanted`-point table, and the
// length when the file doesn't state it (else 0), in one pass. False: reopen with miniaudio's.
bool indexMp3(ma_decoder& decoder, ma_uint32 wanted, ma_uint64& lengthFrames);
// 48 kHz frames of song time before an MP3's first decoded frame; 0 for other files.
ma_uint32 mp3LeadFrames(ma_decoder& decoder);
inline constexpr double maxSongSeconds = 31536000.0;

class Decoder {
    static constexpr ma_uint32 seekPointCount = 2048;
    ma_decoder decoder{};
    bool opened = false, seekValid = false;
    ma_uint64 lengthFrames = 0;
    ma_uint32 leadFrames = 0;
    ma_uint32 sampleRate = 48000;
    ma_uint64 silence = 0;
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
    std::unique_ptr<WindowsMediaDecoder> windowsDecoder;
#endif
    std::array<float, 16384> cache{};
    size_t readPos = 0;
    size_t count = 0;
    double phase = 0;
    bool unexpectedStarvation = false;
#ifdef OBS_JUKEBOX_QA
    bool testStarved = false;
    bool testFailedSeek = false;
#endif

public:
#ifdef OBS_JUKEBOX_QA
    inline static std::atomic<int> testOpenDelayMs{0};
    inline static std::atomic<int> testOpenHandles{0};
    inline static std::atomic<bool> testStarveOnNextSeek{false};
    inline static std::atomic<bool> testFailOnNextSeek{false};
    inline static std::atomic<bool> testStarveAllReads{false};
    inline static std::atomic<unsigned> testOpenCount{0};
    // QA: the next open treats indexMp3 as failed, as running out of memory would.
    inline static std::atomic<bool> testIndexFailsOnNextOpen{false};
    inline static std::atomic<unsigned> testIndexFallbacks{0};
    std::atomic<unsigned> testSeekCount{0};
#endif
    double position = 0;
    std::string error;

    ~Decoder() {
        close();
    }

    void close() {
#ifdef OBS_JUKEBOX_QA
        if (opened) --testOpenHandles;
#endif
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
        if (windowsDecoder) windowsDecoder.reset();
        else
#endif
            if (opened)
            ma_decoder_uninit(&decoder);
        lengthFrames = 0;
        opened = false;
        seekValid = false;
        readPos = 0;
        count = 0;
        phase = 0;
        position = 0;
        leadFrames = 0;
        sampleRate = 48000;
        silence = 0;
        unexpectedStarvation = false;
#ifdef OBS_JUKEBOX_QA
        testStarved = false;
        testFailedSeek = false;
#endif
    }

    bool open(std::string const& path) {
        close();
        error.clear();
#ifdef OBS_JUKEBOX_QA
        ++testOpenCount;
        std::this_thread::sleep_for(std::chrono::milliseconds(testOpenDelayMs.load()));
#endif
        if (path.empty()) {
            error = "Choose an OBS song in Jukebox.";
            return false;
        }
        if (!localSongPath(path)) {
            error = "Only local song files can be played.";
            return false;
        }
        auto config = ma_decoder_config_init(ma_format_f32, 2, 0);
#ifdef _WIN32
        auto wide = std::filesystem::path(std::u8string(path.begin(), path.end())).wstring();
        auto init = [&] {
            return ma_decoder_init_file_w(wide.c_str(), &config, &decoder);
        };
#else
        auto init = [&] {
            return ma_decoder_init_file(path.c_str(), &config, &decoder);
        };
#endif
        auto result = init();
        if (result == MA_SUCCESS &&
            (decoder.outputSampleRate < 32000 || decoder.outputSampleRate > 48000)) {
            ma_decoder_uninit(&decoder);
            config.sampleRate = 48000;
            result = init();
        }
#ifdef OBS_JUKEBOX_QA
        bool const indexFails = testIndexFailsOnNextOpen.exchange(false);
#else
        constexpr bool indexFails = false;
#endif
        if (result == MA_SUCCESS && (indexFails || !indexMp3(decoder, seekPointCount, lengthFrames))) {
            ma_decoder_uninit(&decoder);
            config.seekPointCount = seekPointCount;
            result = init();
            lengthFrames = 0;
#ifdef OBS_JUKEBOX_QA
            ++testIndexFallbacks;
#endif
        }
        opened = result == MA_SUCCESS;
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
        if (!opened) {
            auto fallback = std::make_unique<WindowsMediaDecoder>();
            if (fallback->open(wide)) {
                windowsDecoder = std::move(fallback);
                opened = true;
            }
        }
#endif
        if (opened) {
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
            if (windowsDecoder) {
                sampleRate = 48000;
                lengthFrames = windowsDecoder->lengthInFrames();
            }
            else
#endif
            {
                sampleRate = decoder.outputSampleRate ? decoder.outputSampleRate : 48000;
                if (!lengthFrames) ma_decoder_get_length_in_pcm_frames(&decoder, &lengthFrames);
                leadFrames = mp3LeadFrames(decoder);
                silence = leadFrames;
            }
        }
        seekValid = opened;
#ifdef OBS_JUKEBOX_QA
        if (opened) ++testOpenHandles;
#endif
        if (!opened) {
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
            error =
                "Cannot decode this song. Use MP3, WAV, FLAC, Ogg Vorbis, AAC, M4A or uncompressed "
                "AIFF.";
#else
            error = "Cannot decode this song. Use MP3, WAV, FLAC, Ogg Vorbis or uncompressed AIFF.";
#endif
        }
        return opened;
    }

    bool ready() const {
        return opened;
    }

    bool starvedBeforeEnd() const {
        return unexpectedStarvation;
    }
#ifdef OBS_JUKEBOX_QA
    ma_uint64 testLengthFrames() const {
        return lengthFrames;
    }

    ma_uint32 testLeadFrames() const {
        return leadFrames;
    }

    ma_uint32 testSampleRate() const {
        return sampleRate;
    }
#endif
    bool hasAudioAt(double seconds) const {
        return opened && lengthFrames && std::isfinite(seconds) && seconds >= 0 &&
            seconds * double(sampleRate) + double(sampleRate) * .1 <
            double(lengthFrames) + leadFrames;
    }

    bool pastEnd(double seconds) const {
        return opened && lengthFrames && std::isfinite(seconds) && seconds >= 0 &&
            seconds * double(sampleRate) >= double(lengthFrames) + leadFrames;
    }

    bool seek(double seconds) {
        if (!opened) return false;
#ifdef OBS_JUKEBOX_QA
        testFailedSeek |= testFailOnNextSeek.exchange(false);
        if (testFailedSeek) {
            readPos = 0;
            count = 0;
            seekValid = false;
            return false;
        }
        if (testStarveOnNextSeek.exchange(false)) {
            testStarved = true;
            readPos = 0;
            count = 0;
            phase = 0;
            seekValid = false;
        }
        ++testSeekCount;
#endif
        // position is phase within the retained PCM window, not the backend's read-ahead cursor.
        double cachedStart = position - (double(readPos) + phase) / double(sampleRate);
        double cachedPhase = (seconds - cachedStart) * double(sampleRate);
        if (seekValid && std::isfinite(cachedPhase) && cachedPhase >= 0 &&
            cachedPhase < double(count)) {
            readPos = size_t(cachedPhase);
            phase = cachedPhase - double(readPos);
            position = seconds;
            error.clear();
            return true;
        }
        readPos = 0;
        count = 0;
        phase = 0;
        seekValid = false;
        // Known EOF positions are rejected before the backend. An indexed MP3 seek past EOF can
        // leave the stream exhausted at zero, and miniaudio then skips the next seek(0).
        double const songFrame = seconds * double(sampleRate);
        bool valid = std::isfinite(seconds) && seconds >= 0 && seconds <= maxSongSeconds &&
            (!lengthFrames || songFrame < double(lengthFrames) + leadFrames);
        if (valid) {
            ma_uint64 const target = songFrame > leadFrames ? ma_uint64(songFrame - leadFrames) : 0;
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
            if (windowsDecoder) valid = windowsDecoder->seek(seconds);
            else
#endif
                valid = ma_decoder_seek_to_pcm_frame(&decoder, target) == MA_SUCCESS;
        }
        if (!valid) {
            error = "Cannot seek this song. Music is silent until a valid position is available.";
            return false;
        }
        position = seconds;
        silence = songFrame < leadFrames ? leadFrames - ma_uint64(songFrame) : 0;
        phase = silence ? songFrame - std::floor(songFrame) : 0;
        seekValid = true;
        error.clear();
        return true;
    }

    void render(float* output, size_t frames, double rate) {
        unexpectedStarvation = false;
        if (!frames) return;
        if (!opened || !seekValid) {
            std::fill_n(output, frames * 2, 0.f);
            return;
        }
        size_t const cacheFrames = cache.size() / 2;
        double const step = rate * double(sampleRate) / 48000.;
        size_t maxChunk = frames;
        if (step > 0 && std::isfinite(step)) {
            double const limit = std::floor(double(cacheFrames - 4) / step);
            if (limit < double(frames)) maxChunk = limit >= 1.0 ? size_t(limit) : size_t(1);
        }
        size_t done = 0;
        while (done < frames) {
            size_t const chunk = std::min(frames - done, maxChunk);
            renderChunk(output + done * 2, chunk, rate, step);
            done += chunk;
        }
    }

private:
    void renderChunk(float* output, size_t frames, double rate, double step) {
        size_t const cacheFrames = cache.size() / 2;
        size_t available = count - readPos;
        size_t const consumed = phase >= double(available) ? available : size_t(phase);
        if (consumed) {
            readPos += consumed;
            available -= consumed;
            phase -= consumed;
        }
        size_t const needed = size_t(std::ceil(phase + frames * step)) + 2;
        if (available < needed) {
            if (readPos && cacheFrames - readPos < needed) {
                if (available)
                    std::memmove(
                        cache.data(), cache.data() + readPos * 2, available * 2 * sizeof(float)
                    );
                count = available;
                readPos = 0;
            }
            if (count - readPos < needed && silence) {
                auto const pad = size_t(std::min<ma_uint64>(silence, cacheFrames - count));
                std::fill_n(cache.data() + count * 2, pad * 2, 0.f);
                count += pad;
                silence -= pad;
            }
            if (count - readPos < needed && !silence) {
                ma_uint64 got = 0;
#ifdef OBS_JUKEBOX_QA
                if (!testStarved && !testStarveAllReads.load()) {
#endif
#if defined(_WIN32) && !defined(OBS_JUKEBOX_WAVEFORM)
                    if (windowsDecoder)
                        got = windowsDecoder->read(cache.data() + count * 2, cacheFrames - count);
                    else
#endif
                        ma_decoder_read_pcm_frames(
                            &decoder, cache.data() + count * 2, cacheFrames - count, &got
                        );
#ifdef OBS_JUKEBOX_QA
                }
#endif
                count += got;
            }
            available = count - readPos;
        }
        float const* src = cache.data() + readPos * 2;
        double const phase0 = phase;
        double const endPhase = phase0 + double(frames - 1) * step;
        if (available >= 2 && phase0 >= 0 && step >= 0 && std::isfinite(endPhase) &&
            endPhase >= 0 && endPhase < double(available - 1)) {
            for (size_t i = 0; i < frames; ++i) {
                double const p = phase0 + double(i) * step;
                auto const at = size_t(p);
                double const blend = p - double(at);
                float const a0 = src[at * 2];
                float const a1 = src[at * 2 + 1];
                float const b0 = src[at * 2 + 2];
                float const b1 = src[at * 2 + 3];
                output[i * 2] = float(double(a0) + (double(b0) - double(a0)) * blend);
                output[i * 2 + 1] = float(double(a1) + (double(b1) - double(a1)) * blend);
            }
            phase = phase0 + double(frames) * step;
        }
        else {
            for (size_t i = 0; i < frames; ++i) {
                auto const at = size_t(phase);
                // Digital silence is valid PCM. Only a missing frame before the
                // known end of the file is evidence of a stuck decoder.
                if (at >= available && hasAudioAt(position + i * rate / 48000.))
                    unexpectedStarvation = true;
                double const blend = phase - at;
                for (size_t ch = 0; ch < 2; ++ch) {
                    float const a = at < available ? src[at * 2 + ch] : 0,
                                b = at + 1 < available ? src[(at + 1) * 2 + ch] : a;
                    output[i * 2 + ch] = float(double(a) + (double(b) - double(a)) * blend);
                }
                phase += step;
            }
        }
        position += frames * rate / 48000.;
    }
};
