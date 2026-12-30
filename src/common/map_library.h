#pragma once
#include "net/protocol.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace df {
inline constexpr std::uint32_t kMaxMapSize = 64u << 20;

[[nodiscard]] std::optional<net::Sha256> sha256File(const std::filesystem::path& path);
[[nodiscard]] std::string toHex(const net::Sha256& hash);
// Identifies a custom map to the engine bridge; empty for the campaign.
[[nodiscard]] std::string mapId(const net::MapRef& map);
// Structural check of a GOB archive: header, directory and entry bounds.
[[nodiscard]] bool validGob(const std::filesystem::path& path);

// The missions a custom archive brings.
struct MapContents {
    std::uint16_t levels{1};         // bit n: the engine's mission n, as in net::MapRef
    std::vector<std::string> titles; // by mission number, from JEDI.LVL; empty without one
    bool hoth{};
};
// A mission belongs to the archive when its .LEV is inside. The list of missions is the
// archive's JEDI.LVL, or the campaign's for a mod that only replaces some of its levels.
[[nodiscard]] MapContents mapContents(const std::filesystem::path& gob);

struct MapEntry {
    net::MapRef ref;
    std::filesystem::path path;
    std::vector<std::string> titles;
};

// Custom missions found in the game folder (loose .gob files) and in <game>/df_maps,
// where downloads are stored. Thread safe.
class MapLibrary {
public:
    explicit MapLibrary(std::filesystem::path gameDirectory);

    void refresh();
    [[nodiscard]] std::vector<MapEntry> list() const;
    // Matches by content, so a renamed copy still counts.
    [[nodiscard]] std::optional<std::filesystem::path> find(const net::MapRef& map) const;
    [[nodiscard]] std::filesystem::path downloadDirectory() const { return directory_ / "df_maps"; }
    // Moves a finished download into the library. Never overwrites a different file.
    bool install(const std::filesystem::path& downloaded, const net::MapRef& map);

private:
    struct Cached {
        std::uintmax_t size{};
        std::filesystem::file_time_type time{};
        std::optional<net::MapRef> ref; // empty: not a usable map
        std::vector<std::string> titles;
    };
    std::filesystem::path directory_;
    mutable std::mutex mutex_;
    std::map<std::filesystem::path, Cached> cache_;
    std::vector<MapEntry> entries_;
};
} // namespace df
