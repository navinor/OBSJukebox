#include "../src/LinkKey.hpp"
#include "../src/LinkPacket.hpp"
#include "../src/ShmLink.hpp"
#include "../src/Socket.hpp"
#include "../src/Utf8.hpp"
#include "Decoder.hpp"
#include "LinkClock.hpp"
#include "PitchShifter.hpp"
#include "UpdateNotice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <obs-module.h>
#include <string>
#include <thread>
#include <util/platform.h>
#include <vector>
#ifdef __APPLE__
    #include <pthread/qos.h>
    #include <sys/event.h>
#endif
#ifdef _WIN32
    #include <windows.h>
    #include <avrt.h>
#endif
#if defined(__linux__)
    #include "LinuxPaths.hpp"
#endif

OBS_DECLARE_MODULE()

MODULE_EXPORT const char* obs_module_description(void) {
    return "OBS Jukebox: Geometry Dash custom song and sound effects";
}

MODULE_EXPORT const char* obs_module_name(void) {
    return "OBS Jukebox";
}

MODULE_EXPORT const char* obs_module_author(void) {
    return "babbur";
}

// Set by the build from mod.json; the fallback covers a bare editor compile.
#ifndef OBS_JUKEBOX_VERSION
    #define OBS_JUKEBOX_VERSION "dev"
#endif

using Clock = std::chrono::steady_clock;

// Asks for the scheduling OBS gives its own audio thread: the output thread and both workers must
// meet 10 ms deadlines. On Windows that is MMCSS's "Audio" task, as in libobs's audio-io.c.
class AudioThreadScheduling {
#ifdef _WIN32
    HANDLE task = nullptr;
#endif

public:
    AudioThreadScheduling() {
#ifdef __APPLE__
        if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) != 0)
            blog(LOG_WARNING, "OBS Jukebox: could not configure audio thread scheduling");
#elif defined(_WIN32)
        DWORD index = 0;
        task = AvSetMmThreadCharacteristicsW(L"Audio", &index);
        if (!task) blog(LOG_WARNING, "OBS Jukebox: could not configure audio thread scheduling");
#endif
    }

    ~AudioThreadScheduling() {
#ifdef _WIN32
        if (task) AvRevertMmThreadCharacteristics(task);
#endif
    }

    AudioThreadScheduling(AudioThreadScheduling const&) = delete;
    AudioThreadScheduling& operator=(AudioThreadScheduling const&) = delete;
};

// A plain sleep wakes on the process's timer ticks, and Windows 11 can leave a minimized OBS on
// 15.6 ms ones despite libobs's 1 ms request, waking late enough to outrun the effects lead.
class BlockTimer {
#ifdef _WIN32
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS
    );
#endif

public:
    BlockTimer() = default;
    BlockTimer(BlockTimer const&) = delete;
    BlockTimer& operator=(BlockTimer const&) = delete;

    ~BlockTimer() {
#ifdef _WIN32
        if (timer) CloseHandle(timer);
#endif
    }

    void sleepUntil(Clock::time_point deadline) {
#ifdef _WIN32
        // The timer counts in 100 ns steps; rounding up, and waiting again if it fires early, means
        // it never returns before the deadline.
        for (auto left = deadline - Clock::now(); timer && left > Clock::duration::zero();
             left = deadline - Clock::now()) {
            LARGE_INTEGER due;
            due.QuadPart =
                -((std::chrono::duration_cast<std::chrono::nanoseconds>(left).count() + 99) / 100);
            if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer, INFINITE) != WAIT_OBJECT_0)
                break;
        }
#endif
        std::this_thread::sleep_until(deadline);
    }
};

struct LinkState {
    SongLinkPacket packet;
    Clock::time_point received{};
    bool connected = false;
};

static bool knownFft(uint16_t fft) {
    return fft == 256 || fft == 512 || fft == 1024 || fft == 2048 || fft == 4096;
}

// A stage the mod observed on the way to the speakers, as FMOD reads its parameters back.
static bool validStage(PitchStage const& stage) {
    return std::isfinite(stage.pitch) && stage.pitch >= .5f && stage.pitch <= 2.f &&
        knownFft(stage.fft) && stage.reserved == 0 && stage.instance != 0;
}

static bool emptyStage(PitchStage const& stage) {
    static PitchStage const zero;
    return !memcmp(&stage, &zero, sizeof(stage));
}

static bool validStages(PitchStage const* stages, uint8_t count) {
    for (unsigned i = 0; i < 8; ++i)
        if (i < count ? !validStage(stages[i]) : !emptyStage(stages[i])) return false;
    return true;
}

// Checks a v7 song packet's size and fields, but not its tag.
static std::optional<SongLinkPacket> parseSongPacket(unsigned char const* data, size_t size) {
    SongLinkPacket p{};
    if (size != sizeof(p)) return std::nullopt;
    memcpy(&p, data, size);
    if (p.version != 7 || memcmp(p.magic, "GDSONG1", 8) != 0 || !p.sessionID) return std::nullopt;
    if (!std::isfinite(p.musicVolume) || p.musicVolume < 0 || p.musicVolume > 1 ||
        !std::isfinite(p.effectsVolume) || p.effectsVolume < 0 || p.effectsVolume > 1 ||
        !std::isfinite(p.position) || p.position < -600 || p.position >= 86400 ||
        !std::isfinite(p.offset) || !std::isfinite(p.rate) || p.rate <= 0 || p.rate > 16 ||
        p.channelID < -1 || p.channelID >= SONG_LINK_MAX_CHANNELS || !std::isfinite(p.triggerGain) ||
        p.triggerGain < 0 || p.triggerGain > 16 || p.fadeCount > 8 || (p.flags & ~15u) ||
        p.stageCount > 8 || p.effectsStageCount > 8 || p.stageReserved[0] || p.stageReserved[1])
        return std::nullopt;
    if (p.channelID < 0 ? (p.flags & 8) != 0 : p.effectsStageCount != 0) return std::nullopt;
    if ((p.flags & 8) && p.stageCount) return std::nullopt;
    if (!validStages(p.stages, p.stageCount) || !validStages(p.effectsStages, p.effectsStageCount))
        return std::nullopt;
    uint64_t previous = 0;
    for (unsigned i = 0; i < p.fadeCount; ++i) {
        auto const& f = p.fades[i];
        if (f.offsetNs < previous || f.offsetNs > SONG_LINK_MAX_FADE_OFFSET_NS ||
            !std::isfinite(f.gain) || f.gain < 0 || f.gain > 16)
            return std::nullopt;
        previous = f.offsetNs;
    }
    if ((p.flags & 4) &&
        (!std::isfinite(p.loopStart) || !std::isfinite(p.loopEnd) || p.loopStart < 0 ||
         p.loopEnd <= p.loopStart || p.loopEnd > 86400))
        return std::nullopt;
    p.status[23] = p.level[95] = p.song[95] = p.path[1023] = 0;
    if (!separate_song::validUtf8(p.path)) return std::nullopt;
    return p;
}

