#pragma once
#include "LinkPacket.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#ifdef _WIN32
    #include "Socket.hpp"
    #include <windows.h>
    #include <aclapi.h>
    #include <sddl.h>
    #include <vector>
#elif defined(__APPLE__)
    #include <cerrno>
    #include <cstdlib>
    #include <fcntl.h>
    #include <filesystem>
    #include <sys/file.h>
    #include <sys/mman.h>
    #include <sys/socket.h>
    #include <sys/stat.h>
    #include <sys/un.h>
    #include <unistd.h>
#endif

namespace separate_song::shm {
inline constexpr uint64_t SHM_MAGIC = 0x314D4853424A4F47ULL;
inline constexpr uint32_t SHM_PROTOCOL_VERSION = 1;
inline constexpr size_t SONG_RING_CAPACITY = 256;
inline constexpr size_t EFFECTS_RING_CAPACITY = 128;

struct ShmEffectsPayload {
    uint32_t sequence = 0;
    uint32_t sampleRate = 44100;
    uint32_t frames = 0;
    uint32_t stream = 0;
    uint64_t sessionID = 0;
    uint64_t timestamp = 0;
    float samples[512 * 2]{};
};

static_assert(sizeof(SongLinkPacket) % sizeof(uint64_t) == 0);
static_assert(sizeof(ShmEffectsPayload) % sizeof(uint64_t) == 0);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);

template <class Payload>
struct SeqlockSlot {
    static constexpr size_t wordCount = sizeof(Payload) / sizeof(uint64_t);
    static constexpr size_t padWords = (8 - ((1 + wordCount) % 8)) % 8;
    std::atomic<uint64_t> seq{0};
    std::atomic<uint64_t> words[wordCount]{};
    uint64_t pad[padWords ? padWords : 1]{};
};

template <class Payload, size_t Capacity>
struct SeqlockRing {
    static constexpr size_t capacity = Capacity;
    static constexpr size_t mask = Capacity - 1;
    static_assert((Capacity & (Capacity - 1)) == 0);
    std::atomic<uint64_t> writeSeq{0};
    uint64_t writePad[7]{};
    SeqlockSlot<Payload> slots[Capacity];

