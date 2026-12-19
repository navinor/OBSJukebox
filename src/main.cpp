#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/LevelPage.hpp>
#include <Geode/modify/LevelSelectLayer.hpp>
#include <Geode/modify/EditLevelLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include "Bridge.hpp"
#include "JukeboxLink.hpp"
#include "AudioTap.hpp"
#include "OffsetSetting.hpp"
#include "ObsVolume.hpp"
#include "LevelIdentity.hpp"
#include "PlaybackIdentity.hpp"
#include "MusicSampling.hpp"
#include "PitchStages.hpp"
#include "GamePolicies.hpp"
#include "Updater.hpp"
#include "MonotonicClock.hpp"
#include <array>
#include <map>
#include <string_view>
#include <unordered_map>
#include <span>
#include <chrono>
#include <cmath>
#include <optional>
#include <climits>

using namespace geode::prelude;
using namespace separate_song;
static Snapshot state;
static std::optional<jukebox_link::LevelSongs> playingSongs;
static PlayLayer* activePlayLayer = nullptr;
static std::string offsetLevel;
static bool loadingOffset = false;
static bool enabled = true;
static bool pitchJustObs = false;

static_assert(SONG_LINK_MAX_CHANNELS <= 64);

struct MusicVoice {
    Snapshot snapshot;
    jukebox_link::MusicSource source;
    FMOD::Channel* channel = nullptr;
    FMOD::Sound* sound = nullptr;
    double duration = 0;
    float baseFrequency = 0.f;
    bool hasBaseFrequency = false, durationValid = false;
    bool loop = false, scheduledStop = false, continuing = false, explicitlyStopped = false,
         dontReset = false;
    bool rateStopped = false;
    int engineChannelID = 0;
    float lastFade = 1.f;
    std::vector<MusicFade> fadePoints;
    StageList observedStages;
};

static std::map<int, MusicVoice> voices;
static unsigned nextEpoch = 1;

static void cancelVoice(int id, bool stopped = true) {
    if (auto it = voices.find(id); it != voices.end()) {
        it->second.continuing = false;
        it->second.duration = 0;
        it->second.durationValid = false;
        it->second.explicitlyStopped = stopped;
        it->second.snapshot.epoch = ++nextEpoch;
    }
}

static void clearVoiceFade(FMOD::Channel* channel) {
    for (auto& [id, voice] : voices)
        if (voice.channel == channel) {
            voice.fadePoints.clear();
            voice.lastFade = 1.f;
        }
}

struct ChannelMotion {
    std::optional<double> rate;
    bool paused = true;
};

static ChannelMotion sampleChannelMotion(FMOD::Channel* channel, std::optional<float> base) {
    std::optional<float> frequency;
    float value = 0.f;
    if (channel->getFrequency(&value) == FMOD_OK) frequency = value;
    std::array<std::optional<float>, 17> pitches{};
    size_t count = 0;
    value = 1.f;
    if (channel->getPitch(&value) == FMOD_OK) pitches[count++] = value;
    bool paused = false;
    if (channel->getPaused(&paused) != FMOD_OK) paused = true;
    FMOD::ChannelGroup* group = nullptr;
    channel->getChannelGroup(&group);
    for (int depth = 0; group && depth < 16; ++depth) {
        value = 1.f;
        if (group->getPitch(&value) == FMOD_OK) pitches[count++] = value;
        if (!paused) {
            bool groupPaused = false;
            if (group->getPaused(&groupPaused) != FMOD_OK || groupPaused) paused = true;
        }
        FMOD::ChannelGroup* parent = nullptr;
        if (group->getParentGroup(&parent) != FMOD_OK || parent == group) break;
        group = parent;
    }
    return {sampledMusicRate(base, frequency, std::span(pitches.data(), count)), paused};
}

// Dated with the effects group's DSP clock, the tap's timeline. The music group's clock drifts
// from it: a paused group's clock stops, and GD pauses effects alone when in the background.
static std::optional<std::pair<double, uint64_t>> playbackPosition(
    FMOD::Channel* channel, float soundRate, FMOD::ChannelGroup* effects
) {
    auto unit = soundRate > 0 ? FMOD_TIMEUNIT_PCM : FMOD_TIMEUNIT_MS;
    unsigned position = 0;
    unsigned long long clock = 0, after = 0;
    for (int attempt = 0; attempt < 2; ++attempt) { // a mix can land between the reads
        if (effects) effects->getDSPClock(&clock, nullptr);
        if (channel->getPosition(&position, unit) != FMOD_OK) return std::nullopt;
        if (effects) effects->getDSPClock(&after, nullptr);
        if (after == clock) break;
    }
    double seconds = soundRate > 0 ? position / double(soundRate) : position / 1000.0;
    auto wall = effects ? audio_tap::wallAtDspClock(after) : std::nullopt;
    return std::pair{seconds, wall.value_or(monotonicNowNs())};
}