template <class T>
static T readWireField(unsigned char const* data, size_t offset) {
    T value;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

static bool signedEffectsWire(LinkKey const& key, unsigned char const* data, size_t size) {
    constexpr size_t at = offsetof(EffectsPacketV3, tag);
    constexpr size_t after = at + sizeof(EffectsPacketV3::tag);
    link_key::HmacSha256 mac(link_key::cachedPreparedHmac(key));
    mac.update(data, at);
    if (size > after) mac.update(data + after, size - after);
    auto const digest = mac.finish();
    uint8_t difference = 0;
    for (size_t i = 0; i < sizeof(EffectsPacketV3::tag); ++i)
        difference |= digest[i] ^ data[at + i];
    return difference == 0;
}

// Song versions below 7 lack authenticated ordered stages. GDSFX1 and GDSFX2 are unsigned.
// handle() has checked that size >= 8.
static bool fromOlderMod(unsigned char const* data, size_t size) {
    if (!memcmp(data, "GDSFX1\0", 8) || !memcmp(data, "GDSFX2\0", 8)) return true;
    uint32_t version = 0;
    if (size < offsetof(SongLinkPacket, version) + sizeof(version) || memcmp(data, "GDSONG1", 8) != 0)
        return false;
    memcpy(&version, data + offsetof(SongLinkPacket, version), sizeof(version));
    return version < 7;
}

// A GDSONG1 packet above version 7, a GDSFX3 packet above version 3, or a later GDSONG or GDSFX
// magic comes from a mod newer than this plugin. handle() has checked that size >= 8.
static bool fromNewerMod(unsigned char const* data, size_t size) {
    uint32_t version = 0;
    if (!memcmp(data, "GDSONG1", 8)) {
        if (size < offsetof(SongLinkPacket, version) + sizeof(version)) return false;
        memcpy(&version, data + offsetof(SongLinkPacket, version), sizeof(version));
        return version > 7;
    }
    if (!memcmp(data, "GDSFX3\0", 8)) {
        if (size < offsetof(EffectsPacketV3, version) + sizeof(version)) return false;
        memcpy(&version, data + offsetof(EffectsPacketV3, version), sizeof(version));
        return version > 3;
    }
    return (!memcmp(data, "GDSONG", 6) && data[6] > '1' && data[6] <= '9') ||
        (!memcmp(data, "GDSFX", 5) && data[5] > '3' && data[5] <= '9');
}

static bool effectsCurrent(uint64_t timestamp, uint64_t now) {
    return timestamp <= now + 1000000000 && timestamp + 1000000000 >= now;
}

// Time from t to now, or 0 if t is later. Callers read now before taking the lock that guards t, so
// the receiver thread may have stored a later t in between.
static uint64_t since(uint64_t t, uint64_t now) {
    return now > t ? now - t : 0;
}

// OBS takes audio in 20 ms blocks of 960 stereo frames at 48 kHz.
constexpr size_t blockFrames = 960;
constexpr uint32_t blockRate = 48000;
using AudioBlock = std::array<float, blockFrames * 2>;

class Receiver {
    SongSocket sock = BAD_SOCKET;
    std::thread worker;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    LinkState state;

    static constexpr size_t voicePacketLimit = 256;
    static constexpr size_t effectsPacketLimit = 128;

    struct PlaybackRing {
        static constexpr size_t capacity = voicePacketLimit;
        static constexpr size_t mask = capacity - 1;

        struct Storage {
            std::array<SongLinkPacket, capacity> packets;
            std::array<uint64_t, capacity> timestamps;
            std::array<uint64_t, capacity> senderTimestamps;
            std::array<uint8_t, capacity> effectsStageCounts;
        };

        std::unique_ptr<Storage> storage;
        size_t head = 0;
        size_t count = 0;
        uint64_t maxSenderTimestamp = 0;
        size_t stagedCount = 0;

        bool empty() const {
            return count == 0;
        }

        size_t size() const {
            return count;
        }

        void clear() {
            head = 0;
            count = 0;
            maxSenderTimestamp = 0;
            stagedCount = 0;
        }

        bool allocated() const {
            return storage != nullptr;
        }

        void adopt(std::unique_ptr<Storage> buf) {
            if (!storage && buf) storage = std::move(buf);
        }

        SongLinkPacket const& packetAt(size_t i) const {
            return storage->packets[(head + i) & mask];
        }

        uint64_t timestampAt(size_t i) const {
            return storage->timestamps[(head + i) & mask];
        }

        bool findSenderTimestamp(uint64_t senderTs, uint64_t& translatedTs) const {
            if (!count || senderTs > maxSenderTimestamp) return false;
            auto const& senders = storage->senderTimestamps;
            for (size_t i = count; i > 0; --i) {
                size_t const slot = (head + i - 1) & mask;
                if (senders[slot] == senderTs) {
                    translatedTs = storage->timestamps[slot];
                    return true;
                }
            }
            return false;
        }

        size_t upperBound(uint64_t t) const {
            size_t lo = 0, hi = count;
            while (lo < hi) {
                size_t const mid = lo + (hi - lo) / 2;
                if (storage->timestamps[(head + mid) & mask] <= t) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        }

        uint64_t stagedUntilNs() const {
            if (!stagedCount) return 0;
            auto const& stages = storage->effectsStageCounts;
            for (size_t i = count; i > 0; --i) {
                size_t const slot = (head + i - 1) & mask;
                if (stages[slot])
                    return i == count ? UINT64_MAX : storage->timestamps[(head + i) & mask];
            }
            return 0;
        }

        void writeSlot(size_t slot, SongLinkPacket const& p, uint64_t senderTs) {
            storage->packets[slot] = p;
            storage->timestamps[slot] = p.timestamp;
            storage->senderTimestamps[slot] = senderTs;
            storage->effectsStageCounts[slot] = p.effectsStageCount;
        }

        void copySlot(size_t dst, size_t src) {
            storage->packets[dst] = storage->packets[src];
            storage->timestamps[dst] = storage->timestamps[src];
            storage->senderTimestamps[dst] = storage->senderTimestamps[src];
            storage->effectsStageCounts[dst] = storage->effectsStageCounts[src];
        }

        void insert(SongLinkPacket const& p, uint64_t senderTs) {
            if (!storage) storage = std::make_unique<Storage>();
            if (senderTs > maxSenderTimestamp) maxSenderTimestamp = senderTs;
            uint64_t const ts = p.timestamp;
            bool const isStaged = p.effectsStageCount != 0;
            if (!count) {
                head = 0;
                count = 1;
                writeSlot(0, p, senderTs);
                stagedCount = isStaged ? 1 : 0;
                return;
            }
            size_t const tail = (head + count - 1) & mask;
            uint64_t const lastTs = storage->timestamps[tail];
            if (ts > lastTs) {
                if (count == capacity) {
                    if (storage->effectsStageCounts[head]) --stagedCount;
                    writeSlot(head, p, senderTs);
                    head = (head + 1) & mask;
                }
                else {
                    writeSlot((head + count) & mask, p, senderTs);
                    ++count;
                }
                if (isStaged) ++stagedCount;
                return;
            }
            if (ts == lastTs) {
                if (storage->effectsStageCounts[tail]) --stagedCount;
                writeSlot(tail, p, senderTs);
                if (isStaged) ++stagedCount;
                return;
            }
            size_t lo = 0, hi = count - 1;
            while (lo < hi) {
                size_t const mid = lo + (hi - lo) / 2;
                if (storage->timestamps[(head + mid) & mask] < ts) lo = mid + 1;
                else hi = mid;
            }
            size_t const pos = lo;
            size_t const posSlot = (head + pos) & mask;
            if (storage->timestamps[posSlot] == ts) {
                if (storage->effectsStageCounts[posSlot]) --stagedCount;
                writeSlot(posSlot, p, senderTs);
                if (isStaged) ++stagedCount;
                return;
            }
            if (count == capacity) {
                if (pos == 0) return;
                if (storage->effectsStageCounts[head]) --stagedCount;
                if (pos <= capacity / 2) {
                    for (size_t k = 0; k + 1 < pos; ++k)
                        copySlot((head + k) & mask, (head + k + 1) & mask);
                    writeSlot((head + pos - 1) & mask, p, senderTs);
                }
                else {
                    for (size_t k = capacity; k > pos; --k)
                        copySlot((head + k) & mask, (head + k - 1) & mask);
                    writeSlot(posSlot, p, senderTs);
                    head = (head + 1) & mask;
                }
                if (isStaged) ++stagedCount;
                return;
            }
            if (pos < count - pos) {
                head = (head - 1) & mask;
                for (size_t k = 0; k < pos; ++k)
                    copySlot((head + k) & mask, (head + k + 1) & mask);
                writeSlot((head + pos) & mask, p, senderTs);
            }
            else {
                for (size_t k = count; k > pos; --k)
                    copySlot((head + k) & mask, (head + k - 1) & mask);
                writeSlot(posSlot, p, senderTs);
            }
            ++count;
            if (isStaged) ++stagedCount;
        }
    };

    struct EffectsRing {
        static constexpr size_t capacity = effectsPacketLimit;
        static constexpr size_t mask = capacity - 1;

        struct Storage {
            std::array<EffectsPacket, capacity> packets;
            std::array<uint64_t, capacity> timestamps;
        };

        std::unique_ptr<Storage> storage = std::make_unique<Storage>();
        size_t head = 0;
        size_t count = 0;

        bool empty() const {
            return count == 0;
        }

        size_t size() const {
            return count;
        }

        void clear() {
            head = 0;
            count = 0;
        }

        EffectsPacket const& packetAt(size_t i) const {
            return storage->packets[(head + i) & mask];
        }

        size_t lowerBound(uint64_t t) const {
            size_t lo = 0, hi = count;
            while (lo < hi) {
                size_t const mid = lo + (hi - lo) / 2;
                if (storage->timestamps[(head + mid) & mask] < t) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        }

        size_t upperBound(uint64_t t) const {
            size_t lo = 0, hi = count;
            while (lo < hi) {
                size_t const mid = lo + (hi - lo) / 2;
                if (storage->timestamps[(head + mid) & mask] <= t) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        }

        void writeSlot(
            size_t slot, uint32_t sequence, uint32_t sampleRate, uint32_t frames,
            uint64_t timestamp, uint32_t stream, unsigned char const* sampleBytes
        ) {
            auto& dst = storage->packets[slot];
            dst.sequence = sequence;
            dst.sampleRate = sampleRate;
            dst.frames = frames;
            dst.timestamp = timestamp;
            dst.stream = stream;
            std::memcpy(dst.samples, sampleBytes, frames * 2 * sizeof(float));
            storage->timestamps[slot] = timestamp;
        }

        void copySlot(size_t dst, size_t src) {
            storage->packets[dst] = storage->packets[src];
            storage->timestamps[dst] = storage->timestamps[src];
        }

        void insertFromWire(
            uint32_t sequence, uint32_t sampleRate, uint32_t frames, uint64_t timestamp,
            uint32_t stream, unsigned char const* sampleBytes
        ) {
            if (!count) {
                head = 0;
                count = 1;
                writeSlot(0, sequence, sampleRate, frames, timestamp, stream, sampleBytes);
                return;
            }
            size_t const tail = (head + count - 1) & mask;
            uint64_t const lastTs = storage->timestamps[tail];
            if (timestamp > lastTs) {
                if (count == capacity) {
                    writeSlot(head, sequence, sampleRate, frames, timestamp, stream, sampleBytes);
                    head = (head + 1) & mask;
                }
                else {
                    writeSlot(
                        (head + count) & mask, sequence, sampleRate, frames, timestamp, stream, sampleBytes
                    );
                    ++count;
                }
                return;
            }
            if (timestamp == lastTs) return;
            size_t pos = count - 1;
            while (pos > 0 && storage->timestamps[(head + pos - 1) & mask] >= timestamp)
                --pos;
            if (storage->timestamps[(head + pos) & mask] == timestamp) return;
            if (count == capacity) {
                if (pos == 0) return;
                if (pos <= capacity / 2) {
                    for (size_t k = 0; k + 1 < pos; ++k)
                        copySlot((head + k) & mask, (head + k + 1) & mask);
                    writeSlot(
                        (head + pos - 1) & mask, sequence, sampleRate, frames, timestamp, stream, sampleBytes
                    );
                }
                else {
                    for (size_t k = capacity; k > pos; --k)
                        copySlot((head + k) & mask, (head + k - 1) & mask);
                    writeSlot(
                        (head + pos) & mask, sequence, sampleRate, frames, timestamp, stream, sampleBytes
                    );
                    head = (head + 1) & mask;
                }
                return;
            }
            if (pos < count - pos) {
                head = (head - 1) & mask;
                for (size_t k = 0; k < pos; ++k)
                    copySlot((head + k) & mask, (head + k + 1) & mask);
                writeSlot(
                    (head + pos) & mask, sequence, sampleRate, frames, timestamp, stream, sampleBytes
                );
            }
            else {
                for (size_t k = count; k > pos; --k)
                    copySlot((head + k) & mask, (head + k - 1) & mask);
                writeSlot(
                    (head + pos) & mask, sequence, sampleRate, frames, timestamp, stream, sampleBytes
                );
            }
            ++count;
        }
    };

    std::array<PlaybackRing, SONG_LINK_MAX_CHANNELS + 1> playback;
    EffectsRing effects;
    std::deque<EffectsPacket> pendingEffects;
    std::atomic<bool> globalNonEmpty{false};
    std::atomic<uint64_t> globalStagedUntilNs{0};
    std::atomic<bool> hasEffectsPackets{false};
    std::mutex outputWakeMutex;
    std::condition_variable outputWakeCv;
    std::atomic<uint32_t> outputSleepers{0};
    separate_song::shm::ShmConsumer shm;
    bool sessionIsShm = false;
#ifdef _WIN32
    HANDLE stopEvent = nullptr;
    WSAEVENT udpEvent = WSA_INVALID_EVENT;
#elif defined(__APPLE__)
    int kq = -1;
    int stopPipe[2]{-1, -1};
#else
    int stopPipe[2]{-1, -1};
#endif
    LinkClock clock;
    uint64_t session = 0, lastProbe = 0, lastSongReceived = 0, lastOldModPacket = 0,
             lastNewModPacket = 0, lastUnverifiedPacket = 0, lastLoggedOld = 0, lastLoggedNew = 0,
             lastLoggedUnverified = 0;
    std::array<uint64_t, 2> lastEffectsReceived{};
    std::array<uint16_t, 2> effectsPort{};
    static constexpr uint64_t sessionTimeoutNs = 2000000000ULL;
    // Clock probes follow one adopted game. Five minutes without a signed song packet from that
    // game means it is gone, so the probes stop instead of knocking on the dead port forever.
    static constexpr uint64_t probeTimeoutNs = 300000000000ULL;
    // Observed problems repeat their support hint at most this often, so a mod that goes stale
    // again after hours still gets its line. The status reads use the packet stamps, not these.
    static constexpr uint64_t logRepeatNs = 600000000000ULL;
    static constexpr size_t probeLimit = 8;
    std::deque<uint64_t> probes;
    sockaddr_in peer{};
    static constexpr size_t pendingSongLimit = 256;
    std::deque<SongLinkPacket> pending;
    FILE* reference = nullptr;
    // Only the receiver thread touches these. The followed game signs with sessionKey; keyFileKeys
    // are the keys in the mod's key files, read again at most once a second when no known key fits.
    LinkKey sessionKey{};
    std::vector<LinkKey> keyFileKeys;
    uint64_t keysRead = 0;
#if defined(__linux__)
    LinuxPaths paths;
#endif
    std::vector<std::filesystem::path> keyFiles() const {
#if defined(__linux__)
        if (auto file = linkKeyFile(); !file.empty()) return {file};
        return paths.keyFiles();
#else
        return {linkKeyFile()};
#endif
    }

    std::optional<LinkKey> signingKey(SongLinkPacket const& p, uint64_t now) {
        auto known = [&]() -> std::optional<LinkKey> {
            if (session && signedWith(sessionKey, p)) return sessionKey;
            for (auto const& key : keyFileKeys)
                if (signedWith(key, p)) return key;
            return std::nullopt;
        };
        if (auto key = known()) return key;
        if (keysRead && now - keysRead < 1000000000) return std::nullopt;
        keysRead = now;
        keyFileKeys.clear();
        for (auto const& file : keyFiles())
            if (auto key = readLinkKey(file)) keyFileKeys.push_back(*key);
        return known();
    }

    void queueEffects(EffectsPacket const& effect) {
        effects.insertFromWire(
            effect.sequence,
            effect.sampleRate,
            effect.frames,
            effect.timestamp,
            effect.stream,
            reinterpret_cast<unsigned char const*>(effect.samples)
        );
        hasEffectsPackets.store(!effects.empty(), std::memory_order_release);
    }

    void clearTimeline() {
        for (auto& voice : playback)
            voice.clear();
        effects.clear();
        state.connected = false;
        globalNonEmpty.store(false, std::memory_order_release);
        globalStagedUntilNs.store(0, std::memory_order_release);
        hasEffectsPackets.store(false, std::memory_order_release);
    }

    void resetSession(uint64_t id, bool fromShm = false) {
        session = id;
        sessionIsShm = fromShm;
        if (fromShm) clock.setIdentity();
        else clock.reset();
        pending.clear();
        pendingEffects.clear();
        probes.clear();
        lastProbe = 0;
        effectsPort.fill(0);
        lastEffectsReceived.fill(0);
        clearTimeline();
    }

    // The effects tap uses its own socket. Pin its port independently and permit a replacement
    // tap only after the previous one is stale.
    bool pinEffectsPort(unsigned stream, uint16_t port, uint64_t now) {
        if (effectsPort[stream] && effectsPort[stream] != port &&
            now - lastEffectsReceived[stream] <= sessionTimeoutNs)
            return false;
        effectsPort[stream] = port;
        lastEffectsReceived[stream] = now;
        return true;
    }

    void accept(SongLinkPacket p, uint64_t now) {
        auto const senderTimestamp = p.timestamp;
        auto& voice = playback[p.channelID + 1];
        // Keep a sampled state's timeline position stable even if its pause/stop update arrives
        // after a clock correction. Translated timestamps alone cannot identify the same sample.
        uint64_t existingTimestamp = 0;
        if (voice.findSenderTimestamp(senderTimestamp, existingTimestamp))
            p.timestamp = existingTimestamp;
        else if (!clock.translate(p.timestamp)) return;
        if (p.timestamp > now + 100000000 || p.timestamp + 1000000000 < now) return;
        // FMOD's sampled position time can repeat within a mixer block. A later packet at
        // that time may pause/stop the voice or change its gain; it is not necessarily a duplicate.
        voice.insert(p, senderTimestamp);
        if (p.channelID == -1) {
            globalNonEmpty.store(!voice.empty(), std::memory_order_release);
            globalStagedUntilNs.store(voice.stagedUntilNs(), std::memory_order_release);
        }
        if (!state.connected || p.timestamp >= state.packet.timestamp)
            state = {p, Clock::now(), true};
    }

    // A repeated support hint is due once every logRepeatNs. A zero stamp means it never logged;
    // now counts from boot, so only compare intervals after a first log.
    bool logDue(uint64_t& stamp, uint64_t now) {
        if (stamp && now - stamp < logRepeatNs) return false;
        stamp = now;
        return true;
    }

    void probe(uint64_t now) {
        if (sessionIsShm || !session || !lastSongReceived || now - lastProbe < 250000000 ||
            now - lastSongReceived > probeTimeoutNs)
            return;
        ClockSyncPacket p;
        p.sessionID = session;
        p.t1 = now;
        signPacket(sessionKey, p);
        probes.push_back(now);
        while (probes.size() > probeLimit)
            probes.pop_front();
        lastProbe = now;
        if (sock == BAD_SOCKET) return;
        sendto(
            sock,
            reinterpret_cast<char const*>(&p),
            sizeof(p),
            0,
            reinterpret_cast<sockaddr*>(&peer),
            sizeof(peer)
        );
    }

    int waitTimeoutMs(uint64_t now) const {
        if (sessionIsShm || sock == BAD_SOCKET || !session || !lastSongReceived ||
            now - lastSongReceived > probeTimeoutNs)
            return -1;
        uint64_t const nextAt = lastProbe ? lastProbe + 250000000ULL : now;
        if (now >= nextAt) return 1;
        uint64_t const remaining = (nextAt - now + 999999ULL) / 1000000ULL;
        return int(std::clamp<uint64_t>(remaining, 1, 250));
    }

    void noteHeard(uint64_t now) {
        lastHeard.store(now, std::memory_order_seq_cst);
        if (outputSleepers.load(std::memory_order_seq_cst) != 0) wakeOutput();
    }

    void handle(unsigned char const* data, size_t size, sockaddr_in const& from, uint64_t now) {
        if (size < 8) return;
        noteHeard(now);
        if (!memcmp(data, "GDCLK1\0", 8)) handleClockReply(data, size, from, now);
        else if (fromOlderMod(data, size)) {
            std::lock_guard lock(mutex);
            if (logDue(lastLoggedOld, now))
                blog(
                    LOG_WARNING,
                    "[OBS Jukebox] Ignoring packets from an outdated OBS Jukebox mod; update the "
                    "mod in Geometry Dash"
                );
            lastOldModPacket = now;
        }
        else if (fromNewerMod(data, size)) {
            std::lock_guard lock(mutex);
            if (logDue(lastLoggedNew, now))
                blog(
                    LOG_WARNING,
                    "[OBS Jukebox] Ignoring packets from a newer OBS Jukebox mod; update the OBS "
                    "plugin"
                );
            lastNewModPacket = now;
        }
        else if (!memcmp(data, "GDSFX", 5)) {
            handleEffects(data, size, from, now);
        }
        else if (auto song = parseSongPacket(data, size)) {
            if (auto key = signingKey(*song, now)) {
                handleSong(*song, *key, from, now);
                return;
            }
            std::lock_guard lock(mutex);
            if (logDue(lastLoggedUnverified, now))
                blog(
                    LOG_WARNING,
                    "[OBS Jukebox] Ignoring song packets not signed with this user's OBS Jukebox "
                    "link key"
                );
            lastUnverifiedPacket = now;
        }
    }

    void handleClockReply(unsigned char const* data, size_t size, sockaddr_in const& from, uint64_t now) {
        if (sessionIsShm || size != sizeof(ClockSyncPacket)) return;
        ClockSyncPacket p;
        memcpy(&p, data, sizeof(p));
        auto found = std::find(probes.begin(), probes.end(), p.t1);
        if (p.version != 2 || p.kind != 2 || p.sessionID != session || found == probes.end() ||
            from.sin_port != peer.sin_port || !signedWith(sessionKey, p))
            return;
        probes.erase(found);
        bool changed = false;
        std::vector<std::pair<int, std::unique_ptr<PlaybackRing::Storage>>> preallocs;
        for (auto const& waiting : pending) {
            int const idx = waiting.channelID + 1;
            if (!playback[idx].allocated() &&
                std::none_of(preallocs.begin(), preallocs.end(), [&](auto const& entry) {
                    return entry.first == idx;
                }))
                preallocs.emplace_back(idx, std::make_unique<PlaybackRing::Storage>());
        }
        std::lock_guard lock(mutex);
        for (auto& [idx, buf] : preallocs)
            playback[idx].adopt(std::move(buf));
        if (!clock.observe(p, now, changed)) return;
        if (changed) clearTimeline();
        for (auto& waiting : pending)
            accept(waiting, now);
        pending.clear();
        for (auto waiting : pendingEffects)
            if (clock.translate(waiting.timestamp) && effectsCurrent(waiting.timestamp, now))
                queueEffects(waiting);
        pendingEffects.clear();
    }

    void handleEffects(unsigned char const* data, size_t size, sockaddr_in const& from, uint64_t now) {
        constexpr size_t header = offsetof(EffectsPacketV3, samples);
        if (size < header || size > sizeof(EffectsPacketV3) || memcmp(data, "GDSFX3\0", 8) != 0)
            return;
        auto const version = readWireField<uint32_t>(data, offsetof(EffectsPacketV3, version));
        auto const frames = readWireField<uint32_t>(data, offsetof(EffectsPacketV3, frames));
        if (version != 3 || frames < 1 || frames > 512 || size != header + frames * 2 * sizeof(float))
            return;
        auto const sampleRate = readWireField<uint32_t>(data, offsetof(EffectsPacketV3, sampleRate));
        auto const stream = readWireField<uint32_t>(data, offsetof(EffectsPacketV3, stream));
        if (sampleRate < 8000 || sampleRate > 192000 || stream > 1) return;
#ifndef OBS_JUKEBOX_QA
        if (stream != 0) return;
#endif
        // Checked before taking the lock that OBS's audio thread also takes: a packet for another
        // session costs no HMAC over its 4 KB.
        auto const packetSession =
            readWireField<uint64_t>(data, offsetof(EffectsPacketV3, sessionID));
        if (!session || sessionIsShm || packetSession != session ||
            !signedEffectsWire(sessionKey, data, size))
            return;
        unsigned char const* sampleBytes = data + header;
        for (unsigned i = 0; i < frames * 2; ++i) {
            float sample;
            std::memcpy(&sample, sampleBytes + i * sizeof(float), sizeof(float));
            if (!std::isfinite(sample)) return;
        }
        auto const sequence = readWireField<uint32_t>(data, offsetof(EffectsPacketV3, sequence));
        auto timestamp = readWireField<uint64_t>(data, offsetof(EffectsPacketV3, timestamp));
        std::lock_guard lock(mutex);
        if (!pinEffectsPort(stream, from.sin_port, now)) return;
        if (!clock.valid()) {
            if (stream == 0) {
                auto& dst = pendingEffects.emplace_back();
                dst.sequence = sequence;
                dst.sampleRate = sampleRate;
                dst.frames = frames;
                dst.timestamp = timestamp;
                dst.stream = stream;
                std::memcpy(dst.samples, sampleBytes, frames * 2 * sizeof(float));
                while (pendingEffects.size() > effectsPacketLimit)
                    pendingEffects.pop_front();
            }
            return;
        }
        if (!clock.translate(timestamp) || !effectsCurrent(timestamp, now)) return;
        if (stream == 1) {
            if (reference) {
                EffectsPacket ref{};
                ref.sequence = sequence;
                ref.sampleRate = sampleRate;
                ref.frames = frames;
                ref.timestamp = timestamp;
                ref.stream = stream;
                std::memcpy(ref.samples, sampleBytes, frames * 2 * sizeof(float));
                std::fwrite(&ref, sizeof(ref), 1, reference);
                std::fflush(reference);
            }
            return;
        }
        effects.insertFromWire(sequence, sampleRate, frames, timestamp, stream, sampleBytes);
        hasEffectsPackets.store(!effects.empty(), std::memory_order_release);
    }

    void handleSong(SongLinkPacket const& p, LinkKey const& key, sockaddr_in const& from, uint64_t now) {
        std::unique_ptr<PlaybackRing::Storage> prealloc;
        if (!playback[p.channelID + 1].allocated())
            prealloc = std::make_unique<PlaybackRing::Storage>();
        std::lock_guard lock(mutex);
        if (prealloc) playback[p.channelID + 1].adopt(std::move(prealloc));
        if (session != p.sessionID || sessionIsShm || from.sin_port != peer.sin_port ||
            key != sessionKey) {
            if (lastSongReceived && now - lastSongReceived <= sessionTimeoutNs) return;
            blog(
                LOG_INFO,
                "[OBS Jukebox] Adopting game session %llu",
                static_cast<unsigned long long>(p.sessionID)
            );
            resetSession(p.sessionID, false);
            sessionKey = key;
            peer = from;
        }
        lastSongReceived = now;
        if (!clock.valid()) {
            pending.push_back(p);
            while (pending.size() > pendingSongLimit)
                pending.pop_front();
            probe(now);
            return;
        }
        accept(p, now);
    }

    void handleShmSong(SongLinkPacket const& raw, uint64_t now) {
        auto song = parseSongPacket(reinterpret_cast<unsigned char const*>(&raw), sizeof(raw));
        if (!song) return;
        noteHeard(now);
        std::unique_ptr<PlaybackRing::Storage> prealloc;
        if (!playback[song->channelID + 1].allocated())
            prealloc = std::make_unique<PlaybackRing::Storage>();
        std::vector<std::pair<int, std::unique_ptr<PlaybackRing::Storage>>> pendingPreallocs;
        if (!sessionIsShm && session == song->sessionID) {
            for (auto const& waiting : pending) {
                int const idx = waiting.channelID + 1;
                if (idx != song->channelID + 1 && !playback[idx].allocated() &&
                    std::none_of(
                        pendingPreallocs.begin(), pendingPreallocs.end(), [&](auto const& entry) {
                            return entry.first == idx;
                        }
                    ))
                    pendingPreallocs.emplace_back(idx, std::make_unique<PlaybackRing::Storage>());
            }
        }
        std::lock_guard lock(mutex);
        if (prealloc) playback[song->channelID + 1].adopt(std::move(prealloc));
        for (auto& [idx, buf] : pendingPreallocs)
            playback[idx].adopt(std::move(buf));
        if (session != song->sessionID) {
            if (lastSongReceived && now - lastSongReceived <= sessionTimeoutNs) return;
            blog(
                LOG_INFO,
                "[OBS Jukebox] Adopting game session %llu",
                static_cast<unsigned long long>(song->sessionID)
            );
            resetSession(song->sessionID, true);
        }
        else if (!sessionIsShm) {
            sessionIsShm = true;
            clock.setIdentity();
            for (auto& waiting : pending)
                accept(waiting, now);
            pending.clear();
            for (auto waiting : pendingEffects)
                if (clock.translate(waiting.timestamp) && effectsCurrent(waiting.timestamp, now))
                    queueEffects(waiting);
            pendingEffects.clear();
        }
        lastSongReceived = now;
        accept(*song, now);
    }

    void handleShmEffects(separate_song::shm::ShmEffectsPayload const& e, uint64_t now) {
        if (e.frames < 1 || e.frames > 512 || e.sampleRate < 8000 || e.sampleRate > 192000 ||
            e.stream > 1)
            return;
#ifndef OBS_JUKEBOX_QA
        if (e.stream != 0) return;
#endif
        if (!session || !sessionIsShm || e.sessionID != session) return;
        for (unsigned i = 0; i < e.frames * 2; ++i)
            if (!std::isfinite(e.samples[i])) return;
        if (!effectsCurrent(e.timestamp, now)) return;
        noteHeard(now);
        std::lock_guard lock(mutex);
        lastEffectsReceived[e.stream] = now;
        if (e.stream == 1) {
            if (reference) {
                EffectsPacket ref{};
                ref.sequence = e.sequence;
                ref.sampleRate = e.sampleRate;
                ref.frames = e.frames;
                ref.timestamp = e.timestamp;
                ref.stream = e.stream;
                std::memcpy(ref.samples, e.samples, e.frames * 2 * sizeof(float));
                std::fwrite(&ref, sizeof(ref), 1, reference);
                std::fflush(reference);
            }
            return;
        }
        effects.insertFromWire(
            e.sequence,
            e.sampleRate,
            e.frames,
            e.timestamp,
            e.stream,
            reinterpret_cast<unsigned char const*>(e.samples)
        );
        hasEffectsPackets.store(!effects.empty(), std::memory_order_release);
    }

    void drainShm() {
        if (!shm.ready()) return;
        uint32_t const version = shm.protocolVersion();
        if (version > separate_song::shm::SHM_PROTOCOL_VERSION) {
            uint64_t const now = os_gettime_ns();
            noteHeard(now);
            std::lock_guard lock(mutex);
            if (logDue(lastLoggedNew, now))
                blog(
                    LOG_WARNING,
                    "[OBS Jukebox] Ignoring packets from a newer OBS Jukebox mod; update the OBS "
                    "plugin"
                );
            lastNewModPacket = now;
            shm.skipPending();
            return;
        }
        SongLinkPacket song{};
        bool anySong = false;
        while (shm.popSong(song)) {
            handleShmSong(song, os_gettime_ns());
            anySong = true;
        }
        if (anySong) shm.acknowledgeSongs();
        separate_song::shm::ShmEffectsPayload effect{};
        while (shm.popEffects(effect))
            handleShmEffects(effect, os_gettime_ns());
    }

    void drainUdp(std::array<unsigned char, sizeof(EffectsPacketV3) + 1>& buffer) {
        if (sock == BAD_SOCKET) return;
        for (;;) {
            sockaddr_in from{};
#ifdef _WIN32
            int length = sizeof(from);
#else
            socklen_t length = sizeof(from);
#endif
            auto const size = recvfrom(
                sock,
                reinterpret_cast<char*>(buffer.data()),
                static_cast<int>(buffer.size()),
                0,
                reinterpret_cast<sockaddr*>(&from),
                &length
            );
            if (size <= 0) break;
            if (from.sin_addr.s_addr == htonl(INADDR_LOOPBACK))
                handle(buffer.data(), size_t(size), from, os_gettime_ns());
        }
    }

public:
#ifdef OBS_JUKEBOX_QA
    // The audio tests run a receiver without its socket or thread, feeding packets on simulated
    // time; the benchmark times its packet handling and its thread.
    friend struct Simulation;
    friend struct BenchAccess;

    struct Offline {};

    explicit Receiver(Offline) {}
#endif
    Receiver() {
        if (socketsReady()) {
            sock = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(receiverPort()));
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (sock == BAD_SOCKET ||
                bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                if (sock != BAD_SOCKET) closeSocket(sock);
                sock = BAD_SOCKET;
            }
            else {
                nonblocking(sock);
                // Probes go to the mod's port, which dies when GD exits; don't surface that as an
                // error.
                ignoreConnReset(sock);
                int receiveBuffer = 1024 * 1024;
                setsockopt(
                    sock,
                    SOL_SOCKET,
                    SO_RCVBUF,
                    reinterpret_cast<char const*>(&receiveBuffer),
                    sizeof(receiveBuffer)
                );
            }
        }
        if (sock != BAD_SOCKET) shm.open(receiverPort());
        if (!shm.ready() && sock == BAD_SOCKET) {
            blog(LOG_ERROR, "[OBS Jukebox] Could not bind local game link on port %d", receiverPort());
            return;
        }
#ifdef OBS_JUKEBOX_QA
        if (auto path = std::getenv("SEPARATE_SONG_REFERENCE_FILE"))
            reference = std::fopen(path, "wb");
#endif
#ifdef _WIN32
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (sock != BAD_SOCKET) {
            udpEvent = WSACreateEvent();
            if (udpEvent != WSA_INVALID_EVENT && WSAEventSelect(sock, udpEvent, FD_READ) != 0) {
                WSACloseEvent(udpEvent);
                udpEvent = WSA_INVALID_EVENT;
            }
        }
#else
        if (::pipe(stopPipe) == 0) {
            for (int fd : stopPipe) {
                ::fcntl(fd, F_SETFL, O_NONBLOCK);
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            }
        }
    #ifdef __APPLE__
        kq = ::kqueue();
        if (kq >= 0) {
            ::fcntl(kq, F_SETFD, FD_CLOEXEC);
            struct kevent changes[3]{};
            int n = 0;
            if (stopPipe[0] >= 0)
                EV_SET(&changes[n++], stopPipe[0], EVFILT_READ, EV_ADD, 0, 0, nullptr);
            if (sock != BAD_SOCKET) EV_SET(&changes[n++], sock, EVFILT_READ, EV_ADD, 0, 0, nullptr);
            if (shm.ready() && shm.doorbellHandle() >= 0)
                EV_SET(&changes[n++], shm.doorbellHandle(), EVFILT_READ, EV_ADD, 0, 0, nullptr);
            if (n > 0) (void)::kevent(kq, changes, n, nullptr, 0, nullptr);
        }
    #endif
#endif
        worker = std::thread([this] {
            std::array<unsigned char, sizeof(EffectsPacketV3) + 1> buffer;
            while (!stop.load(std::memory_order_acquire)) {
#ifdef __APPLE__
                if (shm.ready()) shm.drainDoorbell();
#endif
                drainShm();
                drainUdp(buffer);
                auto const now = os_gettime_ns();
                probe(now);
                if (stop.load(std::memory_order_acquire)) break;
                if (shm.ready()) {
                    shm.markSleeping();
                    if (shm.hasPending()) {
                        shm.clearSleeping();
                        continue;
                    }
                }
                int ms = waitTimeoutMs(now);
#ifdef _WIN32
                if (!stopEvent && (ms < 0 || ms > 50)) ms = 50;
                HANDLE handles[3];
                DWORD count = 0;
                if (stopEvent) handles[count++] = stopEvent;
                if (shm.ready() && shm.wakeHandle()) handles[count++] = shm.wakeHandle();
                if (udpEvent != WSA_INVALID_EVENT) handles[count++] = udpEvent;
                if (count > 0)
                    WaitForMultipleObjects(count, handles, FALSE, ms < 0 ? INFINITE : DWORD(ms));
                else std::this_thread::sleep_for(std::chrono::milliseconds(ms < 0 ? 50 : ms));
                if (shm.ready()) shm.clearSleeping();
                if (udpEvent != WSA_INVALID_EVENT) {
                    WSANETWORKEVENTS events{};
                    WSAEnumNetworkEvents(sock, udpEvent, &events);
                }
#elif defined(__APPLE__)
                if (stopPipe[0] < 0 && (ms < 0 || ms > 50)) ms = 50;
                if (kq >= 0) {
                    struct kevent readyEvents[4];
                    timespec ts{};
                    timespec const* timeout = nullptr;
                    if (ms >= 0) {
                        ts.tv_sec = ms / 1000;
                        ts.tv_nsec = (ms % 1000) * 1000000L;
                        timeout = &ts;
                    }
                    (void)::kevent(kq, nullptr, 0, readyEvents, 4, timeout);
                }
                else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms < 0 ? 50 : ms));
                }
                if (shm.ready()) shm.clearSleeping();
#else
                if (stopPipe[0] < 0 && (ms < 0 || ms > 50)) ms = 50;
                pollfd fds[2]{};
                nfds_t count = 0;
                if (stopPipe[0] >= 0) fds[count++] = {stopPipe[0], POLLIN, 0};
                if (sock != BAD_SOCKET) fds[count++] = {sock, POLLIN, 0};
                if (count > 0) (void)::poll(fds, count, ms);
                else std::this_thread::sleep_for(std::chrono::milliseconds(ms < 0 ? 50 : ms));
#endif
            }
        });
    }

    ~Receiver() {
        stop.store(true, std::memory_order_release);
#ifdef _WIN32
        if (stopEvent) SetEvent(stopEvent);
#else
        if (stopPipe[1] >= 0) {
            uint8_t byte = 1;
            [[maybe_unused]] auto written = ::write(stopPipe[1], &byte, 1);
        }
#endif
        if (worker.joinable()) worker.join();
        if (reference) std::fclose(reference);
        shm.close();
#ifdef _WIN32
        if (udpEvent != WSA_INVALID_EVENT) WSACloseEvent(udpEvent);
        if (stopEvent) CloseHandle(stopEvent);
#else
    #ifdef __APPLE__
        if (kq >= 0) ::close(kq);
    #endif
        if (stopPipe[0] >= 0) ::close(stopPipe[0]);
        if (stopPipe[1] >= 0) ::close(stopPipe[1]);
#endif
        if (sock != BAD_SOCKET) closeSocket(sock);
    }

    bool available() const {
        return shm.ready() || sock != BAD_SOCKET;
    }

    std::atomic<uint64_t> lastHeard{0};

    void wakeOutput() {
        { std::lock_guard lock(outputWakeMutex); }
        outputWakeCv.notify_all();
    }

    template <class WakeCondition>
    void waitOutputIdle(std::chrono::milliseconds timeout, WakeCondition wakeCondition) {
        outputSleepers.fetch_add(1, std::memory_order_seq_cst);
        {
            std::unique_lock lock(outputWakeMutex);
            outputWakeCv.wait_for(lock, timeout, wakeCondition);
        }
        outputSleepers.fetch_sub(1, std::memory_order_release);
    }

    bool oldModSending(uint64_t now) {
        std::lock_guard lock(mutex);
        return lastOldModPacket && since(lastOldModPacket, now) <= sessionTimeoutNs;
    }

    bool newModSending(uint64_t now) {
        std::lock_guard lock(mutex);
        return lastNewModPacket && since(lastNewModPacket, now) <= sessionTimeoutNs;
    }

    bool unverifiedSending(uint64_t now) {
        std::lock_guard lock(mutex);
        return lastUnverifiedPacket && since(lastUnverifiedPacket, now) <= sessionTimeoutNs;
    }

    // GD's main thread sends song packets and FMOD's mixer sends effects. Effects that keep
    // arriving after song packets stop mean the main thread is stalled while the game plays music.
    bool mainThreadStalled(uint64_t now) {
        std::lock_guard lock(mutex);
        return lastSongReceived && lastEffectsReceived[0] &&
            since(lastEffectsReceived[0], now) < 100000000 &&
            since(lastSongReceived, now) > 200000000;
    }

    LinkState get() {
        std::lock_guard lock(mutex);
        return state;
    }

    std::vector<int> getChannels() {
        std::vector<int> ids;
        getChannels(ids);
        return ids;
    }

    void getChannels(std::vector<int>& ids) {
        std::lock_guard lock(mutex);
        ids.clear();
        for (int i = 0; i <= SONG_LINK_MAX_CHANNELS; ++i)
            if (!playback[i].empty()) ids.push_back(i - 1);
    }

    bool globalPacketFrom(uint64_t start, bool staged) const {
        if (!staged) return globalNonEmpty.load(std::memory_order_acquire);
        auto const until = globalStagedUntilNs.load(std::memory_order_acquire);
        return until == UINT64_MAX || start < until;
    }

    std::vector<SongLinkPacket> playbackWindow(uint64_t start, uint64_t end, int channel = 0) {
        std::vector<SongLinkPacket> window;
        playbackWindow(start, end, channel, window);
        return window;
    }

    void playbackWindow(uint64_t start, uint64_t end, int channel, std::vector<SongLinkPacket>& window) {
        std::lock_guard lock(mutex);
        window.clear();
        window.emplace_back().channelID = channel;
        if (channel < -1 || channel >= SONG_LINK_MAX_CHANNELS) return;
        auto const& voice = playback[channel + 1];
        if (voice.empty()) return;
        size_t next = voice.upperBound(start);
        if (next > 0) window.front() = voice.packetAt(next - 1);
        for (; next < voice.size() && voice.timestampAt(next) < end; ++next)
            window.push_back(voice.packetAt(next));
    }

    // A packet runs until the next packet in sequence, its last sample blending into that packet's
    // first, so seams sound like any other pair of samples and sub-sample gaps from the tap vanish.
    void mixEffects(float* output, size_t frames, uint64_t start, float gain) {
        if (gain == 0.f || !frames || !hasEffectsPackets.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex);
        if (effects.empty()) return;
        constexpr uint64_t maxPacketSpanNs = 65000000ULL;
        uint64_t const minStart = start > maxPacketSpanNs ? start - maxPacketSpanNs : 0;
        uint64_t const blockEndNs = start + uint64_t(frames) * 1000000000ULL / blockRate + 2;
        size_t const beginIdx = effects.lowerBound(minStart);
        size_t const endIdx = effects.upperBound(blockEndNs);
        for (size_t idx = beginIdx; idx < endIdx; ++idx) {
            auto const& p = effects.packetAt(idx);
            double const duration = double(p.frames) / p.sampleRate;
            EffectsPacket const* next = nullptr;
            // Only join adjacent audio: sequence numbers cannot tell a mixer stall from
            // uninterrupted capture. Two source samples cover tap, clock slew and rounding.
            if (idx + 1 < effects.size()) {
                auto const& after = effects.packetAt(idx + 1);
                if (after.sampleRate == p.sampleRate && after.sequence == p.sequence + 1 &&
                    after.timestamp > p.timestamp &&
                    std::abs((double(after.timestamp) - double(p.timestamp)) / 1e9 - duration) <=
                        2.0 / p.sampleRate)
                    next = &after;
            }
            int64_t const startDiffNs = int64_t(start) - int64_t(p.timestamp);
            int64_t const startDiffThirdNs = startDiffNs * 3;
            constexpr int64_t frameThirdNs = 62500;
            static_assert(blockRate == 48000);
            auto frameBeforeEnd = [&](size_t i) {
                if (next) {
                    int64_t const nextDiffThirdNs = (int64_t(start) - int64_t(next->timestamp)) * 3;
                    return nextDiffThirdNs + int64_t(i) * frameThirdNs < 0;
                }
                int64_t const offThirdNs = startDiffThirdNs + int64_t(i) * frameThirdNs;
                if (offThirdNs < 0) return true;
                return offThirdNs * int64_t(p.sampleRate) < int64_t(p.frames) * 3000000000LL;
            };
            double const delta = double(startDiffNs) / 1e9;
            double const lastTime = double(p.frames - 1) / p.sampleRate;
            double const length =
                next ? double(int64_t(next->timestamp) - int64_t(p.timestamp)) / 1e9 : duration;
            if (!frameBeforeEnd(0) || startDiffThirdNs + int64_t(frames - 1) * frameThirdNs < 0)
                continue;
            size_t iBegin = startDiffThirdNs >= 0 ?
                size_t(0) :
                std::min(frames, size_t((-startDiffThirdNs + frameThirdNs - 1) / frameThirdNs));
            while (iBegin > 0 && startDiffThirdNs + int64_t(iBegin - 1) * frameThirdNs >= 0)
                --iBegin;
            while (iBegin < frames && startDiffThirdNs + int64_t(iBegin) * frameThirdNs < 0)
                ++iBegin;
            double const endEst = (length - delta) * blockRate;
            size_t iEnd = endEst <= 0    ? size_t(0) :
                endEst >= double(frames) ? frames :
                                           size_t(std::ceil(endEst));
            while (iEnd > iBegin && !frameBeforeEnd(iEnd - 1))
                --iEnd;
            while (iEnd < frames && frameBeforeEnd(iEnd))
                ++iEnd;
            if (iBegin >= iEnd) continue;
            double const sr = double(p.sampleRate);
            double const seamEst = (lastTime - delta) * blockRate;
            size_t iSeam = seamEst <= double(iBegin) ? iBegin :
                seamEst >= double(iEnd)              ? iEnd :
                                                       size_t(std::ceil(seamEst));
            while (iSeam > iBegin &&
                   unsigned((delta + double(iSeam - 1) / blockRate) * sr) >= p.frames - 1)
                --iSeam;
            while (iSeam < iEnd && unsigned((delta + double(iSeam) / blockRate) * sr) < p.frames - 1)
                ++iSeam;
            for (size_t i = iBegin; i < iSeam; ++i) {
                double const time = delta + double(i) / blockRate;
                double const pos = time * sr;
                unsigned const a = unsigned(pos);
                double const blend = pos - double(a);
                float const f0 = p.samples[a * 2];
                float const f1 = p.samples[a * 2 + 1];
                float const t0 = p.samples[a * 2 + 2];
                float const t1 = p.samples[a * 2 + 3];
                output[i * 2] += gain * float(double(f0) + (double(t0) - double(f0)) * blend);
                output[i * 2 + 1] += gain * float(double(f1) + (double(t1) - double(f1)) * blend);
            }
            if (iSeam < iEnd) {
                unsigned const last = p.frames - 1;
                float const f0 = p.samples[last * 2];
                float const f1 = p.samples[last * 2 + 1];
                if (next && length > lastTime) {
                    float const t0 = next->samples[0];
                    float const t1 = next->samples[1];
                    for (size_t i = iSeam; i < iEnd; ++i) {
                        double const time = delta + double(i) / blockRate;
                        double const blend = (time - lastTime) / (length - lastTime);
                        output[i * 2] += gain * float(double(f0) + (double(t0) - double(f0)) * blend);
                        output[i * 2 + 1] +=
                            gain * float(double(f1) + (double(t1) - double(f1)) * blend);
                    }
                }
                else {
                    float const s0 = gain * f0;
                    float const s1 = gain * f1;
                    for (size_t i = iSeam; i < iEnd; ++i) {
                        output[i * 2] += s0;
                        output[i * 2 + 1] += s1;
                    }
                }
            }
        }
    }
};

