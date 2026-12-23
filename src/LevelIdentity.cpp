#include "LevelIdentity.hpp"
#include "PlaybackIdentity.hpp"
#include <Geode/Geode.hpp>
#include <Geode/utils/random.hpp>
#include <unordered_map>

using namespace geode::prelude;

namespace {
std::unordered_map<std::string, WeakRef<GJGameLevel>>& owners() {
    static auto map = new std::unordered_map<std::string, WeakRef<GJGameLevel>>();
    return *map;
}
} // namespace

std::string separate_song::localLevelIdentity(GJGameLevel* level) {
    static size_t nextSweep = 1024;
    if (owners().size() >= nextSweep) {
        std::erase_if(owners(), [](auto const& entry) {
            return !entry.second.lock();
        });
        nextSweep = std::max(size_t(1024), owners().size() * 2);
    }
    auto claimed = claimLevelIdentity(
        std::string(level->m_autoBackupID),
        [level](std::string const& value) {
            auto found = owners().find(value);
            if (found != owners().end()) {
                auto owner = found->second.lock();
                if (owner && owner.data() != level) return false;
            }
            owners().insert_or_assign(value, WeakRef<GJGameLevel>(level));
            return true;
        },
        [] {
            return geode::utils::random::generateUUID();
        }
    );
    if (level->m_autoBackupID != claimed) level->m_autoBackupID = claimed;
    return claimed;
}
