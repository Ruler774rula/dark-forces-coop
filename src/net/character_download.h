#pragma once
#include "common/character_library.h"
#include "common/localization.h"

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace df::net {
// Whether a DF-21 sprite is one of the hand-picked soldiers the pack keeps (see df21_soldiers.inc).
[[nodiscard]] bool approvedSoldier(CharacterId id);

// How many characters the pack has.
[[nodiscard]] std::size_t packSize();

// Deletes from the pack folder (<game>/df_characters/df21) every WAX that is not one of the pack's characters
// (files an earlier version kept). Returns how many went.
std::size_t prunePack(const std::filesystem::path& folder);

// Fetches the pack's hand-picked WAX files from DF-21 when the player asks, into
// <game>/df_characters/df21, skipping those already there. Nothing is bundled with the mod, and the
// files stay the property of their authors. The only data sent are the file requests.
class CharacterDownloader {
public:
    enum class State { idle, catalog, files, done, failed, cancelled };
    struct Status {
        State state{State::idle};
        std::size_t total{}, checked{}, added{}, failed{};
        Text error{Text::None};
    };
    explicit CharacterDownloader(CharacterLibrary& library, std::wstring host = L"df-21.net");
    ~CharacterDownloader();
    CharacterDownloader(const CharacterDownloader&) = delete;
    CharacterDownloader& operator=(const CharacterDownloader&) = delete;

    bool start(); // false while a run is in progress
    void cancel();
    [[nodiscard]] Status status() const;
    [[nodiscard]] bool running() const;

private:
    void run(std::stop_token stop);
    void set(State state, Text error = Text::None);
    CharacterLibrary& library_;
    std::wstring host_;
    mutable std::mutex mutex_;
    Status status_;
    std::jthread thread_;
};
} // namespace df::net