static std::shared_ptr<Receiver> receiver;

// The first frame of the block starting at `start` that is at or after `at`.
static size_t frameAt(uint64_t start, uint64_t at) {
    return at <= start ?
        size_t(0) :
        size_t(std::min<uint64_t>(blockFrames, ((at - start) * blockRate + 999999999) / 1000000000));
}

static uint64_t frameTime(uint64_t start, size_t frame) {
    return start + frame * 1000000000 / blockRate;
}

// Calls run(packet, first, end) for each run of frames in the block starting at `start` that one
// packet of a playbackWindow describes.
template <class Run>
static void forEachRun(std::vector<SongLinkPacket> const& window, uint64_t start, Run run) {
    for (size_t i = 0; i < window.size(); ++i) {
        auto const& p = window[i];
        size_t first = i ? frameAt(start, p.timestamp) : 0;
        size_t end = i + 1 < window.size() ? frameAt(start, window[i + 1].timestamp) : blockFrames;
        if (p.timestamp && end > first) run(p, first, end);
    }
}
#ifdef OBS_JUKEBOX_QA
static void qaMax(std::atomic<uint64_t>& value, uint64_t next) {
    auto current = value.load(std::memory_order_relaxed);
    while (next > current && !value.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
    }
}
#endif
// Applies one run's stages to a chain, starting fresh when the run belongs to a new process
// session; only the thread that owns the chain calls this, so no FIFO state crosses a session.
static void processStages(
    PitchChain& chain, uint64_t& session, uint64_t id, float* audio, size_t frames,
    PitchStage const* stages, uint8_t count
) {
    if (session != id) {
        chain.reset();
        session = id;
    }
    chain.process(audio, frames, stages, count);
}