    uint64_t push(Payload const& payload) {
        uint64_t const seq = writeSeq.load(std::memory_order_relaxed);
        auto& slot = slots[seq & mask];
        slot.seq.store(seq * 2 + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        uint64_t raw[SeqlockSlot<Payload>::wordCount];
        std::memcpy(raw, &payload, sizeof(payload));
        for (size_t i = 0; i < SeqlockSlot<Payload>::wordCount; ++i)
            slot.words[i].store(raw[i], std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.seq.store((seq + 1) * 2, std::memory_order_release);
        writeSeq.store(seq + 1, std::memory_order_release);
        return seq + 1;
    }

    bool pop(uint64_t& readSeq, Payload& out) const {
        uint64_t w = writeSeq.load(std::memory_order_acquire);
        if (readSeq > w) readSeq = w;
        if (readSeq == w) return false;
        if (w > readSeq + capacity) readSeq = w - capacity;
        uint64_t raw[SeqlockSlot<Payload>::wordCount];
        while (readSeq < w) {
            auto const& slot = slots[readSeq & mask];
            uint64_t const expected = (readSeq + 1) * 2;
            uint64_t const s1 = slot.seq.load(std::memory_order_acquire);
            if (s1 != expected) {
                uint64_t const w2 = writeSeq.load(std::memory_order_acquire);
                if (w2 > readSeq + capacity) {
                    readSeq = w2 - capacity;
                    w = w2;
                    continue;
                }
                ++readSeq;
                continue;
            }
            for (size_t i = 0; i < SeqlockSlot<Payload>::wordCount; ++i)
                raw[i] = slot.words[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t const s2 = slot.seq.load(std::memory_order_relaxed);
            ++readSeq;
            if (s1 == s2) {
                std::memcpy(&out, raw, sizeof(out));
                return true;
            }
            w = writeSeq.load(std::memory_order_acquire);
        }
        return false;
    }
};

struct ShmHeader {
    std::atomic<uint64_t> magic{0};
    std::atomic<uint32_t> protocolVersion{0};
    std::atomic<uint32_t> reserved{0};
    uint64_t pad0[6]{};
    std::atomic<uint32_t> readerSleeping{0};
    uint32_t pad1 = 0;
    uint64_t pad2[7]{};
    std::atomic<uint64_t> songAckSeq{0};
    uint64_t pad3[7]{};
};

struct ShmLayout {
    ShmHeader header;
    SeqlockRing<SongLinkPacket, SONG_RING_CAPACITY> songs;
    SeqlockRing<ShmEffectsPayload, EFFECTS_RING_CAPACITY> effects;
};

static_assert(sizeof(ShmHeader) == 192);
static_assert(sizeof(SeqlockSlot<SongLinkPacket>) % 64 == 0);
static_assert(sizeof(SeqlockSlot<ShmEffectsPayload>) % 64 == 0);
static_assert(sizeof(ShmLayout) % 64 == 0);

inline bool isRunningUnderWine() {
#ifdef _WIN32
    static bool const wine = [] {
        HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return wine;
#else
    return false;
#endif
}

inline void pretouchLayout(ShmLayout* layout) {
    auto* words = reinterpret_cast<std::atomic<uint64_t>*>(layout);
    size_t const totalWords = sizeof(ShmLayout) / sizeof(uint64_t);
    constexpr size_t pageWords = 4096 / sizeof(uint64_t);
    for (size_t i = 0; i < totalWords; i += pageWords)
        (void)words[i].fetch_or(0, std::memory_order_relaxed);
}

#ifdef _WIN32
class OwnerSecurity {
    std::vector<unsigned char> tokenBuffer;
    PSID ownerSid = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_ATTRIBUTES attrs{};

public:
    OwnerSecurity() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (!needed) {
            CloseHandle(token);
            return;
        }
        tokenBuffer.resize(needed);
        bool const ok =
            GetTokenInformation(token, TokenUser, tokenBuffer.data(), needed, &needed) != FALSE;
        CloseHandle(token);
        if (!ok) {
            tokenBuffer.clear();
            return;
        }
        auto const* user = reinterpret_cast<TOKEN_USER const*>(tokenBuffer.data());
        ownerSid = user->User.Sid;
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(ownerSid, &sid)) {
            ownerSid = nullptr;
            return;
        }
        std::wstring const sddl = std::wstring(L"O:") + sid + L"D:P(A;;GA;;;" + sid + L")";
        LocalFree(sid);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr
            )) {
            descriptor = nullptr;
            ownerSid = nullptr;
            return;
        }
        attrs.nLength = sizeof(attrs);
        attrs.lpSecurityDescriptor = descriptor;
        attrs.bInheritHandle = FALSE;
    }

    ~OwnerSecurity() {
        if (descriptor) LocalFree(descriptor);
    }

    OwnerSecurity(OwnerSecurity const&) = delete;
    OwnerSecurity& operator=(OwnerSecurity const&) = delete;

    bool valid() const {
        return descriptor != nullptr && ownerSid != nullptr;
    }

    SECURITY_ATTRIBUTES* get() {
        return descriptor ? &attrs : nullptr;
    }

    bool verifyObject(HANDLE handle) const {
        if (!valid() || !handle) return false;
        PSID actualOwner = nullptr;
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (GetSecurityInfo(
                handle,
                SE_KERNEL_OBJECT,
                OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                &actualOwner,
                nullptr,
                &dacl,
                nullptr,
                &sd
            ) != ERROR_SUCCESS)
            return false;
        bool ok =
            actualOwner != nullptr && EqualSid(actualOwner, ownerSid) != FALSE && dacl != nullptr;
        if (ok) {
            ACL_SIZE_INFORMATION info{};
            if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation) ||
                info.AceCount == 0)
                ok = false;
            else {
                for (DWORD i = 0; i < info.AceCount; ++i) {
                    LPVOID ace = nullptr;
                    if (!GetAce(dacl, i, &ace) || !ace) {
                        ok = false;
                        break;
                    }
                    auto const* header = static_cast<ACE_HEADER const*>(ace);
                    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                        ok = false;
                        break;
                    }
                    auto const* allowed = static_cast<ACCESS_ALLOWED_ACE const*>(ace);
                    if (!EqualSid(const_cast<DWORD*>(&allowed->SidStart), ownerSid)) {
                        ok = false;
                        break;
                    }
                }
            }
        }
        if (sd) LocalFree(sd);
        return ok;
    }
};

