#include "Bridge.hpp"
#include "LinkKey.hpp"
#include "MonotonicClock.hpp"
#include "ShmLink.hpp"
#include "Utf8.hpp"
#include <cstring>
#include <algorithm>
#include <memory>
#include <string_view>
#if __has_include(<Geode/Geode.hpp>)
    #include <Geode/Geode.hpp>
#else
    #include <cstdio>
#endif
namespace separate_song {
namespace {
// Copies at most size-1 bytes without splitting a UTF-8 sequence; the rest of out stays zeroed.
template <size_t N>
void copyText(char (&out)[N], std::string_view text) {
    size_t length = std::min(text.size(), N - 1);
    if (length < text.size())
        while (length && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
            --length;
    std::memcpy(out, text.data(), length);
}
}

// Lets at most 32 datagrams through per 50 ms, so a flood can't keep the clock thread spinning.
struct DatagramBudget {
    unsigned used = 0;
    uint64_t window = 0;

    bool spend(uint64_t now) {
        if (now - window >= 50000000) {
            window = now;
            used = 0;
        }
        return used++ < 32;
    }
};

bool answersProbe(ClockSyncPacket const& p, long size, sockaddr_in const& peer) {
    return size == sizeof(p) && !std::memcmp(p.magic, "GDCLK1\0", 8) && p.version == 2 &&
        p.kind == 1 && p.sessionID == processSessionID() &&
        peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && signedWith(processLinkKey(), p);
}

Bridge::~Bridge() {
    shutdown();
}

void Bridge::stopUdpThreads() {
    stop = true;
    if (sender.joinable()) {
        ready.release();
        sender.join();
    }
    if (worker.joinable()) worker.join();
    udpThreadsRunning = false;
}

void Bridge::shutdown() {
    stopUdpThreads();
    if (socket != BAD_SOCKET) closeSocket(socket);
    socket = BAD_SOCKET;
    usingShm = false;
}

bool Bridge::startUdpThreads() {
    if (udpThreadsRunning) return true;
    if (socket == BAD_SOCKET) return false;
    // A restarted bridge must not see packets or permits from the stopped sender.
    while (ready.try_acquire()) {}
    read = 0;
    write = 0;
    stop = false;
    worker = std::thread([this] {
        DatagramBudget budget;
        while (!stop) {
            if (!waitSocketReadable(socket, 50)) continue;
            // Over budget, the rest wait in the socket buffer; the system drops what doesn't fit.
            if (!budget.spend(monotonicNowNs())) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            ClockSyncPacket p{};
            sockaddr_in peer{};
#ifdef _WIN32
            int length = sizeof(peer);
#else
            socklen_t length = sizeof(peer);
#endif
            auto size = recvfrom(
                socket, reinterpret_cast<char*>(&p), sizeof(p), 0, reinterpret_cast<sockaddr*>(&peer), &length
            );
            auto received = monotonicNowNs();
            if (answersProbe(p, long(size), peer)) {
                p.kind = 2;
                p.t2 = received;
                p.t3 = monotonicNowNs();
                signPacket(processLinkKey(), p);
                sendto(
                    socket,
                    reinterpret_cast<char const*>(&p),
                    sizeof(p),
                    0,
                    reinterpret_cast<sockaddr*>(&peer),
                    length
                );
            }
        }
    });
    try {
        sender = std::thread([this] {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<uint16_t>(receiverPort()));
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            for (;;) {
                ready.acquire();
                auto r = read.load(std::memory_order_relaxed);
                if (r == write.load(std::memory_order_acquire)) {
                    if (stop.load(std::memory_order_acquire)) break;
                    continue;
                }
                auto& p = queue[r % queueCapacity];
                signPacket(processLinkKey(), p);
                sendto(
                    socket,
                    reinterpret_cast<char const*>(&p),
                    sizeof(p),
                    0,
                    reinterpret_cast<sockaddr*>(&address),
                    sizeof(address)
                );
                read.store(r + 1, std::memory_order_release);
            }
        });
    }
    catch (...) {
        stopUdpThreads();
        return false;
    }
    udpThreadsRunning = true;
    return true;
}

bool Bridge::start() {
    if (usingShm || socket != BAD_SOCKET) return true;
    if (!writeLinkKey(processLinkKey())) {
#if __has_include(<Geode/Geode.hpp>)
        geode::log::error("OBS Jukebox could not write its link key, so OBS will ignore the game");
#else
        std::fprintf(
            stderr, "OBS Jukebox could not write its link key, so OBS will ignore the game\n"
        );
#endif
    }
    lastAckSeq = 0;
    lastAckTimeNs = 0;
    lastBeaconNs = 0;
#ifndef OBS_JUKEBOX_TEST_FORCE_BRIDGE_UDP
    usingShm = shm::shmLink().open(receiverPort());
#endif
    socket = openLoopbackSocket();
    if (usingShm) return true;
    if (socket == BAD_SOCKET) return false;
    if (!startUdpThreads()) {
        shutdown();
        return false;
    }
    return true;
}

void Bridge::buildPacket(Snapshot const& s, SongLinkPacket& p) {
    auto const timestamp = s.timestamp ? s.timestamp : monotonicNowNs();
    p.flags = (s.enabled ? 1 : 0) | (s.playing ? 2 : 0) | (s.looping ? 4 : 0);
    p.epoch = s.epoch;
    p.attempt = s.attempt;
    p.position = s.position;
    p.rate = s.rate;
    p.offset = s.offset;
    p.musicVolume = s.musicVolume;
    p.effectsVolume = s.effectsVolume;
    p.timestamp = timestamp;
    p.sessionID = processSessionID();
    p.loopStart = s.loopStart;
    p.loopEnd = s.loopEnd;
    p.channelID = s.channelID;
    p.triggerGain = s.triggerGain;
    p.fadeCount = std::min(s.fadeCount, 8u);
    std::copy_n(s.fades.begin(), p.fadeCount, p.fades);
    copyText(p.status, s.status);
    copyText(p.level, s.level);
    copyText(p.song, s.song);
    p.stageCount = std::min<uint8_t>(s.stageCount, 8);
    std::copy_n(s.stages.begin(), p.stageCount, p.stages);
    // The receiver rejects effects stages on voice packets.
    if (p.channelID < 0) {
        p.effectsStageCount = std::min<uint8_t>(s.effectsStageCount, 8);
        std::copy_n(s.effectsStages.begin(), p.effectsStageCount, p.effectsStages);
    }
    // Paths are never shortened: a cut path names the wrong file, so a long one stops playback.
    bool tooLong = s.path.size() >= sizeof(p.path);
    if (!tooLong && validUtf8(s.path)) {
        std::memcpy(p.path, s.path.data(), s.path.size());
    }
    else {
        p.flags &= ~2u;
        std::memset(p.status, 0, sizeof(p.status));
        copyText(p.status, tooLong ? "Song path too long" : "Song path is not UTF-8");
        if (tooLong && !longPathLogged) {
#if __has_include(<Geode/Geode.hpp>)
            geode::log::warn(
                "OBS song path exceeds the {} byte transport limit ({} bytes)",
                sizeof(p.path) - 1,
                s.path.size()
            );
#else
            std::fprintf(
                stderr,
                "OBS song path exceeds the %zu byte transport limit (%zu bytes)\n",
                sizeof(p.path) - 1,
                s.path.size()
            );
#endif
            longPathLogged = true;
        }
#if __has_include(<Geode/Geode.hpp>)
        if (!tooLong && !invalidPathLogged) {
            geode::log::warn("OBS song path is not valid UTF-8, so OBS can't play it");
            invalidPathLogged = true;
        }
#endif
    }
}

void Bridge::enqueueUdp(SongLinkPacket const& packet) {
    if (!udpThreadsRunning) return;
    auto w = write.load(std::memory_order_relaxed);
    while (w - read.load(std::memory_order_acquire) >= queueCapacity)
        std::this_thread::yield();
    queue[w % queueCapacity] = packet;
    write.store(w + 1, std::memory_order_release);
    ready.release();
}

void Bridge::checkLegacyUdpBeacon(SongLinkPacket const& packet, uint64_t now) {
    if (socket == BAD_SOCKET) return;
    if (lastBeaconNs && now > lastBeaconNs && now - lastBeaconNs < 1000000000ULL) return;
    for (int i = 0; i < 8; ++i) {
        ClockSyncPacket probe{};
        sockaddr_in peer{};
#ifdef _WIN32
        int length = sizeof(peer);
#else
        socklen_t length = sizeof(peer);
#endif
        auto size = recvfrom(
            socket,
            reinterpret_cast<char*>(&probe),
            sizeof(probe),
            0,
            reinterpret_cast<sockaddr*>(&peer),
            &length
        );
        if (size <= 0) break;
        auto received = monotonicNowNs();
        if (answersProbe(probe, long(size), peer)) {
            probe.kind = 2;
            probe.t2 = received;
            probe.t3 = monotonicNowNs();
            signPacket(processLinkKey(), probe);
            sendto(
                socket,
                reinterpret_cast<char const*>(&probe),
                sizeof(probe),
                0,
                reinterpret_cast<sockaddr*>(&peer),
                length
            );
            if (startUdpThreads()) {
                shm::shmLink().setUdpFallback(true);
                enqueueUdp(packet);
            }
            return;
        }
    }
    lastBeaconNs = now;
    SongLinkPacket beacon = packet;
    signPacket(processLinkKey(), beacon);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(receiverPort()));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(
        socket,
        reinterpret_cast<char const*>(&beacon),
        sizeof(beacon),
        0,
        reinterpret_cast<sockaddr*>(&address),
        sizeof(address)
    );
}