// Length of the crossfade at every music discontinuity (pause, resume, restart, seek, song
// change): 5 ms at 48 kHz. FMOD ramps these in game; without it OBS hears a click.
constexpr size_t declickFrames = 240;

struct SongSource {
    obs_source_t* source;
    std::atomic<bool> stop{false}, active{false}, hasVoices{false};
    std::atomic<bool> effectsChainBusy{false};
    std::mutex mutex;
    static constexpr char const* noSongDetail = "Tick OBS beside a Jukebox song.";
    std::string decoderError; // guarded by mutex
    std::string blockDecoderError; // the music worker's scratch
    std::thread worker, decoderWorker, effectsWorker;
    std::shared_ptr<Receiver> linkReceiver;
    static constexpr uint64_t blockNs = blockFrames * 1000000000ULL / blockRate,
                              bufferingNs = 40000000, staleNs = 400000000;

    struct BlockQueue {
        struct Block {
            uint64_t timestamp = 0;
            AudioBlock samples{};
            uint64_t generation = 0;
        };

        std::mutex mutex;
        std::condition_variable ready;
        std::array<Block, 4> slots;
        size_t first = 0, count = 0;
        // The last block the output asked for: played or missed, it is past. Timestamps only move
        // forward, so clearing keeps it, and asking before `wanted` moves catches a near miss.
        uint64_t asked = 0;