inline std::wstring mapObjectName(int port) {
    return L"Local\\OBSJukeboxLink-v1-" + std::to_wstring(port);
}

inline std::wstring wakeObjectName(int port) {
    return L"Local\\OBSJukeboxWake-v1-" + std::to_wstring(port);
}

inline std::wstring producerMutexName(int port) {
    return L"Local\\OBSJukeboxProducer-v1-" + std::to_wstring(port);
}

inline std::wstring consumerMutexName(int port) {
    return L"Local\\OBSJukeboxConsumer-v1-" + std::to_wstring(port);
}
#elif defined(__APPLE__)
inline std::string shmObjectName(int port) {
    return "/ojb1-" + std::to_string(unsigned(::geteuid())) + "-" + std::to_string(port);
}

inline std::string doorbellDirPath() {
    return "/tmp/ojb1-" + std::to_string(unsigned(::geteuid()));
}

inline std::string doorbellSocketPath(int port) {
    return doorbellDirPath() + "/w-" + std::to_string(port);
}

inline bool ensureOwnerDir(std::string const& dir) {
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) return false;
    if ((st.st_mode & 0077) != 0 && ::chmod(dir.c_str(), 0700) != 0) return false;
    if (::lstat(dir.c_str(), &st) != 0) return false;
    return S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() && (st.st_mode & 0077) == 0;
}

inline std::string producerLockPath(int port) {
    if (auto const* home = std::getenv("HOME"); home && *home) {
        auto dir = std::filesystem::path(home) / "Library/Application Support/OBS Jukebox";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (!ec) return (dir / ("link-shm-" + std::to_string(port) + ".lock")).string();
    }
    return doorbellDirPath() + "/l-" + std::to_string(port);
}

inline std::string consumerLockPath(int port) {
    return doorbellDirPath() + "/c-" + std::to_string(port);
}

