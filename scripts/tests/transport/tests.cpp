// ctest builds this in Release, which defines NDEBUG and would strip the asserts.
#undef NDEBUG
#include "../../../src/AudioDownmix.hpp"
#include "../../../src/LinkKey.hpp"
#include "../../../src/LinkPacket.hpp"
#include "../../../src/ShmLink.hpp"
#include "../../../src/Socket.hpp"
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <thread>
#ifndef _WIN32
    #include <sys/resource.h>
#endif

static std::string hex(link_key::Sha256::Digest const& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (auto byte : digest)
        text += {digits[byte >> 4], digits[byte & 15]};
    return text;
}

static std::string sha256(std::string const& data) {
    link_key::Sha256 hash;
    hash.update(data.data(), data.size());
    return hex(hash.finish());
}

static std::string hmac(std::string const& key, std::string const& data) {
    link_key::HmacSha256 mac(key.data(), key.size());
    mac.update(data.data(), data.size());
    return hex(mac.finish());
}

// Reference values from Python's hashlib and hmac: FIPS 180-4 examples and RFC 4231 cases 1, 2 and 6.
static void linkKeyChecks() {
    assert(sha256("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(sha256("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(
        sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
    );
    assert(
        sha256(std::string(1000000, 'a')) ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"
    );
    assert(
        hmac(std::string(20, '\x0b'), "Hi There") ==
        "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"
    );
    assert(
        hmac("Jefe", "what do ya want for nothing?") ==
        "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
    );
    assert(
        hmac(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First") ==
        "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"
    );
    // A tag covers every byte but itself, and only the same key reproduces it.
    SongLinkPacket packet;
    packet.position = 2.5;
    signPacket(processLinkKey(), packet);
    assert(signedWith(processLinkKey(), packet));
    auto changed = packet;
    changed.position = 2.75;
    assert(!signedWith(processLinkKey(), changed));
    auto other = processLinkKey();
    other[31] ^= 1;
    assert(!signedWith(other, packet));
    // Both stage buses and the replacement exclusion are covered by the tag, not just the v5 prefix.
    packet.stageCount = packet.effectsStageCount = 1;
    packet.stages[0] = {.75f, 1024, 0, 41};
    packet.effectsStages[0] = {1.5f, 2048, 0, 42};
    signPacket(processLinkKey(), packet);
    assert(signedWith(processLinkKey(), packet));
    for (auto at :
         {offsetof(SongLinkPacket, flags),
          offsetof(SongLinkPacket, stageCount),
          offsetof(SongLinkPacket, stages),
          offsetof(SongLinkPacket, effectsStages),
          offsetof(SongLinkPacket, tag) - 1}) {
        changed = packet;
        reinterpret_cast<uint8_t*>(&changed)[at] ^= 1;
        assert(!signedWith(processLinkKey(), changed));
    }
    // The key file holds exactly 64 lowercase hex digits.
    auto file = std::filesystem::temp_directory_path() / "obs-jukebox-key-check" / "link-key";
    assert(writeLinkKey(processLinkKey(), file) && readLinkKey(file) == processLinkKey());
#ifndef _WIN32
    // Someone who opened a world-readable old key file keeps reading the old file, not the new key.
    std::ofstream(file, std::ios::trunc) << "old key";
    std::filesystem::permissions(file, std::filesystem::perms::all);
    std::ifstream earlier(file);
    assert(writeLinkKey(processLinkKey(), file) && readLinkKey(file) == processLinkKey());
    std::string seen;
    std::getline(earlier, seen);
    assert(seen == "old key");
    auto shared = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
    assert((std::filesystem::status(file).permissions() & shared) == std::filesystem::perms::none);
#endif
    for (char const* bad :
         {"", "0123", "zz", "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef"}) {
        std::ofstream(file, std::ios::trunc) << bad;
        assert(!readLinkKey(file));
    }
    std::ofstream(file, std::ios::trunc) << std::string(64, 'a') << "\r\n";
    assert(readLinkKey(file) && (*readLinkKey(file))[0] == 0xaa);
    std::filesystem::remove_all(file.parent_path());
}

// The SHA instructions, where this CPU has them, give the portable rounds' digest for every length
// from empty to several blocks, including each padding case.
static void shaInstructionChecks() {
    std::mt19937 random(7);
    std::string data(5000, '\0');
    for (auto& c : data)
        c = char(random());
    for (size_t size = 0; size <= data.size(); size += size < 200 ? 1 : 97) {
        link_key::Sha256 chosen, portable;
        portable.portableOnly = true;
        chosen.update(data.data(), size);
        portable.update(data.data(), size);
        assert(chosen.finish() == portable.finish());
    }
    link_key::Sha256 portable;
    portable.portableOnly = true;
    portable.update("abc", 3);
    assert(
        hex(portable.finish()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    );
    std::cout
        << (link_key::hasShaInstructions() ?
                "SHA instructions match the portable rounds\n" :
                "No SHA instruction path for this CPU; portable rounds only\n");
}

static void shmLinkChecks() {
    using namespace separate_song::shm;
    auto ring = std::make_unique<SeqlockRing<SongLinkPacket, SONG_RING_CAPACITY>>();
    uint64_t readSeq = 0;
    SongLinkPacket out{};
    assert(!ring->pop(readSeq, out));
    for (uint32_t i = 0; i < 400; ++i) {
        SongLinkPacket p;
        p.epoch = i;
        p.sessionID = 100;
        ring->push(p);
    }
    uint32_t popped = 0;
    uint32_t firstEpoch = 0, lastEpoch = 0;
    while (ring->pop(readSeq, out)) {
        if (popped == 0) firstEpoch = out.epoch;
        lastEpoch = out.epoch;
        ++popped;
    }
    assert(popped == SONG_RING_CAPACITY && firstEpoch == 400 - SONG_RING_CAPACITY && lastEpoch == 399);
    assert(readSeq == 400);

    uint64_t const beforeCrash = ring->writeSeq.load();
    ring->slots[beforeCrash & ring->mask].seq.store(beforeCrash * 2 + 1, std::memory_order_relaxed);
    assert(!ring->pop(readSeq, out));
    SongLinkPacket afterCrash;
    afterCrash.epoch = 777;
    afterCrash.sessionID = 200;
    ring->push(afterCrash);
    assert(ring->pop(readSeq, out) && out.epoch == 777 && out.sessionID == 200);

    ring->slots[readSeq & ring->mask].seq.store((readSeq + 1) * 2 + 1, std::memory_order_relaxed);
    SongLinkPacket next;
    next.epoch = 778;
    ring->push(next);
    ring->slots[(readSeq)&ring->mask].seq.store((readSeq + 1) * 2 + 1, std::memory_order_relaxed);
    SongLinkPacket afterTorn;
    afterTorn.epoch = 779;
    ring->push(afterTorn);
    assert(ring->pop(readSeq, out) && out.epoch == 779);

    uint64_t ahead = 99999;
    assert(!ring->pop(ahead, out) && ahead == ring->writeSeq.load());

#if defined(_WIN32) || defined(__APPLE__)
    if (!isRunningUnderWine()) {
    #ifdef _WIN32
        int const testPort = 45000 + int(GetCurrentProcessId() % 15000);
    #else
        int const testPort = 45000 + int(::getpid() % 15000);
    #endif
        ShmConsumer consumer;
        assert(consumer.open(testPort));
        ShmProducer producer;
        assert(producer.open(testPort));
        bool duplicateConsumerOpened = true;
        std::thread([&] {
            ShmConsumer duplicateConsumer;
            duplicateConsumerOpened = duplicateConsumer.open(testPort);
            duplicateConsumer.close();
        }).join();
        assert(!duplicateConsumerOpened);
        bool duplicateOpened = true;
        std::thread([&] {
            ShmProducer duplicate;
            duplicateOpened = duplicate.open(testPort);
            duplicate.shutdown();
        }).join();
        assert(!duplicateOpened);
        SongLinkPacket s;
        s.sessionID = 9001;
        s.epoch = 55;
        s.position = 3.25;
        producer.pushSong(s);
        SongLinkPacket got{};
        assert(
            consumer.popSong(got) && got.sessionID == 9001 && got.epoch == 55 && got.position == 3.25
        );
        consumer.acknowledgeSongs();
        assert(producer.songAckSeq() > 0);
        ShmEffectsPayload fx{};
        fx.sessionID = 9001;
        fx.sequence = 12;
        fx.sampleRate = 48000;
        fx.frames = 2;
        fx.samples[0] = 0.5f;
        fx.samples[3] = -0.25f;
        producer.pushEffects(fx);
        ShmEffectsPayload gotFx{};
        assert(
            consumer.popEffects(gotFx) && gotFx.sequence == 12 && gotFx.samples[0] == 0.5f &&
            gotFx.samples[3] == -0.25f
        );
        producer.shutdown();
        ShmProducer reopened;
        assert(reopened.open(testPort));
        s.sessionID = 9002;
        s.epoch = 56;
        reopened.pushSong(s);
        assert(consumer.popSong(got) && got.sessionID == 9002 && got.epoch == 56);
    #ifdef __APPLE__
        struct stat dirStat{};
        assert(::lstat(doorbellDirPath().c_str(), &dirStat) == 0);
        assert(dirStat.st_uid == ::geteuid() && (dirStat.st_mode & 0077) == 0);
    #endif
        reopened.shutdown();
        consumer.close();
    }
#endif
}

int main() {
    linkKeyChecks();
    shaInstructionChecks();
    shmLinkChecks();
    using separate_song::downmixStereo;
    float mono[] = {.4f};
    assert(downmixStereo(mono, 1)[0] == .4f && downmixStereo(mono, 1)[1] == .4f);
    float stereo[] = {.2f, .3f};
    assert(downmixStereo(stereo, 2)[0] == .2f && downmixStereo(stereo, 2)[1] == .3f);
    float quad[] = {0, 0, 1, 0};
    assert(std::abs(downmixStereo(quad, 4)[0] - .70710678f) < .00001f);
    assert(downmixStereo(quad, 4)[1] == 0);
    float center[] = {0, 0, 1, 0, 0, 0};
    auto mixed = downmixStereo(center, 6);
    assert(mixed[0] > .7f && mixed[0] == mixed[1]);
    float rear[] = {0, 0, 0, 0, 0, 0, 0, 1};
    assert(downmixStereo(rear, 8)[0] == 0 && downmixStereo(rear, 8)[1] > .7f);
    float lfe[] = {0, 0, 0, 1, 0, 0};
    assert(downmixStereo(lfe, 6)[0] == 0 && downmixStereo(lfe, 6)[1] == 0);
#ifdef _WIN32
    _putenv_s("OBS_JUKEBOX_TEST_PORT", "49876");
#else
    setenv("OBS_JUKEBOX_TEST_PORT", "49876", 1);
#endif
#ifdef OBS_JUKEBOX_QA
    assert(receiverPort() == 49876);
#else
    assert(receiverPort() == SONG_LINK_PORT);
#endif
    int cached = receiverPort();
#ifdef _WIN32
    _putenv_s("OBS_JUKEBOX_TEST_PORT", "49877");
#else
    setenv("OBS_JUKEBOX_TEST_PORT", "49877", 1);
#endif
    assert(receiverPort() == cached);
    assert(socketsReady());
    auto listener = socket(AF_INET, SOCK_DGRAM, 0);
    assert(listener != BAD_SOCKET);
#ifndef _WIN32
    // FD_SET can't hold a descriptor at or above FD_SETSIZE, so the wait must not use select.
    rlimit limit{};
    assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    if (limit.rlim_cur < 2049) {
        limit.rlim_cur = 2049;
        assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    }
    auto high = fcntl(listener, F_DUPFD, 2048);
    assert(high >= 2048);
    closeSocket(listener);
    listener = high;
#endif
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == 0);
#ifdef _WIN32
    int length = sizeof(endpoint);
#else
    socklen_t length = sizeof(endpoint);
#endif
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&endpoint), &length) == 0);
    assert(!waitSocketReadable(listener, 1));
    auto sender = socket(AF_INET, SOCK_DGRAM, 0);
    assert(sendto(sender, "x", 1, 0, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == 1);
    assert(waitSocketReadable(listener, 100));
    closeSocket(sender);
    closeSocket(listener);
    std::cout
        << "PASS: SHA-256 and HMAC vectors, link key file, downmix, QA isolation/cache, socket wait"
        << std::endl;
}