static void sampleEnvelope(
    MusicVoice& voice, FMOD::Channel* channel, unsigned sampleRate, unsigned long long clock,
    unsigned long long end
) {
    auto& out = voice.snapshot;
    float volume = 1.f;
    channel->getVolume(&volume);
    unsigned count = 0;
    if (channel->getFadePoints(&count, nullptr, nullptr) == FMOD_OK && count) {
        count = std::min(count, 128u);
        // FMOD also reads count as the arrays' capacity (checked against GD's FMOD 2.02).
        std::array<unsigned long long, 128> clocks;
        std::array<float, 128> gains;
        if (channel->getFadePoints(&count, clocks.data(), gains.data()) == FMOD_OK) {
            count = std::min(count, 128u);
            voice.fadePoints.clear();
            for (unsigned i = 0; i < count; ++i)
                voice.fadePoints.push_back({clocks[i], gains[i]});
            normalizeMusicFades(voice.fadePoints);
        }
    }
    if (!voice.fadePoints.empty()) voice.lastFade = musicFadeAt(voice.fadePoints, clock);
    out.triggerGain = finiteMusicGain(finiteMusicGain(volume) * voice.lastFade);
    out.fadeCount = 0;
    if (!sampleRate || !out.playing) return;
    auto limit = end > clock ? out.fades.size() - 2 : out.fades.size(); // room for the stop below
    for (auto const& point : voice.fadePoints) {
        if (point.clock <= clock || (end && point.clock >= end)) continue;
        if (out.fadeCount == limit) break;
        out.fades[out.fadeCount++] = {
            (point.clock - clock) * 1000000000ull / sampleRate,
            finiteMusicGain(finiteMusicGain(volume) * finiteMusicGain(point.gain))
        };
    }
    if (end > clock) {
        auto offset = (end - clock) * 1000000000ull / sampleRate;
        float beforeEnd =
            finiteMusicGain(finiteMusicGain(volume) * musicFadeAt(voice.fadePoints, end));
        if (offset > 1) out.fades[out.fadeCount++] = {offset - 1, beforeEnd};
        out.fades[out.fadeCount++] = {offset, 0.f};
    }
    out.fadeCount = normalizePacketFades(std::span(out.fades), out.fadeCount);
}

static std::string levelOffsetKey(GJGameLevel* level) {
    if (!level) return "";
    int id = level->m_levelID.value();
    if (id > 0 && !level->m_isEditable)
        return fmt::format(
            "{}:{}", level->m_levelType == GJLevelType::Main ? "official" : "online", id
        );
    return "local-id:" + localLevelIdentity(level);
}

static void selectOffsetLevel(GJGameLevel* level) {
    auto key = levelOffsetKey(level);
    if (key == offsetLevel && level) return;
    offsetLevel = std::move(key);
    offset_setting::selectLevel(
        level ? (std::string(level->m_levelName).empty() ? "Unnamed level" :
                                                           std::string(level->m_levelName)) :
                ""
    );
    auto values =
        Mod::get()->getSavedValue<matjson::Value>("obs-level-offsets", matjson::Value::object());
    double value = offsetLevel.empty() ? 0.0 : values[offsetLevel].asDouble().unwrapOr(0.0);
    loadingOffset = true;
    offset_setting::setValue(std::isfinite(value) ? value : 0.0);
    loadingOffset = false;
}

static void settings(Snapshot& snapshot) {
    snapshot.enabled = enabled;
    snapshot.musicVolume = obs_volume::music();
    snapshot.effectsVolume = obs_volume::effects();
    snapshot.offset = playingSongs ? offset_setting::value() : 0.0;
}

static std::vector<ObservedDsp>& dspScratch() {
    static std::vector<ObservedDsp> scratch;
    return scratch;
}

static std::vector<FMOD::DSP*>& walkedShifters() {
    static std::vector<FMOD::DSP*> walked;
    return walked;
}

static std::vector<uint64_t>& followedShifters() {
    static std::vector<uint64_t> followed;
    return followed;
}

static std::unordered_map<FMOD::DSP*, WetDry>& mutedShifters() {
    static std::unordered_map<FMOD::DSP*, WetDry> muted;
    return muted;
}

static bool muteInGame() {
    return enabled && pitchJustObs;
}

static bool needShifterControl() {
    return muteInGame() || !mutedShifters().empty();
}

static void follow(StageList const& list) {
    if (!needShifterControl()) return;
    auto& followed = followedShifters();
    for (unsigned i = 0; i < list.count; ++i)
        followed.push_back(list.stages[i].instance);
}

static void setHeardInGame() {
    auto& walked = walkedShifters();
    auto& followed = followedShifters();
    if (!needShifterControl() || walked.empty()) {
        walked.clear();
        followed.clear();
        return;
    }
    auto& muted = mutedShifters();
    std::sort(walked.begin(), walked.end());
    walked.erase(std::unique(walked.begin(), walked.end()), walked.end());
    for (auto* dsp : walked) {
        WetDry now;
        if (dsp->getWetDryMix(&now.pre, &now.wet, &now.dry) != FMOD_OK) continue;
        auto found = muted.find(dsp);
        auto saved = found == muted.end() ? std::nullopt : std::optional(found->second);
        bool const mute = muteInGame() &&
            std::find(followed.begin(), followed.end(), uint64_t(reinterpret_cast<uintptr_t>(dsp))) !=
                followed.end();
        auto next = nextMix(mute, now, saved);
        if (next && dsp->setWetDryMix(next->pre, next->wet, next->dry) != FMOD_OK) continue;
        if (saved) muted[dsp] = *saved;
        else if (found != muted.end()) muted.erase(found);
    }
    walked.clear();
    followed.clear();
}