        void clear() {
            std::lock_guard lock(mutex);
            count = 0;
        }

        // Queues a block unless four already wait or the output has passed it (`wanted` is the
        // next block it mixes). False means the output will never play this block.
        bool push(uint64_t timestamp, AudioBlock const& samples, uint64_t generation, uint64_t wanted) {
            std::lock_guard lock(mutex);
            dropBefore(wanted);
            if (timestamp < wanted || timestamp <= asked || count == slots.size()) return false;
            slots[(first + count++) % slots.size()] = {timestamp, samples, generation};
            return true;
        }

        // Takes the block for `timestamp` rendered in `generation`, dropping older ones. Only
        // copies happen under the lock; a try-lock would turn contention into silence.
        bool take(uint64_t timestamp, uint64_t generation, AudioBlock& out) {
            std::lock_guard lock(mutex);
            asked = timestamp;
            dropBefore(timestamp);
            while (count && slots[first].generation != generation)
                drop();
            if (!count || slots[first].timestamp != timestamp) return false;
            out = slots[first].samples;
            drop();
            return true;
        }

        void dropBefore(uint64_t timestamp) {
            while (count && slots[first].timestamp < timestamp)
                drop();
        }

        void drop() {
            first = (first + 1) % slots.size();
            --count;
        }

        // Taking the lock between storing the wanted timestamp and notifying keeps a worker that is
        // checking its wait condition from missing the change.
        void wake() {
            { std::lock_guard lock(mutex); }
            ready.notify_all();
        }
    };

