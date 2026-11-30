#pragma once
#include "LinkPacket.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

namespace separate_song {
// What main.cpp reads back from one FMOD DSP. `usable` is false when a query failed or the DSP is
// bypassed or inactive, since FMOD does not process those.
struct ObservedDsp {
    int type = 0;
    float pitch = 1.f;
    float fft = 0.f;
    bool usable = false;
    uint64_t instance = 0;
};

struct StageList {
    std::array<PitchStage, 8> stages{};
    uint8_t count = 0;
    bool overflow = false;
};

// The pitch shifters another mod put on a path, in the order they process audio.
inline StageList pitchStages(std::span<ObservedDsp const> dsps) {
    constexpr int pitchShiftType = 13; // FMOD_DSP_TYPE_PITCHSHIFT
    StageList list;
    for (auto const& dsp : dsps) {
        if (dsp.type != pitchShiftType || !dsp.usable || !std::isfinite(dsp.pitch) ||
            !std::isfinite(dsp.fft) || dsp.instance == 0)
            continue;
        if (dsp.fft != 256 && dsp.fft != 512 && dsp.fft != 1024 && dsp.fft != 2048 && dsp.fft != 4096)
            continue;
        if (list.count == list.stages.size()) {
            list.overflow = true;
            continue;
        }
        auto& stage = list.stages[list.count++];
        stage.pitch = std::clamp(dsp.pitch, .5f, 2.f);
        stage.fft = uint16_t(dsp.fft);
        stage.instance = dsp.instance;
    }
    return list;
}

// `list` followed by `after`, as far as eight stages go.
inline StageList joined(StageList list, StageList const& after) {
    for (unsigned i = 0; i < after.count; ++i) {
        if (list.count == list.stages.size()) {
            list.overflow = true;
            break;
        }
        list.stages[list.count++] = after.stages[i];
    }
    list.overflow |= after.overflow;
    return list;
}

// The shifts OBS applies to its mix of the sound effects, taken from the first effect that has any
// (`seen`). While the FFT sizes match they keep the instances in `kept`, so OBS's shifters run on
// from one effect to the next. The caller keeps them only while some channel audible at the last
// sample still plays; after a gap it uses freshStages, since OBS's shifter holds its audio through
// silence and would replay that tail.
inline StageList effectStages(StageList seen, StageList const& kept) {
    if (seen.count != kept.count) return seen;
    for (unsigned i = 0; i < seen.count; ++i)
        if (seen.stages[i].fft != kept.stages[i].fft) return seen;
    for (unsigned i = 0; i < seen.count; ++i)
        seen.stages[i].instance = kept.stages[i].instance;
    return seen;
}

// The stages a new effect starts with, under OBS ids no earlier effect had, so OBS starts its
// shifters fresh even on a group shifter that outlived the last effect. `run`, from nextRun, goes
// in the top 16 bits, above any address FMOD gives out.
inline StageList freshStages(StageList stages, uint16_t run) {
    for (unsigned i = 0; i < stages.count; ++i)
        stages.stages[i].instance ^= uint64_t(run) << 48;
    return stages;
}

// The run after `run`, never 0, which would leave the ids unchanged.
inline uint16_t nextRun(uint16_t run) {
    return run == UINT16_MAX ? 1 : uint16_t(run + 1);
}

// A DSP's setWetDryMix levels. FMOD's default is (1, 1, 0).
struct WetDry {
    float pre = 1.f, wet = 1.f, dry = 0.f;
    bool operator==(WetDry const&) const = default;
};

// A shifter muted in game: its wet output off and its input passed through dry.
inline constexpr WetDry mutedInGame{1.f, 0.f, 1.f};

// The mix to give a shifter now, or nullopt to leave it. `saved` is the mix it had before this mod
// muted it; a shifter whose mix its owner changed since is the owner's again.
inline std::optional<WetDry> nextMix(bool mute, WetDry now, std::optional<WetDry>& saved) {
    bool const ours = saved && now == mutedInGame;
    if (mute) {
        if (ours) return std::nullopt;
        saved = now;
        return mutedInGame;
    }
    if (!saved) return std::nullopt;
    auto back = ours ? saved : std::nullopt;
    saved.reset();
    return back;
}
} // namespace separate_song