static void observeDsps(FMOD::ChannelControl* control, int below, std::vector<ObservedDsp>& out) {
    bool const track = needShifterControl();
    if (!track && below <= 0) return;
    int total = 0;
    if (!control || control->getNumDSPs(&total) != FMOD_OK) return;
    int const start = track ? total - 1 : std::min(total, below) - 1;
    for (int i = start; i >= 0; --i) {
        FMOD::DSP* dsp = nullptr;
        FMOD_DSP_TYPE type = FMOD_DSP_TYPE_UNKNOWN;
        if (control->getDSP(i, &dsp) != FMOD_OK || !dsp || dsp->getType(&type) != FMOD_OK ||
            type != FMOD_DSP_TYPE_PITCHSHIFT)
            continue;
        if (track) walkedShifters().push_back(dsp);
        if (i >= below) continue;
        bool bypass = false, active = false;
        float pitch = 1.f, fft = 0.f;
        if (dsp->getBypass(&bypass) != FMOD_OK || bypass || dsp->getActive(&active) != FMOD_OK ||
            !active ||
            dsp->getParameterFloat(FMOD_DSP_PITCHSHIFT_PITCH, &pitch, nullptr, 0) != FMOD_OK ||
            dsp->getParameterFloat(FMOD_DSP_PITCHSHIFT_FFTSIZE, &fft, nullptr, 0) != FMOD_OK)
            continue;
        out.push_back({int(type), pitch, fft, true, uint64_t(reinterpret_cast<uintptr_t>(dsp))});
    }
}

static void observeGroupChain(FMOD::ChannelGroup* group, std::vector<ObservedDsp>& out) {
    for (int depth = 0; group && depth < 16; ++depth) {
        observeDsps(group, INT_MAX, out);
        FMOD::ChannelGroup* parent = nullptr;
        if (group->getParentGroup(&parent) != FMOD_OK || parent == group) break;
        group = parent;
    }
}

static bool ownedByGame(FMODAudioEngine* engine, uint64_t instance) {
    if (engine->m_channelIDToDSP.empty()) return false;
    for (auto const& [id, dsp] : engine->m_channelIDToDSP)
        if (uint64_t(reinterpret_cast<uintptr_t>(dsp)) == instance) return true;
    return false;
}

struct EffectPick {
    StageList stages;
    FMOD::Channel* channel = nullptr;
    std::vector<FMOD::Channel*>& audible;
};

static void observeEffectShifts(
    FMODAudioEngine* engine, FMOD::ChannelGroup* group, bool take, EffectPick& pick,
    StageList const& above = {}, bool paused = false, int depth = 0
) {
    auto& observed = dspScratch();
    auto shifts = [&](FMOD::ChannelControl* control) {
        observed.clear();
        observeDsps(control, take ? INT_MAX : 0, observed);
        if (!observed.empty() && !engine->m_channelIDToDSP.empty())
            std::erase_if(observed, [&](ObservedDsp const& dsp) {
                return ownedByGame(engine, dsp.instance);
            });
        auto stages = pitchStages(observed);
        follow(stages);
        return stages;
    };
    auto path = above;
    if (depth) {
        bool groupPaused = false;
        paused = paused || group->getPaused(&groupPaused) != FMOD_OK || groupPaused;
        path = joined(shifts(group), above);
    }
    int count = 0;
    if (group->getNumChannels(&count) == FMOD_OK)
        for (int i = 0; i < count; ++i) {
            FMOD::Channel* channel = nullptr;
            bool playing = false, channelPaused = true;
            if (group->getChannel(i, &channel) != FMOD_OK || !channel) continue;
            auto stages = shifts(channel);
            if (paused || channel->isPlaying(&playing) != FMOD_OK || !playing ||
                channel->getPaused(&channelPaused) != FMOD_OK || channelPaused)
                continue;
            pick.audible.push_back(channel);
            if (pick.stages.count) continue;
            pick.stages = joined(stages, path);
            if (pick.stages.count) pick.channel = channel;
        }
    if (depth == 16 || group->getNumGroups(&count) != FMOD_OK) return;
    for (int i = 0; i < count; ++i) {
        FMOD::ChannelGroup* child = nullptr;
        if (group->getGroup(i, &child) == FMOD_OK && child)
            observeEffectShifts(engine, child, take, pick, path, paused, depth + 1);
    }
}

static void warnStageOverflow() {
    static bool logged = false;
    if (logged) return;
    logged = true;
    log::warn("more than 8 pitch shifters; OBS applies the first 8");
}

