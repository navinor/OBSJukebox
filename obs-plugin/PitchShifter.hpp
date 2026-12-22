#pragma once
#include "../src/LinkPacket.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

// This file is a derivative of smbPitchShift.cpp v1.2:
//
// COPYRIGHT 1999-2015 Stephan M. Bernsee <s.bernsee [AT] zynaptiq [DOT] com>
//
// The Wide Open License (WOL)
//
// Permission to use, copy, modify, distribute and sell this software and its documentation for any
// purpose is hereby granted without fee, provided that the above copyright notice and this license
// appear in all source copies. THIS SOFTWARE IS PROVIDED "AS IS" WITHOUT EXPRESS OR IMPLIED
// WARRANTY OF ANY KIND. See http://www.dspguru.com/wol.htm for more information.

namespace pitch_simd {
enum class Backend {
    Auto,
    Portable,
    Avx,
    Avx2,
    Neon
};

struct Plan {
    size_t size = 0;
    float const* window = nullptr;
    float const* scaledWindow = nullptr;
    float const* r4Cos = nullptr;
    float const* r4Sin = nullptr;
    float const* r4InvSin = nullptr;
    float const* r2cCos = nullptr;
    float const* r2cSin = nullptr;
};

struct Ops {
    void (*forwardR2C)(
        float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, Plan const& plan
    );
    void (*inverseC2R)(
        float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
        float* accumulator, Plan const& plan
    );
    void (*analyzeBins)(
        float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
        size_t count
    );
    void (*synthesizeBins)(
        float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
        float* outIm, size_t count
    );
    bool (*channelsIdentical)(float const* stereo, size_t frames);
    double (*scrubAndAbsSum)(float* stereo, size_t frames, size_t channel, bool mono);
};

Backend activeBackend();
bool hasBackend(Backend backend);
bool available();
Ops const& opsFor(Backend backend);
} // namespace pitch_simd

class PitchShifter {
    static constexpr size_t overlap = 4, maxFft = 4096, maxHalf = maxFft / 2, maxBins = maxHalf + 1;
    static constexpr double pi = 3.14159265358979323846;

    struct Tables {
        size_t size = 0, step = 0, latency = 0;
        std::vector<float> window, scaledWindow;
        std::vector<float> r4Cos, r4Sin, r4InvSin;
        std::vector<float> r2cCos, r2cSin;
        pitch_simd::Plan plan;
    };

    // Built once for every size FMOD accepts; a static here is initialized once and safely shared.
    static std::array<Tables, 5> const& allTables() {
        static std::array<Tables, 5> const tables = [] {
            std::array<Tables, 5> built;
            size_t const sizes[5] = {256, 512, 1024, 2048, 4096};
            for (size_t i = 0; i < 5; ++i) {
                size_t const size = sizes[i];
                size_t const half = size / 2;
                auto& t = built[i];
                t.size = size;
                t.step = size / overlap;
                t.latency = size - t.step;
                t.window.resize(size);
                t.scaledWindow.resize(size);
                float const scale = 4.f / float(half * overlap);
                for (size_t k = 0; k < size; ++k) {
                    t.window[k] = float(.5 - .5 * std::cos(2. * pi * double(k) / double(size)));
                    t.scaledWindow[k] = scale * t.window[k];
                }
                unsigned log2Half = 0;
                while ((size_t(1) << log2Half) < half)
                    ++log2Half;
                size_t s = (log2Half & 1u) ? 2 : 1;
                for (; s < half; s *= 4) {
                    if (s == 1) continue;
                    size_t const nStage = s * 4;
                    for (size_t m = 1; m <= 3; ++m)
                        for (size_t k = 0; k < s; ++k) {
                            double const angle = -2. * pi * double(m * k) / double(nStage);
                            float const c = float(std::cos(angle));
                            float const sn = float(std::sin(angle));
                            t.r4Cos.push_back(c);
                            t.r4Sin.push_back(sn);
                            t.r4InvSin.push_back(-sn);
                        }
                }
                t.r2cCos.resize(half / 2 + 1);
                t.r2cSin.resize(half / 2 + 1);
                for (size_t k = 0; k <= half / 2; ++k) {
                    double const angle = -2. * pi * double(k) / double(size);
                    t.r2cCos[k] = float(std::cos(angle));
                    t.r2cSin[k] = float(std::sin(angle));
                }
                t.plan = {
                    t.size,
                    t.window.data(),
                    t.scaledWindow.data(),
                    t.r4Cos.data(),
                    t.r4Sin.data(),
                    t.r4InvSin.data(),
                    t.r2cCos.data(),
                    t.r2cSin.data()
                };
            }
            return built;
        }();
        return tables;
    }

    static size_t normalizeFft(uint32_t fftSize) {
        size_t size = 256;
        auto const wanted = std::clamp<uint32_t>(fftSize ? fftSize : 1024, 256, 4096);
        while (size < wanted)
            size *= 2;
        return size;
    }

