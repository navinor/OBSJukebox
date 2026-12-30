#include "Waveform.hpp"
#include "Utf8.hpp"
#include "../obs-plugin/Decoder.hpp"
#include <array>

namespace separate_song {
Waveform readWaveform(std::string const& path, double time, int margin) {
    Decoder decoder;
    if (!validUtf8(path) || !decoder.open(path)) return {};
    constexpr int frames = 48000 / Waveform::perSecond;
    std::array<float, frames * 2> audio;
    Waveform result;
    auto count = Waveform::columns + 2 * margin * Waveform::perSecond;
    result.peaks.resize(count);
    double start = time - count * .5 / Waveform::perSecond;
    if (start <= -double(count) / Waveform::perSecond) return result;
    if (start > 0 && decoder.pastEnd(start)) return result;
    if (start > 0 && !decoder.seek(start)) return {};
    int leading = start < 0 ? int(std::round(-start * 48000)) : 0;
    for (auto& peak : result.peaks) {
        int skip = std::min(leading, frames);
        leading -= skip;
        if (skip == frames) continue;
        decoder.render(audio.data(), frames - skip, 1.);
        if (decoder.starvedBeforeEnd()) return {};
        float binPeak = 0;
        for (int i = 0; i < (frames - skip) * 2; ++i)
            binPeak = std::max(binPeak, std::abs(audio[i]));
        peak = binPeak;
    }
    return result;
}
} // namespace separate_song