static void sampleGroupStages(std::optional<int> knownTap = std::nullopt, bool sfxOnly = false) {
    static StageList keptEffects;
    static std::vector<FMOD::Channel*> heard;
    static std::vector<FMOD::Channel*> audibleScratch;
    static uint16_t effectRun = 0;
    if (!sfxOnly) {
        state.stages = {};
        state.stageCount = 0;
    }
    state.effectsStages = {};
    state.effectsStageCount = 0;
    auto engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;
    auto& observed = dspScratch();
    bool const track = needShifterControl();
    if (!sfxOnly) {
        observed.clear();
        observeGroupChain(engine->m_backgroundMusicChannel, observed);
        auto music = pitchStages(observed);
        follow(music);
        state.stages = music.stages;
        state.stageCount = music.count;
        if (music.overflow) warnStageOverflow();
    }
    else if (track) {
        auto& followed = followedShifters();
        for (unsigned i = 0; i < state.stageCount; ++i)
            followed.push_back(state.stages[i].instance);
    }
    observed.clear();
    if (!engine->m_globalChannel) return;
    auto const tap = knownTap ? knownTap : audio_tap::dspIndex();
    bool const take = tap && muteInGame();
    if (track) {
        audibleScratch.clear();
        EffectPick pick{{}, nullptr, audibleScratch};
        observeEffectShifts(engine, engine->m_globalChannel, take, pick);
        bool const playedBefore =
            std::any_of(audibleScratch.begin(), audibleScratch.end(), [](auto* c) {
                return std::find(heard.begin(), heard.end(), c) != heard.end();
            });
        if (!take || !pick.stages.count) keptEffects = {};
        else if (playedBefore) keptEffects = effectStages(pick.stages, keptEffects);
        else keptEffects = freshStages(pick.stages, effectRun = nextRun(effectRun));
        if (take) heard.swap(audibleScratch);
        else heard.clear();
        if (keptEffects.overflow) warnStageOverflow();
    }
    else {
        keptEffects = {};
        heard.clear();
    }
    observed.clear();
    for (unsigned i = 0; i < keptEffects.count; ++i) {
        auto const& stage = keptEffects.stages[i];
        observed.push_back(
            {int(FMOD_DSP_TYPE_PITCHSHIFT), stage.pitch, float(stage.fft), true, stage.instance}
        );
    }
    observeDsps(engine->m_globalChannel, tap ? (take ? INT_MAX : *tap) : 0, observed);
    if (!tap) return;
    FMOD::ChannelGroup* parent = nullptr;
    if (engine->m_globalChannel->getParentGroup(&parent) == FMOD_OK &&
        parent != engine->m_globalChannel)
        observeGroupChain(parent, observed);
    auto effects = pitchStages(observed);
    if (track) {
        auto& followed = followedShifters();
        for (unsigned i = keptEffects.count; i < effects.count; ++i)
            followed.push_back(effects.stages[i].instance);
    }
    state.effectsStages = effects.stages;
    state.effectsStageCount = effects.count;
    if (effects.overflow) warnStageOverflow();
}

static void sendState(std::string const& status, bool playing) {
    settings(state);
    state.channelID = -1;
    state.timestamp = monotonicNowNs();
    state.status = status;
    state.playing = playing;
    bridge().publish(state);
}

static void publish(std::string const& status, bool playing) {
    sampleGroupStages();
    setHeardInGame();
    sendState(status, playing);
}

static void applyObservedStages(Snapshot& out, MusicVoice const& voice) {
    out.stages = voice.observedStages.stages;
    out.stageCount = voice.observedStages.count;
}

static void stopVoices() {
    auto const now = monotonicNowNs();
    for (auto& [id, voice] : voices) {
        voice.snapshot.markStopped(now, ++nextEpoch);
        voice.snapshot.path.clear();
        bridge().publish(voice.snapshot);
    }
    voices.clear();
}