    struct Channel {
        std::array<float, maxFft> input{}, output{}, accumulator{};
        std::array<float, maxBins> lastPhase{}, phaseSum{};
        size_t cursor = 0;
        bool primed = false;
    };

    size_t gateFrames = 512, size = 0;
    Tables const* tables = nullptr;
    std::array<Channel, 2> channels;
    bool synced = true;
    std::array<float, maxBins> frequency{}, shiftedMagnitude{}, shiftedFrequency{};
    std::array<float, maxBins> magnitude{}, polarRe{}, polarIm{};
    std::array<float, maxBins> specRe{}, specIm{};
    std::array<float, maxHalf> tmpRe{}, tmpIm{};

    pitch_simd::Ops const& currentOps() const {
        return pitch_simd::opsFor(backend);
    }

    void processFrame(Channel& c, float pitch, pitch_simd::Ops const& ops) {
        auto const& t = *tables;
        size_t const bins = t.size / 2;
        auto wholeVectors = [&](size_t count) {
            return std::min(bins + 1, (count + 7) & ~size_t(7));
        };
        ops.forwardR2C(
            c.input.data(), specRe.data(), specIm.data(), tmpRe.data(), tmpIm.data(), t.plan
        );
        size_t magCount = bins + 1;
        if (pitch > 1.f) {
            size_t limit = std::min<size_t>(bins, size_t(double(bins) / double(pitch)) + 2);
            while (limit > 0 && size_t(float(limit) * pitch + .5f) > bins)
                --limit;
            magCount = limit + 1;
        }
        ops.analyzeBins(
            specRe.data(),
            specIm.data(),
            c.lastPhase.data(),
            magnitude.data(),
            frequency.data(),
            wholeVectors(magCount)
        );
        size_t const shiftedCount = wholeVectors(size_t(float(magCount - 1) * pitch + .5f) + 1);
        std::fill_n(shiftedMagnitude.data(), shiftedCount, 0.f);
        std::fill_n(shiftedFrequency.data(), shiftedCount, 0.f);
        // FMOD rounds the destination bin; Bernsee truncates, which does not sound the same.
        for (int k = 0; k < int(magCount); ++k) {
            int const target = int(float(k) * pitch + .5f);
            shiftedMagnitude[target] += magnitude[k];
            shiftedFrequency[target] = frequency[k] * pitch;
        }
        ops.synthesizeBins(
            shiftedMagnitude.data(),
            shiftedFrequency.data(),
            c.phaseSum.data(),
            polarRe.data(),
            polarIm.data(),
            shiftedCount
        );
        std::fill(polarRe.begin() + shiftedCount, polarRe.begin() + bins + 1, 0.f);
        std::fill(polarIm.begin() + shiftedCount, polarIm.begin() + bins + 1, 0.f);
        ops.inverseC2R(
            polarRe.data(),
            polarIm.data(),
            specRe.data(),
            specIm.data(),
            tmpRe.data(),
            tmpIm.data(),
            c.accumulator.data(),
            t.plan
        );
        std::copy_n(c.accumulator.begin(), t.step, c.output.begin());
        std::copy(
            c.accumulator.begin() + t.step, c.accumulator.begin() + t.size, c.accumulator.begin()
        );
        std::fill(c.accumulator.begin() + t.size - t.step, c.accumulator.begin() + t.size, 0.f);
        std::copy(c.input.begin() + t.step, c.input.begin() + t.size, c.input.begin());
    }

    void feed(Channel& c, float* samples, size_t frames, float pitch, pitch_simd::Ops const& ops) {
        while (frames) {
            size_t const count = std::min(frames, tables->size - c.cursor);
            float* const input = c.input.data() + c.cursor;
            float const* const output = c.output.data() + (c.cursor - tables->latency);
            for (size_t i = 0; i < count; ++i)
                input[i] = samples[i * 2];
            for (size_t i = 0; i < count; ++i)
                samples[i * 2] = output[i];
            c.cursor += count;
            samples += count * 2;
            frames -= count;
            if (c.cursor == tables->size) {
                c.cursor = tables->latency;
                processFrame(c, pitch, ops);
            }
        }
    }

public:
    pitch_simd::Backend backend = pitch_simd::Backend::Auto;

    explicit PitchShifter(size_t gateFrames = 512) : gateFrames(gateFrames ? gateFrames : 512) {}

    static void prepareTables() {
        (void)allTables();
        (void)pitch_simd::activeBackend();
    }

    static pitch_simd::Plan const& planFor(uint32_t fftSize) {
        size_t const normalized = normalizeFft(fftSize);
        size_t index = 0;
        for (size_t smaller = 256; smaller < normalized; smaller *= 2)
            ++index;
        return allTables()[index].plan;
    }

    bool active() const {
        return size != 0;
    }

