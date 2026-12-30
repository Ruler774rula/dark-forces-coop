#pragma once

#include "setup_text.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>

namespace df_installer {

inline constexpr const wchar_t* kUninstallerName = L"df_coop_uninstall.exe";

struct InstallOptions {
    bool mod{true};
    bool maps{true};
    [[nodiscard]] bool any() const { return mod || maps; }
};

struct ActionResult {
    bool ok{};
    std::wstring error; // translated, empty on success
};

// logged is false for steps that repeat, such as the character count.
using ProgressCallback = std::function<void(int percent, const std::wstring& step, bool logged)>;

// e.g. "0.7.0", from the same version code the mod sends over the network.
std::wstring VersionText();

// The payload is a resource. The uninstaller is this same program without it.
bool HasPayload();

// The Steam folder of the game, or an empty path.
std::filesystem::path DetectSteamGameDir();

// None when the folder holds the game, otherwise why it does not.
enum class FolderProblem { None, Empty, Missing, NotGame };
FolderProblem CheckGameDir(const std::filesystem::path& gameDir);

bool IsGameRunning();
bool IsModInstalled(const std::filesystem::path& gameDir);

// What the last install recorded for Windows' list of installed apps.
struct Registration {
    std::filesystem::path gameDir;
    std::wstring language;
};
Registration ReadRegistration();

ActionResult RunInstall(const std::filesystem::path& gameDir, const InstallOptions& options, const ProgressCallback& progress);

// Removes the mod (and restores any legacy backup from older versions). Maps, characters and settings stay.
ActionResult RunRemove(const std::filesystem::path& gameDir, const ProgressCallback& progress);

} // namespace df_installer