static bool sampleChannel(FMODAudioEngine* engine, int id, FMODMusic& music, GJBaseGameLayer* play) {
    if (id < 0 || id >= SONG_LINK_MAX_CHANNELS) return false;
    auto channel = engine->getActiveMusicChannel(id);
    bool live = false;
    FMOD::Sound* sound = nullptr;
    if (!channel || channel->isPlaying(&live) != FMOD_OK || !live ||
        channel->getCurrentSound(&sound) != FMOD_OK || sound != music.m_sound)
        return false;
    auto existing = voices.find(id);
    std::string_view const filePath(music.m_filePath.c_str(), music.m_filePath.size());
    bool const newVoice = existing == voices.end() || existing->second.channel != channel ||
        existing->second.sound != sound || existing->second.source.path != filePath ||
        existing->second.engineChannelID != music.m_channelID || existing->second.continuing;
    float baseFrequency = 0.f;
    bool hasBaseFrequency = false;
    if (!newVoice) {
        baseFrequency = existing->second.baseFrequency;
        hasBaseFrequency = existing->second.hasBaseFrequency;
    }
    else {
        hasBaseFrequency = sound->getDefaults(&baseFrequency, nullptr) == FMOD_OK;
        if (!hasBaseFrequency) baseFrequency = 0.f;
    }
    auto sampled = playbackPosition(channel, baseFrequency, engine->m_globalChannel);
    if (!sampled) return false;
    auto [position, sampleTime] = *sampled;
    auto& voice = existing != voices.end() ? existing->second : voices[id];
    auto& out = voice.snapshot;
    auto const previousTimestamp = out.timestamp;
    auto const previousPosition = out.position;
    auto const previousRate = out.rate;
    auto const previousPlaying = out.playing;
    auto const previousPath = out.path;
    if (newVoice) {
        voice.fadePoints.clear();
        voice.lastFade = 1.f;
        voice.explicitlyStopped = false;
        voice.baseFrequency = baseFrequency;
        voice.hasBaseFrequency = hasBaseFrequency;
        voice.source.path.assign(filePath);
    }
    voice.engineChannelID = music.m_channelID;
    voice.dontReset = music.m_dontReset;
    voice.channel = channel;
    voice.sound = sound;
    voice.continuing = false;
    voice.source.extraIDs.clear();
    auto& observed = dspScratch();
    observed.clear();
    observeDsps(channel, INT_MAX, observed);
    voice.observedStages = pitchStages(observed);
    follow(voice.observedStages);
    if (voice.observedStages.overflow) warnStageOverflow();
    if (play) {
        if (auto entry = play->m_gameState.m_songChannelStates.find(id);
            entry != play->m_gameState.m_songChannelStates.end()) {
            for (auto trigger :
                 {entry->second.m_songTriggerGameObject1, entry->second.m_songTriggerGameObject2})
                if (trigger && trigger->m_soundID > 0)
                    voice.source.extraIDs.push_back(trigger->m_soundID);
        }
    }
    out.channelID = id;
    out.timestamp = sampleTime;
    out.position = position;
    auto const motion =
        sampleChannelMotion(channel, hasBaseFrequency ? std::optional(baseFrequency) : std::nullopt);
    voice.rateStopped = !motion.rate;
    out.rate = motion.rate.value_or(
        previousRate > 0 && std::isfinite(previousRate) ? std::min(previousRate, 16.) : 1.
    );
    out.playing = !voice.rateStopped && !motion.paused;
    double elapsed = previousTimestamp && sampleTime >= previousTimestamp ?
        (sampleTime - previousTimestamp) / 1e9 :
        0.;
    if (newVoice || !previousTimestamp ||
        musicPositionJump(previousPosition, out.position, previousPlaying ? elapsed : 0., previousRate))
        out.epoch = ++nextEpoch;
    if (newVoice || !voice.durationValid) {
        unsigned duration = 0;
        sound->getLength(&duration, FMOD_TIMEUNIT_MS);
        voice.duration = duration / 1000.0;
        voice.durationValid = true;
    }
    int loops = 0;
    FMOD_MODE mode = FMOD_DEFAULT;
    bool const loopMode =
        channel->getMode(&mode) == FMOD_OK && (mode & (FMOD_LOOP_NORMAL | FMOD_LOOP_BIDI));
    channel->getLoopCount(&loops);
    voice.loop = loopMode && loops != 0;
    out.looping = false;
    out.loopStart = 0;
    out.loopEnd = 0;
    unsigned loopStart = 0, loopEnd = 0;
    if (loopMode && (mode & FMOD_LOOP_NORMAL) && loops == -1 && hasBaseFrequency &&
        baseFrequency > 0 &&
        channel->getLoopPoints(&loopStart, FMOD_TIMEUNIT_PCM, &loopEnd, FMOD_TIMEUNIT_PCM) == FMOD_OK &&
        loopEnd >= loopStart) {
        out.looping = true;
        out.loopStart = loopStart / double(baseFrequency);
        out.loopEnd = (double(loopEnd) + 1.) / double(baseFrequency);
    }
    unsigned long long start = 0, end = 0, parentClock = 0;
    bool stops = false;
    channel->getDelay(&start, &end, &stops);
    channel->getDSPClock(nullptr, &parentClock);
    if ((start && parentClock < start) || (end && parentClock >= end)) out.playing = false;
    voice.scheduledStop = stops && end != 0;
    sampleEnvelope(voice, channel, engine->m_sampleRate, parentClock, end);
    auto groupGain = backgroundMusicGain(
        engine->m_musicFadeStart, engine->m_backgroundMusicFade, engine->m_audioState.m_elapsed
    );
    out.triggerGain *= groupGain;
    for (unsigned i = 0; i < out.fadeCount; ++i)
        out.fades[i].gain *= groupGain;
    settings(out);
    out.status = out.playing ? "Playing" : "Paused";
    out.level = state.level;
    out.attempt = state.attempt;
    if (play) jukebox_link::fill(out, playingSongs ? &*playingSongs : nullptr, voice.source);
    else {
        if (newVoice || out.path.empty())
            out.path = CCFileUtils::get()->fullPathForFilename(music.m_filePath.c_str(), false);
        out.song = "GD music";
    }
    applyObservedStages(out, voice);
    if (previousPath != out.path && !newVoice) out.epoch = ++nextEpoch;
    if (id == 0 || state.song.empty()) state.song = out.song;
    bridge().publish(out);
    return true;
}

static std::map<int, MusicVoice>::iterator endVoice(std::map<int, MusicVoice>::iterator it, uint64_t now) {
    auto& out = it->second.snapshot;
    out.markStopped(now, ++nextEpoch);
    out.path.clear();
    bridge().publish(out);
    return voices.erase(it);
}

