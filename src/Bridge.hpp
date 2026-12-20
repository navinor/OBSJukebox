#pragma once
#include <string>
#include <array>
#include <atomic>
#include <semaphore>
#include <thread>
#include <vector>
#include <algorithm>
#include "LinkPacket.hpp"
#include "Socket.hpp"

namespace separate_song {
struct Snapshot {
    bool playing = false, enabled = true;
    double position = 0, rate = 1, offset = 0;
    float musicVolume = 1.f, effectsVolume = 1.f;
    unsigned epoch = 0;
    int attempt = 0;
    std::string status = "Ready", level, song, path;
    uint64_t timestamp = 0;
    int32_t channelID = 0;
    float triggerGain = 1.f;
    uint32_t fadeCount = 0;
    std::array<SongFadePoint, 8> fades{};
    bool looping = false;
    double loopStart = 0, loopEnd = 0;
    std::array<PitchStage, 8> stages{}, effectsStages{};
    uint8_t stageCount = 0, effectsStageCount = 0;

    // A stop must not predate the last mixer-dated sample.
    void markStopped(uint64_t now, unsigned newEpoch) {
        timestamp = std::max(timestamp, now);
        playing = false;
        epoch = newEpoch;
    }
};

class Bridge {
    static constexpr unsigned queueCapacity = 128;
    SongSocket socket = BAD_SOCKET;
    bool usingShm = false;
    bool udpThreadsRunning = false;
    uint64_t lastAckSeq = 0, lastAckTimeNs = 0, lastBeaconNs = 0;
    std::atomic<bool> stop{false};
    std::thread worker, sender;
    std::vector<SongLinkPacket> queue = std::vector<SongLinkPacket>(queueCapacity);
    std::atomic<unsigned> read{0}, write{0};
    std::counting_semaphore<queueCapacity + 1> ready{0};
    bool longPathLogged = false, invalidPathLogged = false;

    void buildPacket(Snapshot const& snapshot, SongLinkPacket& p);
    void enqueueUdp(SongLinkPacket const& p);
    bool startUdpThreads();
    void stopUdpThreads();
    void checkLegacyUdpBeacon(SongLinkPacket const& p, uint64_t now);

public:
    ~Bridge();
    bool start();
    void shutdown();
    void publish(Snapshot const& snapshot);
    void flush();
};

Bridge& bridge();
bool answersProbe(ClockSyncPacket const& probe, long size, sockaddr_in const& peer);
} // namespace separate_song