    BlockQueue musicBlocks, effectsBlocks;
    // Bumped when the source starts again or the output resynchronizes, so a block rendered before
    // that can never reach the speakers after it. The output thread bumps it; workers stamp blocks.
    std::atomic<uint64_t> outputGeneration{0};
    std::atomic<uint64_t> wantedTimestamp{0};
#ifdef OBS_JUKEBOX_QA
    std::atomic<int> testOutputDelayMs{0}, testEffectsDelayMs{0};
    std::atomic<unsigned> testStatCount{0};
    std::atomic<unsigned> testVoiceCount{0};
    std::atomic<unsigned> testMusicResets{0};
    std::atomic<unsigned> testEffectsResets{0};
    std::atomic<uint64_t> testMaxMixNs{0}, testWakeMaxNs{0}, testLateFrames{0}, testLateEffectsNs{0};
    uint64_t (*testThreadCpuNs)() = [] {
        return uint64_t(0);
    };

    // The effects the worker mixed for each recent staged block, for countLateEffects.
    struct DryBlock {
        uint64_t timestamp = 0;
        AudioBlock samples{};
    };

    std::mutex testDryMutex;
    std::array<DryBlock, 8> testDry{};
    std::atomic<unsigned> testMusicMisses{0}, testMusicMissesRaw{0}, testEffectsMisses{0},
        testEffectsMissesRaw{0};
    std::atomic<bool> testMeasure{false};
    std::atomic<bool> testWorkersStarted{false};
#endif
    explicit SongSource(obs_source_t* s) : source(s), linkReceiver(receiver) {}

    struct Voice {
        Decoder decoder;
        std::string loadedPath, resolvedPath;
        unsigned lastEpoch = ~0u;
        bool wasPlaying = false, fileAvailable = false;
        uintmax_t loadedSize = 0;
        std::filesystem::file_time_type loadedWriteTime{};
        Clock::time_point retryAt{};
        uint64_t lastUsed = 0;
        Clock::time_point reopenAt{};
        uint64_t starvedSince = 0;
        Clock::time_point recoverAt{};
        double lastRate = 1;
        float lastGain = 0; // gain applied to the most recent playing frame
        size_t fadeIn = declickFrames; // frames of the current fade-in already played
        std::array<float, declickFrames * 2> tail{};
        size_t tailRead = declickFrames; // next tail frame to mix; declickFrames when empty
        PitchChain chain; // this channel's stages, decoder thread only
        uint64_t chainSession = 0; // 0 is never a wire session, so the first packet resets

        // Continues the playing audio for declickFrames while fading it out, so the next state
        // crossfades in. Call before the decoder seeks or reopens; a loop ending there is ignored.
        void captureTail() {
            if (!wasPlaying) return;
            std::array<float, declickFrames * 2> next{};
            decoder.render(next.data(), declickFrames, lastRate);
            for (size_t j = 0; j < declickFrames; ++j) {
                float fade = lastGain * float(declickFrames - 1 - j) / declickFrames;
                for (size_t ch = 0; ch < 2; ++ch) {
                    next[j * 2 + ch] *= fade;
                    if (tailRead + j < declickFrames)
                        next[j * 2 + ch] += tail[(tailRead + j) * 2 + ch];
                }
            }
            tail = next;
            tailRead = 0;
            wasPlaying = false;
        }

        float nextFadeIn() {
            if (fadeIn >= declickFrames) return 1;
            return float(++fadeIn) / declickFrames;
        }

        void mixTail(float* output, size_t frames) {
            for (size_t j = 0; j < frames && tailRead < declickFrames; ++j, ++tailRead)
                for (size_t ch = 0; ch < 2; ++ch)
                    output[j * 2 + ch] += tail[tailRead * 2 + ch];
        }
    };

    // Only the decoder thread touches these; the audio tests call renderMusic from their own.
    std::array<std::unique_ptr<Voice>, SONG_LINK_MAX_CHANNELS> voices;
    AudioBlock voiceAudio{};
    PitchChain groupChain; // the music group's stages; decoder thread only
    uint64_t groupSession = 0;
    PitchChain effectsChain{true}; // the SFX stages after the tap; effects worker only
    uint64_t effectsSession = 0;
    std::vector<int> musicChannels; // decoder thread only
    std::vector<SongLinkPacket> musicWindow; // decoder thread only
    std::vector<SongLinkPacket> effectsWindow; // effects worker only
    std::vector<SongLinkPacket> outputWindow; // output thread only
    bool outputActive = false; // output thread only
    bool musicWasNeeded = false; // output thread only
    bool outputStarted = false; // output thread only; the first block is not a reactivation
#if defined(__linux__)
    LinuxPaths paths;
#endif

    void followFile(Voice& v, SongLinkPacket const& p) {
        bool const pathChanged = v.loadedPath != p.path;
        if (!pathChanged && (!p.path[0] || Clock::now() < v.retryAt)) return;
        auto& decoder = v.decoder;
        std::string resolved;
        uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        bool available = false;
        auto statPath = [&](std::string const& candidate) {
            bool const local = !candidate.empty() && localSongPath(candidate);
            if (!local) {
                size = 0;
                modified = {};
                return false;
            }
            std::error_code error;
            auto file = std::filesystem::path(std::u8string(candidate.begin(), candidate.end()));
#ifdef OBS_JUKEBOX_QA
            ++testStatCount;
#endif
            size = std::filesystem::file_size(file, error);
            modified = error ? std::filesystem::file_time_type{} :
                               std::filesystem::last_write_time(file, error);
            return !error;
        };
#if defined(__linux__)
        if (!pathChanged && v.fileAvailable && !v.resolvedPath.empty()) {
            resolved = v.resolvedPath;
            available = statPath(resolved);
        }
        if (!available) {
            resolved = paths.resolve(p.path);
            if (resolved != v.resolvedPath || pathChanged || !v.fileAvailable)
                available = statPath(resolved);
        }
#else
        resolved = p.path;
        available = statPath(resolved);
#endif
        bool const fileChanged = resolved != v.resolvedPath || available != v.fileAvailable ||
            (available && (size != v.loadedSize || modified != v.loadedWriteTime));
        if (pathChanged || fileChanged || (!decoder.ready() && Clock::now() >= v.reopenAt)) {
            v.captureTail();
            decoder.open(resolved);
            v.reopenAt = Clock::now() + std::chrono::seconds(30);
            v.loadedPath = p.path;
            v.lastEpoch = ~0u;
            if (p.path[0] && (pathChanged || fileChanged || decoder.ready())) {
                if (decoder.ready()) blog(LOG_INFO, "[OBS Jukebox] Decoder ready: %s", p.song);
                else
                    blog(
                        LOG_WARNING,
                        "[OBS Jukebox] Decoder unavailable: %s (%s)",
                        p.song,
                        decoder.error.c_str()
                    );
            }
        }
        v.resolvedPath = std::move(resolved);
        v.fileAvailable = available;
        v.loadedSize = size;
        v.loadedWriteTime = modified;
        v.retryAt = Clock::now() + std::chrono::seconds(1);
    }

    void renderVoice(
        Voice& v, SongLinkPacket const& p, size_t frames, uint64_t time, bool live,
        std::string& decoderError
    ) {
        v.lastUsed = p.timestamp;
        if (!live && !v.wasPlaying && v.tailRead >= declickFrames) {
            std::fill_n(voiceAudio.data(), frames * 2, 0.f);
            return;
        }
        followFile(v, p);
        auto& decoder = v.decoder;
        double age = double(int64_t(time) - int64_t(p.timestamp)) / 1e9;
        double sourcePosition = p.position + ((p.flags & 2) ? age * p.rate : 0);
        bool looping = (p.flags & 4) != 0;
        if (looping && sourcePosition >= p.loopEnd)
            sourcePosition =
                p.loopStart + std::fmod(sourcePosition - p.loopStart, p.loopEnd - p.loopStart);
        double target = sourcePosition + p.offset;
        bool playing = live && (p.flags & 3) == 3 && active && std::isfinite(target) &&
            target >= 0 && target <= maxSongSeconds && decoder.ready();
        bool const expectedAudio = playing && decoder.hasAudioAt(target);
        bool starved = false;
        bool seek = playing &&
            (v.lastEpoch != p.epoch || !v.wasPlaying || std::abs(decoder.position - target) > .04);
        if (!playing || seek) v.captureTail();
        if (seek) {
            playing = decoder.seek(target);
            v.fadeIn = 0;
        }
        // Errors under the 40 ms seek threshold (FMOD's output clock drifting against
        // OBS's) are steered out by playing up to 0.5% fast or slow, under 9 cents.
        double rate = p.rate * (1 + std::clamp((target - decoder.position) * .5, -.005, .005));
        bool audible = playing;
        if (playing) {
            size_t rendered = 0;
            while (rendered < frames) {
                size_t count = frames - rendered;
                if (looping) {
                    double untilEnd = (p.loopEnd - sourcePosition) * blockRate / rate;
                    count = size_t(std::clamp(std::ceil(untilEnd), 1.0, double(count)));
                }
                decoder.render(voiceAudio.data() + rendered * 2, count, rate);
                starved |= decoder.starvedBeforeEnd();
                rendered += count;
                sourcePosition += double(count) * rate / blockRate;
                if (looping && sourcePosition >= p.loopEnd) {
                    sourcePosition = p.loopStart +
                        std::fmod(sourcePosition - p.loopStart, p.loopEnd - p.loopStart);
                    if (!decoder.seek(sourcePosition + p.offset)) {
                        playing = false;
                        break;
                    }
                }
            }
            if (rendered < frames)
                std::fill_n(voiceAudio.data() + rendered * 2, (frames - rendered) * 2, 0.f);
        }
        else {
            std::fill_n(voiceAudio.data(), frames * 2, 0.f);
        }
        if (expectedAudio && (!playing || starved)) {
            if (!v.starvedSince) v.starvedSince = time;
            if (time >= v.starvedSince + 100000000 && Clock::now() >= v.recoverAt) {
                // Recreate a backend that accepted a seek but stopped delivering PCM. The next
                // block seeks from its own timestamp and never resumes the pre-stall position.
                v.recoverAt = Clock::now() + std::chrono::seconds(1);
                decoder.open(v.resolvedPath);
                v.lastEpoch = ~0u;
                playing = false;
                v.starvedSince = 0;
                blog(
                    LOG_WARNING, "[OBS Jukebox] Recovering stalled music decoder on channel %d", p.channelID
                );
            }
        }
        else {
            v.starvedSince = 0;
        }
        if (audible) {
            if (p.fadeCount == 0 && v.fadeIn >= declickFrames) {
                float const gain = p.musicVolume * p.triggerGain;
                if (gain != 1.f) {
                    for (size_t j = 0; j < frames * 2; ++j)
                        voiceAudio[j] *= gain;
                }
                if (frames) v.lastGain = gain;
            }
            else {
                for (size_t j = 0; j < frames; ++j) {
                    float const gain =
                        p.musicVolume * songGainAt(p, frameTime(time, j)) * v.nextFadeIn();
                    voiceAudio[j * 2] *= gain;
                    voiceAudio[j * 2 + 1] *= gain;
                    v.lastGain = gain;
                }
            }
        }
        v.mixTail(voiceAudio.data(), frames);
        if (p.path[0] && !decoder.error.empty()) decoderError = decoder.error;
        v.wasPlaying = playing;
        v.lastEpoch = p.epoch;
        v.lastRate = rate;
    }

