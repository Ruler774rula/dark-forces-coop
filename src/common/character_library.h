#pragma once
#include "net/protocol.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace df {
// Extra player characters: WAX sprite files the player downloaded and put in <game>/df_characters
// (community collections such as DF-21's). Nothing here is distributed with the mod.
//
// A WAX is usable as a player when it has what a remote player shows: a walking and a dying
// sequence with a picture for each of the 32 viewing angles, and a humanoid size.
[[nodiscard]] bool compatibleCharacter(std::span<const std::uint8_t> wax);

struct CharacterEntry {
    net::CharacterId id{};
    std::string name; // file name without extension, as shown in the character selector
    std::filesystem::path path;
};

[[nodiscard]] net::CharacterId characterId(const net::Sha256& hash);
[[nodiscard]] std::string characterIdText(net::CharacterId id); // 16 hex digits
[[nodiscard]] std::optional<net::CharacterId> parseCharacterId(std::string_view text);

// The compatible .wax files in <game>/df_characters and its sub folders. Thread safe.
class CharacterLibrary {
public:
    explicit CharacterLibrary(std::filesystem::path gameDirectory);

    void refresh();
    [[nodiscard]] std::vector<CharacterEntry> list() const;
    // Matches by content, so a renamed copy of the same file still counts.
    [[nodiscard]] std::optional<CharacterEntry> find(net::CharacterId id) const;
    [[nodiscard]] std::filesystem::path directory() const { return directory_ / "df_characters"; }
    [[nodiscard]] std::size_t rejected() const;

private:
    struct Cached {
        std::uintmax_t size{};
        std::filesystem::file_time_type time{};
        net::CharacterId id{}; // zero: not usable
    };
    std::filesystem::path directory_;
    mutable std::mutex mutex_;
    std::map<std::filesystem::path, Cached> cache_;
    std::vector<CharacterEntry> entries_;
    std::size_t rejected_{};
};
} // namespace df