    // Forgets the stage's audio and phase without freeing its fixed buffers.
    void clear() {
        for (auto& c : channels)
            c = {};
        size = 0;
        tables = nullptr;
        synced = true;
    }

    void resetPhases() {
        if (synced) {
            channels[0].lastPhase.fill(0.f);
            channels[0].phaseSum.fill(0.f);
            return;
        }
        for (auto& c : channels) {
            c.lastPhase.fill(0.f);
            c.phaseSum.fill(0.f);
        }
    }

    void reset(uint32_t fftSize) {
        clear();
        size = normalizeFft(fftSize);
        size_t index = 0;
        for (size_t smaller = 256; smaller < size; smaller *= 2)
            ++index;
        tables = &allTables()[index];
    }

    void processChunk(float* audio, size_t frames, float pitch, pitch_simd::Ops const& ops) {
        double const threshold = .001 * double(frames) / double(gateFrames);
        if (synced) {
            if (ops.channelsIdentical(audio, frames)) {
                double const sum = ops.scrubAndAbsSum(audio, frames, 0, true);
                if (sum < threshold) {
                    std::fill_n(audio, frames * 2, 0.f);
                    return;
                }
                auto& c = channels[0];
                if (!c.primed) {
                    c.primed = true;
                    c.cursor = tables->latency;
                }
                feed(c, audio, frames, pitch, ops);
                for (size_t i = 0; i < frames; ++i)
                    audio[i * 2 + 1] = audio[i * 2];
                return;
            }
            channels[1] = channels[0];
            synced = false;
        }
        for (size_t ch = 0; ch < 2; ++ch) {
            // A corrupt float WAV must not poison the retained FFT/phase state: NaN, Inf, or
            // a sample that overflows the FFT. 1e6 is 120 dB above full scale.
            double const sum = ops.scrubAndAbsSum(audio, frames, ch, false);
            if (sum < threshold) {
                for (size_t i = 0; i < frames; ++i)
                    audio[i * 2 + ch] = 0;
                continue;
            }
            auto& c = channels[ch];
            if (!c.primed) {
                c.primed = true;
                c.cursor = tables->latency;
            }
            feed(c, audio + ch, frames, pitch, ops);
        }
    }

    // `gateFrames` is FMOD's mixing block: a channel whose block sums below 0.001, scaled for a
    // shorter call, outputs silence and keeps its state, so a pause holds the audio in the stage.
    void process(float* audio, size_t frames, float pitch, uint32_t fftSize) {
        if (!audio || !frames) return;
        if (!std::isfinite(pitch)) {
            clear();
            return;
        }
        if (normalizeFft(fftSize) != size) reset(fftSize);
        pitch = std::clamp(pitch, .5f, 2.f);
        auto const& ops = currentOps();
        constexpr size_t maxGateChunk = 480;
        size_t done = 0;
        while (done < frames) {
            size_t const chunk = std::min(frames - done, maxGateChunk);
            processChunk(audio + done * 2, chunk, pitch, ops);
            done += chunk;
        }
    }
};

// Ordered pitch stages of one FMOD object.
class PitchChain {
    struct Slot {
        std::unique_ptr<PitchShifter> shifter;
        uint64_t instance = 0;
        uint32_t fft = 0;
        float pitch = 0;
        bool present = false;
    };

    std::array<Slot, 8> slots;
    size_t gateFrames;

public:
    explicit PitchChain(bool preallocate = false, size_t gateFrames = 512) :
        gateFrames(gateFrames) {
        if (preallocate)
            for (auto& slot : slots)
                slot.shifter = std::make_unique<PitchShifter>(gateFrames);
    }

    void reset() {
        for (auto& slot : slots) {
            if (slot.shifter) slot.shifter->clear();
            slot.instance = 0;
            slot.fft = 0;
            slot.present = false;
        }
    }

    void process(float* stereo, size_t frames, PitchStage const* stages, uint8_t count) {
        size_t const used = std::min<size_t>(count, slots.size());
        if (!stereo || (!stages && used)) return;
        for (size_t i = 0; i < slots.size(); ++i) {
            auto& slot = slots[i];
            if (i >= used) {
                slot.present = false;
                continue;
            }
            if (!slot.shifter) slot.shifter = std::make_unique<PitchShifter>(gateFrames);
            auto const& stage = stages[i];
            if (!slot.present || slot.instance != stage.instance || slot.fft != stage.fft) {
                slot.shifter->reset(stage.fft);
                slot.instance = stage.instance;
                slot.fft = stage.fft;
            }
            else if (stage.pitch != slot.pitch) slot.shifter->resetPhases();
            slot.pitch = stage.pitch;
            slot.present = true;
        }
        for (size_t i = 0; i < used; ++i)
            slots[i].shifter->process(stereo, frames, stages[i].pitch, stages[i].fft);
    }
};