inline ShmLayout* openPosixShm(int port) {
    auto const name = shmObjectName(port);
    int const fd = ::shm_open(name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
        ::close(fd);
        return nullptr;
    }
    if (st.st_size == 0) {
        if (::ftruncate(fd, off_t(sizeof(ShmLayout))) != 0 && errno != EINVAL) {
            ::close(fd);
            return nullptr;
        }
        if (::fstat(fd, &st) != 0) {
            ::close(fd);
            return nullptr;
        }
    }
    if (st.st_size != off_t(sizeof(ShmLayout))) {
        ::close(fd);
        return nullptr;
    }
    void* ptr = ::mmap(nullptr, sizeof(ShmLayout), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (ptr == MAP_FAILED) return nullptr;
    return static_cast<ShmLayout*>(ptr);
}
#endif

class ShmProducer {
    ShmLayout* layout = nullptr;
    std::atomic<bool> active{false};
    std::atomic<bool> fallbackUdp{false};
    std::atomic<bool> leakedTap{false};
#ifdef _WIN32
    HANDLE mapping = nullptr;
    HANDLE wakeEvent = nullptr;
    HANDLE producerMutex = nullptr;
#elif defined(__APPLE__)
    int lockFd = -1;
    int doorbellFd = -1;
    sockaddr_un doorbellAddr{};
#endif

    void wakeReader() const {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (layout->header.readerSleeping.exchange(0, std::memory_order_acq_rel) != 1) return;
        bool woken = false;
#ifdef _WIN32
        if (wakeEvent) woken = SetEvent(wakeEvent) != FALSE;
#elif defined(__APPLE__)
        if (doorbellFd >= 0) {
            uint8_t byte = 1;
            ssize_t n = -1;
            do {
                n = ::sendto(
                    doorbellFd,
                    &byte,
                    1,
                    MSG_DONTWAIT,
                    reinterpret_cast<sockaddr const*>(&doorbellAddr),
                    sizeof(doorbellAddr)
                );
            } while (n < 0 && errno == EINTR);
            woken = n >= 0;
        }
#endif
        if (!woken) layout->header.readerSleeping.store(1, std::memory_order_release);
    }

public:
    ~ShmProducer() {
        shutdown();
    }

    bool open(int port = receiverPort()) {
        if (active.load(std::memory_order_acquire)) return true;
        if (isRunningUnderWine()) return false;
#ifdef _WIN32
        OwnerSecurity security;
        if (!security.valid()) return false;
        auto const mutexName = producerMutexName(port);
        producerMutex = CreateMutexW(security.get(), FALSE, mutexName.c_str());
        if (!producerMutex) return false;
        if (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(producerMutex)) {
            CloseHandle(producerMutex);
            producerMutex = nullptr;
            return false;
        }
        DWORD const lockResult = WaitForSingleObject(producerMutex, 0);
        if (lockResult != WAIT_OBJECT_0 && lockResult != WAIT_ABANDONED) {
            CloseHandle(producerMutex);
            producerMutex = nullptr;
            return false;
        }
        auto const mapName = mapObjectName(port);
        mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            security.get(),
            PAGE_READWRITE,
            0,
            DWORD(sizeof(ShmLayout)),
            mapName.c_str()
        );
        if (!mapping || (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(mapping))) {
            shutdown();
            return false;
        }
        layout = static_cast<ShmLayout*>(
            MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ShmLayout))
        );
        if (!layout) {
            shutdown();
            return false;
        }
        auto const wakeName = wakeObjectName(port);
        wakeEvent = CreateEventW(security.get(), FALSE, FALSE, wakeName.c_str());
        if (!wakeEvent ||
            (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(wakeEvent))) {
            shutdown();
            return false;
        }
        pretouchLayout(layout);
        if (layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC) {
            layout->header.protocolVersion.store(SHM_PROTOCOL_VERSION, std::memory_order_relaxed);
            layout->header.magic.store(SHM_MAGIC, std::memory_order_release);
        }
        fallbackUdp.store(false, std::memory_order_release);
        active.store(true, std::memory_order_release);
        return true;
#elif defined(__APPLE__)
        if (!ensureOwnerDir(doorbellDirPath())) return false;
        auto const lockPath = producerLockPath(port);
        lockFd = ::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lockFd < 0) return false;
        if (::flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
            ::close(lockFd);
            lockFd = -1;
            return false;
        }
        layout = openPosixShm(port);
        if (!layout) {
            shutdown();
            return false;
        }
        doorbellFd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        if (doorbellFd < 0) {
            shutdown();
            return false;
        }
        ::fcntl(doorbellFd, F_SETFL, O_NONBLOCK);
        ::fcntl(doorbellFd, F_SETFD, FD_CLOEXEC);
        auto const sockPath = doorbellSocketPath(port);
        if (sockPath.size() >= sizeof(doorbellAddr.sun_path)) {
            shutdown();
            return false;
        }
        doorbellAddr = {};
        doorbellAddr.sun_family = AF_UNIX;
        std::memcpy(doorbellAddr.sun_path, sockPath.c_str(), sockPath.size() + 1);
        pretouchLayout(layout);
        if (layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC) {
            layout->header.protocolVersion.store(SHM_PROTOCOL_VERSION, std::memory_order_relaxed);
            layout->header.magic.store(SHM_MAGIC, std::memory_order_release);
        }
        fallbackUdp.store(false, std::memory_order_release);
        active.store(true, std::memory_order_release);
        return true;
#else
        (void)port;
        return false;