void Bridge::publish(Snapshot const& s) {
    if (!usingShm && socket == BAD_SOCKET) return;
    if (usingShm) {
        SongLinkPacket p{};
        buildPacket(s, p);
        uint64_t const written = shm::shmLink().pushSong(p);
        uint64_t const now = p.timestamp;
        uint64_t const ack = shm::shmLink().songAckSeq();
        if (ack != lastAckSeq) {
            lastAckSeq = ack;
            lastAckTimeNs = now;
            if (shm::shmLink().udpFallback()) {
                shm::shmLink().setUdpFallback(false);
                stopUdpThreads();
            }
            if (lastBeaconNs && socket != BAD_SOCKET) {
                char discard[sizeof(ClockSyncPacket) + 1];
                for (int i = 0; i < 16; ++i) {
                    if (recvfrom(socket, discard, int(sizeof(discard)), 0, nullptr, nullptr) <= 0)
                        break;
                }
                lastBeaconNs = 0;
            }
        }
        else if (ack > 0 && written <= ack + 32) {
            lastAckTimeNs = now;
        }
        if (shm::shmLink().udpFallback()) {
            enqueueUdp(p);
            return;
        }
        if (ack == 0 ||
            (written > ack + 32 && now > lastAckTimeNs && now - lastAckTimeNs > 2000000000ULL))
            checkLegacyUdpBeacon(p, now);
        return;
    }
    auto w = write.load(std::memory_order_relaxed);
    // A dropped stop is never sent again, so a full ring waits for the sender.
    while (w - read.load(std::memory_order_acquire) >= queueCapacity)
        std::this_thread::yield();
    auto& p = *std::construct_at(&queue[w % queueCapacity]);
    buildPacket(s, p);
    write.store(w + 1, std::memory_order_release);
    ready.release();
}

void Bridge::flush() {
    if (!udpThreadsRunning) return;
    while (read.load(std::memory_order_acquire) != write.load(std::memory_order_relaxed))
        std::this_thread::yield();
}

Bridge& bridge() {
    static auto* b = new Bridge;
    return *b;
}
} // namespace separate_song
