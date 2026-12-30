#pragma once
#include "Bridge.hpp"
#include "PlaybackIdentity.hpp"
#include <Geode/Geode.hpp>

namespace separate_song::jukebox_link {
void rightClick(cocos2d::CCPoint point);

struct Readiness {
    bool ready = true;
    std::string error;
};

void initialize();
void shutdown();
// Warns once per session, from the main menu, when Jukebox isn't the version this mod is built for
// and OBS follows game audio.
void showVersionNotice();
void refreshUI();

struct MusicSource {
    std::string path;
    std::vector<int> extraIDs;
};

using LevelSongs = std::vector<int>;
LevelSongs snapshotSongs(GJGameLevel* level);
SongPreview preview(int id);
SongPreview preview(LevelSongs const& songs, MusicSource const& source);
bool fill(Snapshot& state, LevelSongs const* songs, MusicSource const& source, double levelOffset);
Readiness prepare(GJGameLevel* level, bool retry = false);
} // namespace separate_song::jukebox_link