#endif
    }

    void shutdown() {
        active.store(false, std::memory_order_release);
        fallbackUdp.store(false, std::memory_order_release);
        if (leakedTap.load(std::memory_order_acquire)) return;
#ifdef _WIN32
        if (layout) {
            UnmapViewOfFile(layout);
            layout = nullptr;
        }
        if (mapping) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (wakeEvent) {
            CloseHandle(wakeEvent);
            wakeEvent = nullptr;
        }
        if (producerMutex) {
            ReleaseMutex(producerMutex);
            CloseHandle(producerMutex);
            producerMutex = nullptr;
        }
#elif defined(__APPLE__)
        if (layout) {
            ::munmap(layout, sizeof(ShmLayout));
            layout = nullptr;
        }
        if (doorbellFd >= 0) {
            ::close(doorbellFd);
            doorbellFd = -1;
        }
        if (lockFd >= 0) {
            ::flock(lockFd, LOCK_UN);
            ::close(lockFd);
            lockFd = -1;
        }
#endif
    }

    bool ready() const {
        return active.load(std::memory_order_acquire);
    }

    void keepMapped() {
        leakedTap.store(true, std::memory_order_release);
    }

    void setUdpFallback(bool value) {
        fallbackUdp.store(value, std::memory_order_release);
    }

    bool udpFallback() const {
        return fallbackUdp.load(std::memory_order_acquire);
    }

    uint64_t songAckSeq() const {
        if (!layout) return 0;
        return layout->header.songAckSeq.load(std::memory_order_acquire);
    }

    uint64_t pushSong(SongLinkPacket const& packet) {
        if (!layout) return 0;
        uint64_t const written = layout->songs.push(packet);
        wakeReader();
        return written;
    }

    uint64_t pushEffects(ShmEffectsPayload const& payload) {
        if (!layout) return 0;
        uint64_t const written = layout->effects.push(payload);
        wakeReader();
        return written;
    }
};

class ShmConsumer {
    ShmLayout* layout = nullptr;
    uint64_t songReadSeq = 0;
    uint64_t effectsReadSeq = 0;
#ifdef _WIN32
    HANDLE consumerMutex = nullptr;
    bool consumerLocked = false;
    HANDLE mapping = nullptr;
    HANDLE wakeEvent = nullptr;
#elif defined(__APPLE__)
    int consumerLockFd = -1;
    int doorbellFd = -1;
    std::string doorbellPath;
#endif

    void syncOnOpen() {
        if (!layout) return;
        if (layout->header.magic.load(std::memory_order_acquire) == SHM_MAGIC) {
            songReadSeq = layout->songs.writeSeq.load(std::memory_order_acquire);
            effectsReadSeq = layout->effects.writeSeq.load(std::memory_order_acquire);
            layout->header.songAckSeq.store(songReadSeq, std::memory_order_release);
        }
        else {
            songReadSeq = 0;
            effectsReadSeq = 0;
        }
    }

public:
    ~ShmConsumer() {
        close();
    }

    bool open(int port = receiverPort()) {
        if (layout) return true;
#ifdef _WIN32
        OwnerSecurity security;
        if (!security.valid()) return false;
        auto const lockName = consumerMutexName(port);
        consumerMutex = CreateMutexW(security.get(), FALSE, lockName.c_str());
        if (!consumerMutex ||
            (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(consumerMutex))) {
            close();
            return false;
        }
        DWORD const lockResult = WaitForSingleObject(consumerMutex, 0);
        if (lockResult != WAIT_OBJECT_0 && lockResult != WAIT_ABANDONED) {
            close();
            return false;
        }
        consumerLocked = true;
        auto const mapName = mapObjectName(port);
        mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            security.get(),
            PAGE_READWRITE,
            0,
            DWORD(sizeof(ShmLayout)),
            mapName.c_str()
        );
        if (!mapping || (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(mapping))) {
            close();
            return false;
        }
        layout = static_cast<ShmLayout*>(
            MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ShmLayout))
        );
        if (!layout) {
            close();
            return false;
        }
        auto const wakeName = wakeObjectName(port);
        wakeEvent = CreateEventW(security.get(), FALSE, FALSE, wakeName.c_str());
        if (!wakeEvent ||
            (GetLastError() == ERROR_ALREADY_EXISTS && !security.verifyObject(wakeEvent))) {
            close();
            return false;
        }
        syncOnOpen();
        return true;
