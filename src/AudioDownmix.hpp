#pragma once
#include <array>
#include <cstddef>
#include <cstring>

namespace separate_song {
// FMOD's standard interleaved speaker order is L R C LFE surround-L
// surround-R back-L back-R. Mono and quad have their own layouts.
inline std::array<float, 2> downmixStereo(float const* frame, int channels) {
    if (channels <= 0) return {0, 0};
    if (channels == 1) return {frame[0], frame[0]};
    if (channels == 2) return {frame[0], frame[1]};
    float left = frame[0], right = frame[1];
    constexpr float surroundGain = .70710678f;
    if (channels == 4) {
        left += frame[2] * surroundGain;
        right += frame[3] * surroundGain;
    }
    else if (channels >= 3) {
        left += frame[2] * surroundGain;
        right += frame[2] * surroundGain;
        int surround = channels == 5 ? 3 : 4;
        // LFE is deliberately omitted, as in a conventional stereo fold-down.
        for (int channel = surround; channel < channels; ++channel) {
            if ((channel - surround) % 2 == 0) left += frame[channel] * surroundGain;
            else right += frame[channel] * surroundGain;
        }
    }
    return {left, right};
}

inline void downmixStereo(float const* input, float* output, unsigned frames, int channels) {
    if (channels == 2) {
        std::memcpy(output, input, size_t(frames) * 2 * sizeof(float));
        return;
    }
    if (channels <= 0) {
        std::memset(output, 0, size_t(frames) * 2 * sizeof(float));
        return;
    }
    for (unsigned i = 0; i < frames; ++i) {
        auto stereo = downmixStereo(input + size_t(i) * channels, channels);
        output[i * 2] = stereo[0];
        output[i * 2 + 1] = stereo[1];
    }
}
} // namespace separate_song