    // Drops what the decoder thread's stages hold for blocks that will never reach the speakers.
    void resetMusicChains() {
#ifdef OBS_JUKEBOX_QA
        ++testMusicResets;
#endif
        for (auto& voice : voices)
            if (voice) {
                voice->chain.reset();
                voice->chainSession = 0;
            }
        groupChain.reset();
        groupSession = 0;
    }

    // Drops what the effects stages hold across a gap in the effects worker's blocks.
    void resetEffectsChain() {
#ifdef OBS_JUKEBOX_QA
        ++testEffectsResets;
#endif
        effectsChain.reset();
        effectsSession = 0;
        effectsChainBusy = false;
    }

    std::string statusDetail(uint64_t now) {
        auto link = linkReceiver->get();
        auto const& latest = link.packet;
        bool connected =
            link.connected && Clock::now() - link.received < std::chrono::milliseconds(400);
        bool oldMod = !connected && linkReceiver->oldModSending(now);
        bool newMod = !connected && linkReceiver->newModSending(now);
        bool unverified = !connected && linkReceiver->unverifiedSending(now);
        std::lock_guard lock(mutex);
        return oldMod                  ? "Update the mod in GD to match this plugin." :
            newMod                     ? "Update this plugin to match the mod in GD." :
            unverified                 ? "Can't verify GD. Restart GD." :
            !linkReceiver->available() ? "Game link unavailable: port in use." :
            !decoderError.empty()      ? decoderError :
            !connected                 ? "Waiting for GD" :
            !latest.song[0]            ? noSongDetail :
                                         std::string(latest.song) + " | " + latest.status +
                (latest.attempt > 0 ? " | Attempt " + std::to_string(latest.attempt) : "");
    }

    void renderMusic(uint64_t timestamp, AudioBlock& audio, uint64_t now) {
        auto& decoderError = blockDecoderError;
        decoderError.clear();
        bool stalled = linkReceiver->mainThreadStalled(now);
        AudioBlock eligible{}, excluded{};
        linkReceiver->getChannels(musicChannels);
        for (int channel : musicChannels) {
            if (channel < 0) continue;
            // A packet goes stale 400 ms after its timestamp; that stretch still renders with
            // live=false, so a voice fades out. A stalled GD main thread keeps packets live.
            auto& window = musicWindow;
            linkReceiver->playbackWindow(timestamp, timestamp + blockNs, channel, window);
            // A channel with no voice and only stale packets has nothing to play or fade out.
            if (!voices[channel] && !stalled &&
                std::none_of(window.begin(), window.end(), [&](SongLinkPacket const& p) {
                    return p.timestamp + staleNs > timestamp;
                }))
                continue;
            if (!voices[channel]) {
                voices[channel] = std::make_unique<Voice>();
#ifdef OBS_JUKEBOX_QA
                ++testVoiceCount;
#endif
            }
            auto* vp = voices[channel].get();
            forEachRun(window, timestamp, [&](SongLinkPacket const& p, size_t first, size_t end) {
                size_t stale = stalled ?
                    end :
                    std::clamp(frameAt(timestamp, p.timestamp + staleNs), first, end);
                auto renderPart = [&](size_t from, size_t to, bool live) {
                    uint64_t const partTime = frameTime(timestamp, from);
                    if (live && !stalled && vp->lastUsed && partTime > vp->lastUsed + staleNs) {
                        voices[channel] = std::make_unique<Voice>();
                        vp = voices[channel].get();
#ifdef OBS_JUKEBOX_QA
                        ++testVoiceCount;
#endif
                    }
                    size_t const frames = to - from;
                    renderVoice(*vp, p, frames, partTime, live, decoderError);
                    processStages(
                        vp->chain,
                        vp->chainSession,
                        p.sessionID,
                        voiceAudio.data(),
                        frames,
                        p.stages,
                        p.stageCount
                    );
                    float* bus = (p.flags & 8) ? excluded.data() : eligible.data();
                    for (size_t j = 0; j < frames * 2; ++j)
                        bus[from * 2 + j] += voiceAudio[j];
                };
                if (stale > first) renderPart(first, stale, true);
                if (end > stale) renderPart(stale, end, false);
            });
        }
        bool anyVoice = false;
        for (auto& voice : voices) {
            if (voice && !stalled && timestamp > voice->lastUsed + staleNs) voice.reset();
            anyVoice |= voice != nullptr;
        }
        hasVoices = anyVoice;
        if (!anyVoice) decoderError.clear();
        // The music group's stages, once on the sum of the eligible voices. A replacement voice
        // that the setting excludes never reaches this bus.
        auto& global = musicWindow;
        linkReceiver->playbackWindow(timestamp, timestamp + blockNs, -1, global);
        forEachRun(global, timestamp, [&](SongLinkPacket const& p, size_t first, size_t end) {
            processStages(
                groupChain,
                groupSession,
                p.sessionID,
                eligible.data() + first * 2,
                end - first,
                p.stages,
                p.stageCount
            );
        });
        for (size_t i = 0; i < audio.size(); ++i)
            audio[i] = eligible[i] + excluded[i];
        std::lock_guard lock(mutex);
        if (this->decoderError != decoderError) this->decoderError = decoderError;
    }

    // A worker's loop: renders consecutive blocks into `queue`, at most `lead` blocks ahead of the
    // output. Whenever they stop following the output, `reset` discards what the stages hold.
    template <class Render, class Reset, class Needed>
    void produceBlocks(
        BlockQueue& queue, uint64_t lead, uint64_t readyAfterNs, Render render, Reset reset,
        Needed needed
    ) {
        uint64_t timestamp = wantedTimestamp.load(), generation = outputGeneration.load();
        bool wasActive = false, resumed = false;
        BlockTimer timer;
        while (!stop) {
            if (!needed()) {
                std::unique_lock lock(queue.mutex);
                queue.ready.wait_for(lock, std::chrono::seconds(1), [&] {
                    return stop || needed();
                });
                resumed = true;
                continue;
            }
            bool const nowActive = active.load();
            auto const current = outputGeneration.load();
            if (nowActive != wasActive || current != generation) {
                reset();
                if (nowActive)
                    queue.clear(); // a block from before the source was deactivated must not play
                wasActive = nowActive;
                generation = current;
            }
            auto const wanted = wantedTimestamp.load();
            if (timestamp < wanted || (timestamp - wanted) % blockNs != 0) {
                timestamp = wanted;
                if (!resumed) reset();
                queue.clear();
            }
            resumed = false;
            if (timestamp > wanted + lead * blockNs) {
                std::unique_lock lock(queue.mutex);
                queue.ready.wait_for(lock, std::chrono::milliseconds(50), [&] {
                    return stop || timestamp <= wantedTimestamp.load() + lead * blockNs;
                });
                continue;
            }
            if (readyAfterNs) {
                uint64_t const nowNs = os_gettime_ns();
                uint64_t const readyAt = timestamp + readyAfterNs;
                if (nowNs < readyAt) {
                    timer.sleepUntil(Clock::now() + std::chrono::nanoseconds(readyAt - nowNs));
                    if (stop) break;
                    if (outputGeneration.load() != generation || active.load() != nowActive)
                        continue;
                }
            }
            AudioBlock audio{};
            render(timestamp, audio);
            if (!queue.push(timestamp, audio, generation, wantedTimestamp.load())) reset();
            timestamp += blockNs;
        }
    }

    // Music decodes one 20 ms block at a time on the 40 ms timeline.
    void decodeMusic() {
        AudioThreadScheduling const scheduling;
        produceBlocks(
            musicBlocks,
            0,
            0,
            [&](uint64_t t, AudioBlock& audio) {
                renderMusic(t, audio, os_gettime_ns());
            },
            [&] {
                resetMusicChains();
            },
            [&] {
                return musicNeeded(os_gettime_ns());
            }
        );
        // On Windows a decoder starts COM on this thread, so it must close here too.
        for (auto& voice : voices)
            voice.reset();
    }

    // Effects with stages render one block ahead: enough for an output thread that wakes on 15.6 ms
    // ticks and mixes two blocks at once. That lead leaves each frame 10 ms of margin, not 30.
    void renderEffectsBlocks() {
        AudioThreadScheduling const scheduling;
        produceBlocks(
            effectsBlocks,
            0,
            bufferingNs - 10000000ULL,
            [&](uint64_t t, AudioBlock& audio) {
                if (active) renderEffects(t, audio);
            },
            [&] {
                resetEffectsChain();
            },
            [&] {
                if (effectsChainBusy &&
                    since(linkReceiver->lastHeard.load(std::memory_order_acquire), os_gettime_ns()) >
                        2100000000ULL)
                    resetEffectsChain();
                return effectsNeeded();
            }
        );
    }

    bool musicNeeded(uint64_t now) const {
        return hasVoices ||
            since(linkReceiver->lastHeard.load(std::memory_order_acquire), now) <= 2100000000ULL;
    }

    bool effectsNeeded() const {
        return active &&
            since(linkReceiver->lastHeard.load(std::memory_order_acquire), os_gettime_ns()) <=
            2100000000ULL &&
            linkReceiver->globalPacketFrom(wantedTimestamp.load(), !effectsChainBusy);
    }

    bool outputIdle(uint64_t now, uint64_t startTime) const {
        return !hasVoices &&
            since(linkReceiver->lastHeard.load(std::memory_order_seq_cst), now) > 2100000000ULL &&
            since(startTime, now) > 500000000ULL;
    }

    // Adds the game's effects for each run of the global window. Volume, enabled flag and stages
    // come from the global packet only; staleness is ignored, since FMOD's mixer keeps sending.
    void mixGameEffects(
        std::vector<SongLinkPacket> const& window, uint64_t timestamp, AudioBlock& effects
    ) {
        forEachRun(window, timestamp, [&](SongLinkPacket const& p, size_t first, size_t end) {
            if (p.flags & 1)
                linkReceiver->mixEffects(
                    effects.data() + first * 2, end - first, frameTime(timestamp, first), p.effectsVolume
                );
        });
    }

    static bool hasEffectsStages(std::vector<SongLinkPacket> const& window, uint64_t timestamp) {
        bool staged = false;
        forEachRun(window, timestamp, [&](SongLinkPacket const& p, size_t, size_t) {
            staged |= p.effectsStageCount != 0;
        });
        return staged;
    }