static void sampleMusic(PlayLayer* play) {
    if (!play || play != activePlayLayer) return;
    if (play->m_level) {
        state.level = play->m_level->m_levelName;
    }
    state.attempt = play->m_attempts;
    auto const now = monotonicNowNs();
    state.song.clear();
    auto engine = FMODAudioEngine::get();
    if (!engine) return;
    uint64_t seenMask = 0;
    for (auto& [id, music] : engine->m_fmodMusic)
        if (sampleChannel(engine, id, music, play) && id >= 0 && id < 64) seenMask |= 1ull << id;
    for (auto it = voices.begin(); it != voices.end();) {
        auto& [id, voice] = *it;
        if (id >= 0 && id < 64 && (seenMask & (1ull << id))) {
            ++it;
            continue;
        }
        auto& out = voice.snapshot;
        double elapsed = now >= out.timestamp ? (now - out.timestamp) / 1e9 : 0.;
        bool continueEOF = id == 0 &&
            (voice.continuing ||
             (out.playing &&
              canContinueMusicEOF(
                  out.position,
                  voice.duration,
                  elapsed,
                  out.rate,
                  voice.loop,
                  voice.scheduledStop || voice.explicitlyStopped
              )));
        if (continueEOF) {
            if (out.playing) out.position += elapsed * out.rate;
            voice.continuing = true;
            out.timestamp = std::max(now, out.timestamp);
            bool paused = false;
            if (engine->m_backgroundMusicChannel)
                engine->m_backgroundMusicChannel->getPaused(&paused);
            bool deathPause = play->m_player1 && play->m_player1->m_isDead &&
                !play->m_gameState.m_audioOnDeath && !voice.dontReset &&
                !(play->m_isPracticeMode && !play->m_practiceMusicSync);
            out.playing = !paused && !play->m_isPaused && !deathPause && !voice.rateStopped;
            if (!paused && out.fadeCount) {
                std::vector<MusicFade> points{{0, out.triggerGain}};
                for (unsigned i = 0; i < out.fadeCount; ++i)
                    points.push_back({out.fades[i].offsetNs, out.fades[i].gain});
                auto passed = uint64_t(elapsed * 1e9);
                out.triggerGain = musicFadeAt(points, passed);
                unsigned count = 0;
                for (unsigned i = 0; i < out.fadeCount; ++i) {
                    if (out.fades[i].offsetNs <= passed) continue;
                    out.fades[count++] = {out.fades[i].offsetNs - passed, out.fades[i].gain};
                }
                out.fadeCount = count;
            }
            settings(out);
            jukebox_link::fill(out, playingSongs ? &*playingSongs : nullptr, voice.source);
            applyObservedStages(out, voice);
            if (id == 0 || state.song.empty()) state.song = out.song;
            bridge().publish(out);
            ++it;
        }
        else it = endVoice(it, now);
    }
    bool dead = play->m_player1 && play->m_player1->m_isDead;
    publish(
        play->m_hasCompletedLevel ? "Complete" :
            play->m_isPaused      ? "Paused" :
            dead                  ? "Death" :
                                    "Playing",
        !play->m_isPaused
    );
}

static void leaveLevel() {
    activePlayLayer = nullptr;
    playingSongs.reset();
    stopVoices();
    state.level.clear();
    state.song.clear();
    state.attempt = 0;
    publish("Ready", false);
}

static bool musicSampleDue() {
    static uint64_t last = 0;
    auto const now = monotonicNowNs();
    if (now - last < 10000000) return false;
    last = now;
    return true;
}

// Outside a level OBS mirrors whatever GD plays: the menu song, shop music, editor playtests.
// In the editor the level's OBS choice applies, as it does when the level is played.
static void sampleMusicOutsideLevels() {
    auto const now = monotonicNowNs();
    state.song.clear();
    auto editor = LevelEditorLayer::get();
    if (editor && !editor->m_level) editor = nullptr;
    // Re-read every sample: the song can change in the editor's level settings.
    if (editor) playingSongs = jukebox_link::snapshotSongs(editor->m_level);
    else playingSongs.reset();
    auto engine = FMODAudioEngine::get();
    if (!engine) return;
    uint64_t seenMask = 0;
    for (auto& [id, music] : engine->m_fmodMusic)
        if (sampleChannel(engine, id, music, editor) && id >= 0 && id < 64) seenMask |= 1ull << id;
    for (auto it = voices.begin(); it != voices.end();)
        it = (it->first >= 0 && it->first < 64 && (seenMask & (1ull << it->first))) ?
            std::next(it) :
            endVoice(it, now);
    publish("Ready", false);
}

$on_mod(Loaded) {
    offset_setting::initialize();
    enabled = Mod::get()->getSettingValue<bool>("enabled");
    pitchJustObs = Mod::get()->getSettingValue<std::string>("pitch-shift") == "Just OBS";
    audio_tap::enable(enabled);
    listenForSettingChanges<bool>("enabled", [](bool value) {
        enabled = value;
        audio_tap::enable(value);
    });
    listenForSettingChanges<std::string>("pitch-shift", [](std::string value) {
        pitchJustObs = value == "Just OBS";
    });
    SettingChangedEventV3(Mod::get(), "offset")
        .listen([](std::shared_ptr<SettingV3> setting) {
            auto offset = std::dynamic_pointer_cast<offset_setting::OffsetSetting>(setting);
            if (!offset || loadingOffset || offsetLevel.empty()) return;
            auto values = Mod::get()->getSavedValue<matjson::Value>(
                "obs-level-offsets", matjson::Value::object()
            );
            values[offsetLevel] = offset->getValue();
            Mod::get()->setSavedValue("obs-level-offsets", values);
        })
        .leak();
    selectOffsetLevel(nullptr);
    jukebox_link::initialize();
    settings(state);
    if (!bridge().start()) log::error("OBS Jukebox could not open its OBS link.");
    else log::info("OBS Jukebox native OBS link on loopback port {}", SONG_LINK_PORT);
    bridge().publish(state);
}

