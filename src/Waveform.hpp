#pragma once
#include <cmath>
#include <span>
#include <string>
#include <vector>

namespace separate_song {
struct Waveform {
    static constexpr int perSecond = 300;
    static constexpr int columns = perSecond;
    static constexpr int range = 2;
    static constexpr double sliderRange = .5;
    std::vector<float> peaks;

    std::span<float const> window(double offset) const {
        auto start = (double(peaks.size()) - columns) / 2 + std::round(offset * perSecond);
        if (!(start >= 0 && start + columns <= peaks.size())) return {};
        return std::span(peaks).subspan(size_t(start), columns);
    }
};

Waveform readWaveform(std::string const& path, double time, int margin);
}