    // The game's effects for a block with SFX stages. A block without stages stays silent here, but
    // its runs still pass through the chain, so a stage that comes back starts fresh.
    void renderEffects(uint64_t timestamp, AudioBlock& effects) {
#ifdef OBS_JUKEBOX_QA
        std::this_thread::sleep_for(std::chrono::milliseconds(testEffectsDelayMs.exchange(0)));
#endif
        linkReceiver->playbackWindow(timestamp, timestamp + blockNs, -1, effectsWindow);
        auto const& window = effectsWindow;
        if (hasEffectsStages(window, timestamp)) {
            mixGameEffects(window, timestamp, effects);
#ifdef OBS_JUKEBOX_QA
            std::lock_guard lock(testDryMutex);
            testDry[timestamp / blockNs % testDry.size()] = {timestamp, effects};
#endif
        }
        forEachRun(window, timestamp, [&](SongLinkPacket const& p, size_t first, size_t end) {
            processStages(
                effectsChain,
                effectsSession,
                p.sessionID,
                effects.data() + first * 2,
                end - first,
                p.effectsStages,
                p.effectsStageCount
            );
            effectsChainBusy = p.effectsStageCount != 0;
        });
    }
#ifdef OBS_JUKEBOX_QA
    // Counts the frames of a staged block that reached the worker too late: mixed again now, they
    // differ from the worker's mix. A block rendered before its stages arrived played silent.
    void countLateEffects(std::vector<SongLinkPacket> const& window, uint64_t timestamp) {
        AudioBlock now{};
        mixGameEffects(window, timestamp, now);
        std::lock_guard lock(testDryMutex);
        auto const& stored = testDry[timestamp / blockNs % testDry.size()];
        // The worker reused the slot for a later block. It renders one block ahead at most, so only
        // a resync jumping the timeline can do that; this block is not counted.
        if (stored.timestamp > timestamp) return;
        static AudioBlock const silence{};
        auto const& rendered = stored.timestamp == timestamp ? stored.samples : silence;
        for (size_t f = 0; f < blockFrames; ++f)
            testLateFrames += std::abs(now[f * 2] - rendered[f * 2]) > 1e-6f ||
                std::abs(now[f * 2 + 1] - rendered[f * 2 + 1]) > 1e-6f;
    }
#endif
    // The output block starting at `timestamp`: the music worker's block and the effects, each
    // silent if it is not ready in time.
    AudioBlock mixBlock(uint64_t timestamp) {
        bool const nowActive = active.load();
        if (!outputStarted) {
            outputActive = nowActive;
            outputStarted = true;
        }
        else if (nowActive != outputActive) {
            // A source that was deactivated must not replay audio it held before the gap. Bumping
            // the generation also rejects a block a worker rendered before it saw the change.
            if (nowActive) outputGeneration.fetch_add(1);
            musicBlocks.clear();
            effectsBlocks.clear();
            outputActive = nowActive;
        }
        AudioBlock audio{}, effects{};
        auto const generation = outputGeneration.load();
        // Only the QA miss counters read whether each block arrived; a missing one is silence.
        [[maybe_unused]] bool const hasMusic = musicBlocks.take(timestamp, generation, audio);
        [[maybe_unused]] bool const hasEffects = effectsBlocks.take(timestamp, generation, effects);
        if (!nowActive) return {};
        // Effects without SFX stages are cheap to mix here, keeping the full margin for late
        // packets. The newest packets decide: a stage added since leaves that block silent.
        linkReceiver->playbackWindow(timestamp, timestamp + blockNs, -1, outputWindow);
        auto const& window = outputWindow;
        bool const staged = hasEffectsStages(window, timestamp);
        if (!staged) {
            effects = {};
            mixGameEffects(window, timestamp, effects);
        }
#ifdef OBS_JUKEBOX_QA
        bool const measured = testMeasure.load(std::memory_order_relaxed);
        if (!hasMusic && musicWasNeeded) {
            ++testMusicMissesRaw;
            testMusicMisses += measured;
        }
        if (staged && !hasEffects) {
            ++testEffectsMissesRaw;
            testEffectsMisses += measured;
        }
        if (measured && staged && hasEffects) {
            auto const begin = testThreadCpuNs();
            countLateEffects(window, timestamp);
            testLateEffectsNs += testThreadCpuNs() - begin;
        }
#endif
        for (size_t i = 0; i < audio.size(); ++i)
            audio[i] += effects[i];
        // A corrupt float WAV or a hostile packet must not put NaN or Inf into OBS's mix.
        for (auto& sample : audio)
            if (!std::isfinite(sample)) sample = 0;
        return audio;
    }

    void run() {
        AudioThreadScheduling const scheduling;
        uint64_t const startTime = os_gettime_ns();
        uint64_t timestamp = startTime - bufferingNs + blockNs;
        wantedTimestamp = timestamp;
        // Stopping ends any started worker's loop promptly, so joining is short.
        try {
            decoderWorker = std::thread([this] {
                decodeMusic();
            });
            effectsWorker = std::thread([this] {
                renderEffectsBlocks();
            });
        }
        catch (...) {
            stop = true;
            for (auto* thread : {&decoderWorker, &effectsWorker})
                if (thread->joinable()) thread->join();
            blog(
                LOG_WARNING,
                "[OBS Jukebox] A GD Sounds source could not start its workers and stays silent "
                "until re-added"
            );
            return;
        }
#ifdef OBS_JUKEBOX_QA
        testWorkersStarted.store(true, std::memory_order_release);
#endif
        auto next = Clock::now() + std::chrono::nanoseconds(blockNs);
        BlockTimer timer;
        uint64_t lastEmittedTs = 0;
        while (!stop) {
            if (outputIdle(os_gettime_ns(), startTime)) {
                musicWasNeeded = false;
                linkReceiver->waitOutputIdle(std::chrono::milliseconds(1000), [&] {
                    return stop.load() || !outputIdle(os_gettime_ns(), startTime);
                });
                if (stop) break;
                uint64_t const wokeNow = os_gettime_ns();
                if (outputIdle(wokeNow, startTime)) {
                    AudioBlock silence{};
                    uint64_t const hbTs = wokeNow - bufferingNs;
                    obs_source_audio block{};
                    block.data[0] = reinterpret_cast<uint8_t const*>(silence.data());
                    block.frames = blockFrames;
                    block.speakers = SPEAKERS_STEREO;
                    block.format = AUDIO_FORMAT_FLOAT;
                    block.samples_per_sec = blockRate;
                    block.timestamp = hbTs;
                    obs_source_output_audio(source, &block);
                    lastEmittedTs = hbTs;
                    continue;
                }
                auto const resumeClock = Clock::now();
                uint64_t const targetTs = wokeNow - bufferingNs + blockNs;
                uint64_t const prevEnd = lastEmittedTs ? lastEmittedTs + blockNs : 0;
                if (prevEnd && targetTs > prevEnd && targetTs - prevEnd < 80000000ULL) {
                    uint64_t const bridgeFrames =
                        ((targetTs - prevEnd) * blockRate + 500000000ULL) / 1000000000ULL;
                    if (bridgeFrames > 0) {
                        AudioBlock silence{};
                        uint64_t bridgeTs = prevEnd;
                        uint64_t left = bridgeFrames;
                        while (left > 0) {
                            uint32_t const n = uint32_t(std::min<uint64_t>(left, blockFrames));
                            obs_source_audio block{};
                            block.data[0] = reinterpret_cast<uint8_t const*>(silence.data());
                            block.frames = n;
                            block.speakers = SPEAKERS_STEREO;
                            block.format = AUDIO_FORMAT_FLOAT;
                            block.samples_per_sec = blockRate;
                            block.timestamp = bridgeTs;
                            obs_source_output_audio(source, &block);
                            bridgeTs += uint64_t(n) * 1000000000ULL / blockRate;
                            left -= n;
                        }
                        timestamp = bridgeTs;
                    }
                    else {
                        timestamp = prevEnd;
                    }
                }
                else {
                    timestamp = targetTs;
                }
                next = resumeClock + std::chrono::nanoseconds(blockNs);
                outputGeneration.fetch_add(1);
                musicBlocks.clear();
                effectsBlocks.clear();
                wantedTimestamp = timestamp;
                musicWasNeeded = musicNeeded(wokeNow);
                if (musicWasNeeded) musicBlocks.wake();
                if (effectsNeeded()) effectsBlocks.wake();
                continue;
            }
            timer.sleepUntil(next);
#ifdef OBS_JUKEBOX_QA
            qaMax(
                testWakeMaxNs,
                uint64_t(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - next
                    )
                        .count()
                )
            );
            std::this_thread::sleep_for(std::chrono::milliseconds(testOutputDelayMs.exchange(0)));
            auto const mixBegin = std::chrono::steady_clock::now();
#endif
            auto audio = mixBlock(timestamp);
#ifdef OBS_JUKEBOX_QA
            auto const mixNs = uint64_t(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - mixBegin
                )
                    .count()
            );
            qaMax(testMaxMixNs, mixNs);
#endif
            obs_source_audio block{};
            block.data[0] = reinterpret_cast<uint8_t const*>(audio.data());
            block.frames = blockFrames;
            block.speakers = SPEAKERS_STEREO;
            block.format = AUDIO_FORMAT_FLOAT;
            block.samples_per_sec = blockRate;
            block.timestamp = timestamp;
            obs_source_output_audio(source, &block);
            lastEmittedTs = timestamp;
            timestamp += blockNs;
            next += std::chrono::nanoseconds(blockNs);
            auto now = Clock::now();
            if (next < now - std::chrono::milliseconds(100)) {
                next = now;
                timestamp = os_gettime_ns() - bufferingNs;
                // Output blocks were skipped; nothing staged for them may play. The workers reset
                // their chains when they see the new generation.
                outputGeneration.fetch_add(1);
                musicBlocks.clear();
                effectsBlocks.clear();
            }
            wantedTimestamp = timestamp;
            musicWasNeeded = musicNeeded(os_gettime_ns());
            if (musicWasNeeded) musicBlocks.wake();
            if (effectsNeeded()) effectsBlocks.wake();
        }
        for (auto* thread : {&decoderWorker, &effectsWorker})
            if (thread->joinable()) thread->join();
    }

    ~SongSource() {
        stop = true;
        if (linkReceiver) linkReceiver->wakeOutput();
        musicBlocks.wake();
        effectsBlocks.wake();
        if (worker.joinable()) worker.join();
    }
};

static char const* sourceName(void*) {
    return "GD Sounds";
}

// A null result tells OBS the source is unavailable.
static void* create(obs_data_t*, obs_source_t* source) {
    try {
        auto s = std::make_unique<SongSource>(source);
        s->worker = std::thread([s = s.get()] {
            s->run();
        });
        return s.release();
    }
    catch (std::exception const& error) {
        blog(LOG_WARNING, "[OBS Jukebox] Could not create a GD Sounds source: %s", error.what());
    }
    catch (...) {
        blog(LOG_WARNING, "[OBS Jukebox] Could not create a GD Sounds source");
    }
    return nullptr;
}

static obs_properties_t* properties(void* data) {
    auto props = obs_properties_create();
    obs_properties_add_text(props, "version", "OBS Jukebox " OBS_JUKEBOX_VERSION, OBS_TEXT_INFO);
    if (!update_notice::addProperties(props)) {
        std::string detail = "Playback follows GD automatically.";
        if (data) detail = static_cast<SongSource*>(data)->statusDetail(os_gettime_ns());
        obs_properties_add_text(props, "link", detail.c_str(), OBS_TEXT_INFO);
    }
    obs_properties_add_text(
        props,
        "help",
        "Plays GD's sounds and your OBS song. Mute GD in your other audio sources so you don't "
        "hear it twice.",
        OBS_TEXT_INFO
    );
    return props;
}

bool obs_module_load(void) {
    try {
        PitchShifter::prepareTables();
        receiver = std::make_shared<Receiver>();
    }
    catch (std::exception const& error) {
        blog(LOG_ERROR, "[OBS Jukebox] Could not initialize OBS Jukebox: %s", error.what());
        return false;
    }
    catch (...) {
        blog(LOG_ERROR, "[OBS Jukebox] Could not initialize OBS Jukebox");
        return false;
    }
    obs_source_info info{};
    info.id = "gd_alternate_song";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = sourceName;
    info.create = create;
    info.destroy = [](void* d) {
        delete static_cast<SongSource*>(d);
    };
    info.get_properties = properties;
    info.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT;
    info.activate = [](void* d) {
        static_cast<SongSource*>(d)->active = true;
    };
    info.deactivate = [](void* d) {
        static_cast<SongSource*>(d)->active = false;
    };
    obs_register_source(&info);
    blog(LOG_INFO, "[OBS Jukebox] Native GD Sounds source registered");
    update_notice::start();
    return true;
}

void obs_module_unload(void) {
    update_notice::stop();
    receiver.reset();
}