class $modify(SeparateSongMusicEvents, FMODAudioEngine) {
    void stopAndRemoveMusic(int id) {
        cancelVoice(id);
        FMODAudioEngine::stopAndRemoveMusic(id);
    }

    void stopAllMusic(bool clear) {
        for (auto& [id, voice] : voices) {
            auto entry = m_fmodMusic.find(id);
            if (clear || entry == m_fmodMusic.end() || !entry->second.m_dontReset) cancelVoice(id);
        }
        FMODAudioEngine::stopAllMusic(clear);
    }

    void clearAllAudio() {
        for (auto& [id, voice] : voices)
            cancelVoice(id);
        FMODAudioEngine::clearAllAudio();
    }

    void stopChannel(FMOD::Channel* channel, bool loop, float delay) {
        for (auto& [id, voice] : voices)
            if (voice.channel == channel) cancelVoice(id);
        FMODAudioEngine::stopChannel(channel, loop, delay);
    }

    int playEffectAdvanced(
        std::string path, float speed, float unknown, float volume, float pitch,
        bool fastFourierTransform, bool reverb, int startMillis, int endMillis, int fadeIn,
        int fadeOut, bool loopEnabled, int effectID, bool override, bool noPreload, int channelID,
        int uniqueID, float minInterval, int sfxGroup
    ) {
        auto id = FMODAudioEngine::playEffectAdvanced(
            path,
            speed,
            unknown,
            volume,
            pitch,
            fastFourierTransform,
            reverb,
            startMillis,
            endMillis,
            fadeIn,
            fadeOut,
            loopEnabled,
            effectID,
            override,
            noPreload,
            channelID,
            uniqueID,
            minInterval,
            sfxGroup
        );
        if (muteInGame()) {
            if (auto const tap = audio_tap::dspIndex()) {
                auto const before = state.effectsStages;
                auto const count = state.effectsStageCount;
                sampleGroupStages(tap, true);
                setHeardInGame();
                auto same = [](PitchStage const& a, PitchStage const& b) {
                    return a.pitch == b.pitch && a.fft == b.fft && a.instance == b.instance;
                };
                if (count != state.effectsStageCount ||
                    !std::equal(
                        before.begin(), before.begin() + count, state.effectsStages.begin(), same
                    ))
                    sendState(state.status, state.playing);
            }
        }
        return id;
    }

    void setMusicTimeMS(unsigned time, bool dontWait, int id) {
        cancelVoice(id, false);
        FMODAudioEngine::setMusicTimeMS(time, dontWait, id);
    }

    float stopAndGetFade(FMOD::Channel* channel) {
        auto result = FMODAudioEngine::stopAndGetFade(channel);
        clearVoiceFade(channel);
        return result;
    }
};

class $modify(SeparateSongPlay, PlayLayer) {
    struct Fields {
        GJGameLevel* observedLevel = nullptr;
        std::optional<MusicVoice> suspendedContinuation;
        bool quit = false;
    };

    void activateLink() {
        if (m_fields->quit) return; // a level that has quit never takes the link back from GD music
        activePlayLayer = this;
        if (m_level) playingSongs = jukebox_link::snapshotSongs(m_level);
        else playingSongs.reset();
        selectOffsetLevel(m_level);
        if (m_fields->suspendedContinuation) {
            auto& voice = *m_fields->suspendedContinuation;
            voice.snapshot.markStopped(monotonicNowNs(), ++nextEpoch);
            voices[0] = std::move(voice);
            m_fields->suspendedContinuation.reset();
        }
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        stopVoices();
        jukebox_link::prepare(level);
        selectOffsetLevel(level);
        activePlayLayer = this;
        m_fields->observedLevel = level;
        if (level) playingSongs = jukebox_link::snapshotSongs(level);
        else playingSongs.reset();
        publish("Preparing", false);
        if (PlayLayer::init(level, dontCreateObjects)) return true;
        if (activePlayLayer == this) leaveLevel();
        return false;
    }

    void startMusic() {
        activateLink();
        PlayLayer::startMusic();
        sampleMusic(this);
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        // A switcher can reuse this layer without a scene-enter or resume callback, so reclaim only
        // the live layer, never one retained by an outgoing scene.
        if (activePlayLayer != this && PlayLayer::get() == this && isRunning()) activateLink();
        if (m_fields->observedLevel != m_level) {
            m_fields->observedLevel = m_level;
            if (m_level) playingSongs = jukebox_link::snapshotSongs(m_level);
            else playingSongs.reset();
            selectOffsetLevel(m_level);
        }
        if (musicSampleDue()) sampleMusic(this);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        PlayLayer::destroyPlayer(player, object);
        sampleMusic(this);
    }

    void resetLevel() {
        m_fields->suspendedContinuation.reset();
        activateLink();
        // A paused restart can reuse channel/sound pointers, so every voice starts over with a new
        // epoch.
        stopVoices();
        PlayLayer::resetLevel();
        sampleMusic(this);
    }

