#pragma once
#include "PlaybackIdentity.hpp"
#include "Waveform.hpp"
#include <optional>
#include <sstream>

namespace separate_song::pause_settings {
inline std::optional<double> parseOffset(std::string const& text) {
    std::istringstream input(text);
    input.imbue(std::locale::classic());
    double value;
    if (!(input >> std::noskipws >> value) || !input.eof() || !std::isfinite(value))
        return std::nullopt;
    return value;
}

void show();
SongPreview pausedSongs();
double offset();
void saveOffset(double value);
}