#elif defined(__APPLE__)
        if (!ensureOwnerDir(doorbellDirPath())) return false;
        auto const lockPath = consumerLockPath(port);
        consumerLockFd = ::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (consumerLockFd < 0) return false;
        if (::flock(consumerLockFd, LOCK_EX | LOCK_NB) != 0) {
            ::close(consumerLockFd);
            consumerLockFd = -1;
            return false;
        }
        layout = openPosixShm(port);
        if (!layout) {
            close();
            return false;
        }
        doorbellFd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        if (doorbellFd < 0) {
            close();
            return false;
        }
        ::fcntl(doorbellFd, F_SETFL, O_NONBLOCK);
        ::fcntl(doorbellFd, F_SETFD, FD_CLOEXEC);
        doorbellPath = doorbellSocketPath(port);
        sockaddr_un addr{};
        if (doorbellPath.size() >= sizeof(addr.sun_path)) {
            close();
            return false;
        }
        ::unlink(doorbellPath.c_str());
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, doorbellPath.c_str(), doorbellPath.size() + 1);
        if (::bind(doorbellFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close();
            return false;
        }
        ::chmod(doorbellPath.c_str(), 0600);
        syncOnOpen();
        return true;
#else
        (void)port;
        return false;
#endif
    }

    void close() {
        if (layout) layout->header.readerSleeping.store(0, std::memory_order_release);
        songReadSeq = 0;
        effectsReadSeq = 0;
#ifdef _WIN32
        if (layout) {
            UnmapViewOfFile(layout);
            layout = nullptr;
        }
        if (mapping) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (wakeEvent) {
            CloseHandle(wakeEvent);
            wakeEvent = nullptr;
        }
        if (consumerMutex) {
            if (consumerLocked) ReleaseMutex(consumerMutex);
            CloseHandle(consumerMutex);
            consumerMutex = nullptr;
            consumerLocked = false;
        }
#elif defined(__APPLE__)
        if (layout) {
            ::munmap(layout, sizeof(ShmLayout));
            layout = nullptr;
        }
        if (doorbellFd >= 0) {
            ::close(doorbellFd);
            doorbellFd = -1;
        }
        if (!doorbellPath.empty()) {
            ::unlink(doorbellPath.c_str());
            doorbellPath.clear();
        }
        if (consumerLockFd >= 0) {
            ::close(consumerLockFd);
            consumerLockFd = -1;
        }
#endif
    }

    bool ready() const {
        return layout != nullptr;
    }

    uint32_t protocolVersion() const {
        if (!layout || layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC) return 0;
        return layout->header.protocolVersion.load(std::memory_order_acquire);
    }

    void skipPending() {
        if (!layout || layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC) return;
        songReadSeq = layout->songs.writeSeq.load(std::memory_order_acquire);
        effectsReadSeq = layout->effects.writeSeq.load(std::memory_order_acquire);
    }

    bool hasPending() const {
        if (!layout) return false;
        if (layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC) return false;
        if (layout->header.protocolVersion.load(std::memory_order_acquire) > SHM_PROTOCOL_VERSION)
            return false;
        return layout->songs.writeSeq.load(std::memory_order_seq_cst) != songReadSeq ||
            layout->effects.writeSeq.load(std::memory_order_seq_cst) != effectsReadSeq;
    }

    void markSleeping() {
        if (!layout) return;
        layout->header.readerSleeping.store(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void clearSleeping() {
        if (layout) layout->header.readerSleeping.store(0, std::memory_order_relaxed);
    }

    void acknowledgeSongs() {
        if (layout) layout->header.songAckSeq.store(songReadSeq, std::memory_order_release);
    }

    bool popSong(SongLinkPacket& out) {
        if (!layout || layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC)
            return false;
        return layout->songs.pop(songReadSeq, out);
    }

    bool popEffects(ShmEffectsPayload& out) {
        if (!layout || layout->header.magic.load(std::memory_order_acquire) != SHM_MAGIC)
            return false;
        return layout->effects.pop(effectsReadSeq, out);
    }

#ifdef _WIN32
    HANDLE wakeHandle() const {
        return wakeEvent;
    }
#elif defined(__APPLE__)
    int doorbellHandle() const {
        return doorbellFd;
    }

    void drainDoorbell() const {
        if (doorbellFd < 0) return;
        uint8_t scratch[64];
        while (::recv(doorbellFd, scratch, sizeof(scratch), MSG_DONTWAIT) > 0) {}
    }
#endif
};

inline ShmProducer& shmLink() {
    static auto* link = new ShmProducer;
    return *link;
}
} // namespace separate_song::shm