    void pauseGame(bool unfocused) {
        PlayLayer::pauseGame(unfocused);
        sampleMusic(this);
    }

    void resume() {
        activateLink();
        PlayLayer::resume();
        sampleMusic(this);
    }

    void onEnterTransitionDidFinish() {
        PlayLayer::onEnterTransitionDidFinish();
        activateLink();
        sampleMusic(this);
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        sampleMusic(this);
    }

    // GD stops the level's songs in onQuit, then builds the menu before returning, so the stop is
    // sent first. This PlayLayer lives on until GD has torn the level down; GD's music is mirrored
    // from here instead of after that.
    void onQuit() {
        m_fields->quit = true;
        if (activePlayLayer == this) leaveLevel();
        PlayLayer::onQuit();
    }

    void onExit() {
        if (activePlayLayer == this) {
            if (auto found = voices.find(0); found != voices.end() && found->second.continuing)
                m_fields->suspendedContinuation = found->second;
            leaveLevel();
        }
        PlayLayer::onExit();
    }
};

static void prepareOBS(GJGameLevel* level) {
    auto result = jukebox_link::prepare(level, true);
    if (!result.ready && !result.error.empty())
        Notification::create(result.error + "\nOBS plays the game's song.", NotificationIcon::Info)
            ->show();
}

class $modify(SeparateSongInfo, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        selectOffsetLevel(level);
        return true;
    }

    void onPlay(CCObject* sender) {
        selectOffsetLevel(m_level);
        prepareOBS(m_level);
        LevelInfoLayer::onPlay(sender);
        // GD stops the menu song through FMOD here and loads the level before the next sample.
        sampleMusicOutsideLevels();
    }
};

class $modify(SeparateSongPage, LevelPage) {
    bool init(GJGameLevel* level) {
        if (!LevelPage::init(level)) return false;
        selectOffsetLevel(level);
        return true;
    }

    void onPlay(CCObject* sender) {
        selectOffsetLevel(m_level);
        prepareOBS(m_level);
        LevelPage::onPlay(sender);
        sampleMusicOutsideLevels(); // as in LevelInfoLayer::onPlay
    }
};

class $modify(SeparateSongEdit, EditLevelLayer) {
    bool init(GJGameLevel* level) {
        if (!EditLevelLayer::init(level)) return false;
        selectOffsetLevel(level);
        return true;
    }

    void onPlay(CCObject* sender) {
        EditLevelLayer::onPlay(sender);
        sampleMusicOutsideLevels(); // as in LevelInfoLayer::onPlay
    }
};

class $modify(SeparateSongEditor, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        if (!LevelEditorLayer::init(level, noUI)) return false;
        // Start fetching the level's OBS replacement, as playing the level would.
        selectOffsetLevel(level);
        jukebox_link::prepare(level);
        return true;
    }
};

class $modify(SeparateSongLevelSelect, LevelSelectLayer) {
    void selectCurrentOffset() {
        if (!m_scrollLayer || !m_scrollLayer->m_pages || !m_scrollLayer->m_pages->count()) return;
        auto page = static_cast<LevelPage*>(m_scrollLayer->getPage(m_scrollLayer->m_page));
        if (page) selectOffsetLevel(page->m_level);
    }

    bool init(int page) {
        if (!LevelSelectLayer::init(page)) return false;
        selectCurrentOffset();
        return true;
    }

    void scrollLayerMoved(CCPoint position) {
        LevelSelectLayer::scrollLayerMoved(position);
        selectCurrentOffset();
    }
};

class SeparateSongService : public CCObject {
public:
    // A level samples its own music from postUpdate; other PlayLayers are mirrored only after they
    // quit, so a played level's song never reaches OBS in place of its OBS choice.
    static bool outsideLevel(PlayLayer* play) {
        return !play || static_cast<SeparateSongPlay*>(play)->m_fields->quit;
    }

    void poll(float) {
        auto play = PlayLayer::get();
        audio_tap::install();
        jukebox_link::refreshUI();
        if (play && play == activePlayLayer) sampleMusic(play);
        else if (!outsideLevel(play)) publish("Ready", false);
    }

    void sampleMusicEveryFrame(float) {
        auto play = PlayLayer::get();
        if (!musicSampleDue()) return;
        if (outsideLevel(play)) sampleMusicOutsideLevels();
        else sampleMusic(play);
    }
};

$on_mod(Loaded) {
    auto service = new SeparateSongService();
    auto scheduler = CCDirector::get()->getScheduler();
    scheduler->scheduleSelector(schedule_selector(SeparateSongService::poll), service, .1f, false);
    scheduler->scheduleSelector(
        schedule_selector(SeparateSongService::sampleMusicEveryFrame), service, 0.f, false
    );
}

class $modify(SeparateSongMenu, MenuLayer) {
    void onEnter() {
        MenuLayer::onEnter();
        selectOffsetLevel(nullptr);
    }

    bool init() {
        if (!MenuLayer::init()) return false;
        selectOffsetLevel(nullptr);
        publish("Ready", false);
        jukebox_link::showVersionNotice();
        updater::onMainMenu(this);
        return true;
    }
};
