#include "installer_core.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <map>
#include <thread>
#include <vector>

namespace df_installer {

namespace {

constexpr const wchar_t* kGameFolderName = L"STAR WARS Dark Forces Remaster";
constexpr const wchar_t* kBackupDirName = L"df_backup_original_ships";
constexpr const wchar_t* kUninstallKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DarkForcesRemasterCoop";
constexpr WORD kPackResourceId = 101;
constexpr DWORD kCompressAlgorithmLzms = 5;

constexpr std::array kGameExes{L"khonsu_Shipping_Steam_x64.exe", L"dark.exe"};
constexpr std::array kModFiles{L"dxgi.dll", L"df_coop.dll"};
constexpr std::array kMapFiles{L"HOTHBASE.gob", L"DTHSTAR.gob"};
constexpr std::array kLegacyBackupArchives{L"dark.gob", L"enhanced.gob", L"textures.gob"};

struct PackEntry {
    std::string relPath; // e.g. "mod_coop/dxgi.dll"
    std::uint32_t rawSize{};
    const std::uint8_t* compPtr{};
    std::uint32_t compSize{};
};

// Ends an action with a translated message.
struct SetupError {
    std::wstring message;
};

std::uint16_t ReadLe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t ReadLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

std::string Narrow(std::wstring_view text) {
    std::string out;
    for (const wchar_t ch : text) out.push_back(static_cast<char>(ch & 0x7F));
    return out;
}

bool ParseEmbeddedPack(std::vector<PackEntry>& out) {
    out.clear();
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(kPackResourceId), RT_RCDATA);
    if (!res) return false;
    const DWORD totalSize = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    if (!loaded || totalSize < 12) return false;
    const auto* base = static_cast<const std::uint8_t*>(LockResource(loaded));
    if (!base) return false;

    if (std::memcmp(base, "DFPK", 4) != 0) return false;
    const std::uint32_t version = ReadLe32(base + 4);
    const std::uint32_t count = ReadLe32(base + 8);
    if (version != 1 || count == 0 || count > 4096) return false;

    std::size_t off = 12;
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (off + 2 > totalSize) return false;
        const std::uint16_t pathLen = ReadLe16(base + off);
        off += 2;
        if (off + pathLen + 8 > totalSize) return false;
        PackEntry e;
        e.relPath.assign(reinterpret_cast<const char*>(base + off), pathLen);
        off += pathLen;
        e.rawSize = ReadLe32(base + off);
        e.compSize = ReadLe32(base + off + 4);
        off += 8;
        if (off + e.compSize > totalSize) return false;
        e.compPtr = base + off;
        off += e.compSize;
        out.push_back(std::move(e));
    }
    return true;
}

std::vector<std::uint8_t> Decompress(const PackEntry& entry) {
    using CreateDecompFn = BOOL(WINAPI*)(DWORD, void*, HANDLE*);
    using DecompFn = BOOL(WINAPI*)(HANDLE, LPCVOID, SIZE_T, PVOID, SIZE_T, PSIZE_T);
    using CloseDecompFn = BOOL(WINAPI*)(HANDLE);
    static const HMODULE cabinet = LoadLibraryExW(L"cabinet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto find = [](const char* name) { return reinterpret_cast<void*>(GetProcAddress(cabinet, name)); };
    static const auto create = cabinet ? reinterpret_cast<CreateDecompFn>(find("CreateDecompressor")) : nullptr;
    static const auto decompress = cabinet ? reinterpret_cast<DecompFn>(find("Decompress")) : nullptr;
    static const auto close = cabinet ? reinterpret_cast<CloseDecompFn>(find("CloseDecompressor")) : nullptr;

    HANDLE handle = nullptr;
    std::vector<std::uint8_t> out(entry.rawSize);
    SIZE_T written = 0;
    if (!create || !decompress || !close || !create(kCompressAlgorithmLzms, nullptr, &handle)) throw SetupError{Tr(Msg::ErrorDamaged)};
    const BOOL ok = decompress(handle, entry.compPtr, entry.compSize, out.data(), out.size(), &written);
    close(handle);
    if (!ok || written != out.size()) throw SetupError{Tr(Msg::ErrorDamaged)};
    return out;
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

std::wstring FormatLastError(DWORD code) {
    wchar_t* msg = nullptr;
    const DWORD flags =
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::wstring out;
    if (len > 0 && msg != nullptr) {
        out.assign(msg, len);
        while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n' || out.back() == L' ')) {
            out.pop_back();
        }
        LocalFree(msg);
    } else {
        out = L"Windows error " + std::to_wstring(code);
    }
    return out;
}

std::wstring ReadRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD sizeBytes = 0;
    std::wstring out;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &sizeBytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && sizeBytes >= sizeof(wchar_t)) {
        out.resize(sizeBytes / sizeof(wchar_t));
        if (RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(out.data()),
                             &sizeBytes) == ERROR_SUCCESS) {
            while (!out.empty() && out.back() == L'\0') out.pop_back();
        } else {
            out.clear();
        }
    }
    RegCloseKey(key);
    return out;
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::vector<std::filesystem::path> ParseSteamLibraryFolders(const std::filesystem::path& steamRoot) {
    std::vector<std::filesystem::path> libs;
    if (steamRoot.empty()) return libs;
    libs.push_back(steamRoot);

    const auto vdfPath = steamRoot / L"steamapps" / L"libraryfolders.vdf";
    std::ifstream in(vdfPath);
    if (!in) return libs;

    std::string line;
    while (std::getline(in, line)) {
        // Look for lines like:  "path"   "E:\\SteamLibrary"
        const auto keyPos = line.find("\"path\"");
        if (keyPos == std::string::npos) continue;
        const auto firstQuote = line.find('"', keyPos + 6);
        if (firstQuote == std::string::npos) continue;
        const auto secondQuote = line.find('"', firstQuote + 1);
        if (secondQuote == std::string::npos) continue;

        std::string raw = line.substr(firstQuote + 1, secondQuote - firstQuote - 1);
        std::string unescaped;
        unescaped.reserve(raw.size());
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
                unescaped.push_back('\\');
                ++i;
            } else {
                unescaped.push_back(raw[i]);
            }
        }
        if (!unescaped.empty()) {
            libs.emplace_back(Utf8ToWide(unescaped));
        }
    }
    return libs;
}

[[noreturn]] void ThrowWriteError(const std::filesystem::path& file, DWORD code) {
    throw SetupError{Tr(Msg::ErrorWrite, {file.filename().wstring(), FormatLastError(code)})};
}

std::filesystem::path TempName(const std::filesystem::path& target) {
    auto temp = target;
    temp += L".dfcoop_tmp";
    return temp;
}

void MoveIntoPlace(const std::filesystem::path& from, const std::filesystem::path& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
    const DWORD code = GetLastError();
    if (from.extension() == L".dfcoop_tmp") DeleteFileW(from.c_str());
    ThrowWriteError(to, code);
}

void MakeFolder(const std::filesystem::path& folder) {
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec) ThrowWriteError(folder, static_cast<DWORD>(ec.value()));
}

void WriteFileSafely(const std::filesystem::path& target, const std::vector<std::uint8_t>& bytes) {
    MakeFolder(target.parent_path());
    const auto temp = TempName(target);
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) ThrowWriteError(target, GetLastError());
    DWORD written = 0;
    const BOOL ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    const DWORD code = ok ? ERROR_WRITE_FAULT : GetLastError();
    CloseHandle(file);
    if (!ok || written != bytes.size()) {
        DeleteFileW(temp.c_str());
        ThrowWriteError(target, code);
    }
    MoveIntoPlace(temp, target);
}

// The uninstaller that started this copy may need a moment to exit, so give a locked file some seconds.
void RemoveFile(const std::filesystem::path& file) {
    for (int attempt = 0;; ++attempt) {
        if (DeleteFileW(file.c_str())) return;
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return;
        if (attempt == 50) throw SetupError{Tr(Msg::ErrorRemove, {file.filename().wstring(), FormatLastError(code)})};
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void Register(const std::filesystem::path& gameDir, std::uint64_t bytes) {
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
    const auto text = [&](const wchar_t* name, const std::wstring& value) {
        if (status == ERROR_SUCCESS) {
            status = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                                    static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        }
    };
    const auto number = [&](const wchar_t* name, DWORD value) {
        if (status == ERROR_SUCCESS) {
            status = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
        }
    };
    const auto uninstaller = (gameDir / kUninstallerName).wstring();
    text(L"DisplayName", L"Dark Forces Remaster Co-op");
    text(L"DisplayVersion", VersionText());
    text(L"Publisher", L"Ruler774rula");
    text(L"DisplayIcon", uninstaller);
    text(L"UninstallString", L"\"" + uninstaller + L"\"");
    text(L"InstallLocation", gameDir.wstring());
    text(L"URLInfoAbout", L"https://github.com/Ruler774rula/dark-forces-coop");
    text(L"SetupLanguage", CurrentLanguage().code);
    number(L"EstimatedSize", static_cast<DWORD>(bytes / 1024));
    number(L"NoModify", 1);
    number(L"NoRepair", 1);
    if (key) RegCloseKey(key);
    if (status != ERROR_SUCCESS) ThrowWriteError(L"HKCU", static_cast<DWORD>(status));
}

void RequireGame(const std::filesystem::path& gameDir) {
    switch (CheckGameDir(gameDir)) {
        case FolderProblem::None: break;
        case FolderProblem::Empty: throw SetupError{Tr(Msg::FolderEmpty)};
        case FolderProblem::Missing: throw SetupError{Tr(Msg::FolderMissing)};
        case FolderProblem::NotGame: throw SetupError{Tr(Msg::FolderNotGame)};
    }
    if (IsGameRunning()) throw SetupError{Tr(Msg::GameRunning)};
}

} // namespace

std::wstring VersionText() {
    return std::to_wstring(DF_VERSION_CODE / 10000) + L"." + std::to_wstring(DF_VERSION_CODE / 100 % 100) + L"." +
           std::to_wstring(DF_VERSION_CODE % 100);
}

bool HasPayload() {
    return FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kPackResourceId), RT_RCDATA) != nullptr;
}

std::filesystem::path DetectSteamGameDir() {
    std::vector<std::filesystem::path> candidates;

    const std::wstring steamUser = ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    const std::wstring steamMachine =
        ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");

    auto addLibs = [&](const std::wstring& root) {
        if (root.empty()) return;
        for (const auto& lib : ParseSteamLibraryFolders(std::filesystem::path(root))) {
            candidates.push_back(lib / L"steamapps" / L"common" / kGameFolderName);
        }
    };
    addLibs(steamUser);
    addLibs(steamMachine);

    // Common fallback drives and GOG path.
    for (wchar_t drive : std::wstring(L"CDEFGH")) {
        const std::wstring root(1, drive);
        candidates.push_back(std::filesystem::path(root + L":\\Program Files (x86)\\Steam\\steamapps\\common") /
                             kGameFolderName);
        candidates.push_back(std::filesystem::path(root + L":\\SteamLibrary\\steamapps\\common") /
                             kGameFolderName);
        candidates.push_back(std::filesystem::path(root + L":\\Steam\\steamapps\\common") / kGameFolderName);
        candidates.push_back(std::filesystem::path(root + L":\\GOG Games") / kGameFolderName);
    }

    for (const auto& cand : candidates) {
        std::error_code ec;
        if (std::filesystem::is_directory(cand, ec)) {
            if (CheckGameDir(cand) == FolderProblem::None) {
                return cand.lexically_normal();
            }
        }
    }
    return {};
}

bool IsGameRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool running = false;
    if (Process32FirstW(snap, &entry)) {
        do {
            const std::wstring exeName(entry.szExeFile);
            if (EqualsIgnoreCase(exeName, L"khonsu_Shipping_Steam_x64.exe") ||
                EqualsIgnoreCase(exeName, L"dark.exe")) {
                running = true;
                break;
            }
        } while (Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return running;
}

FolderProblem CheckGameDir(const std::filesystem::path& gameDir) {
    if (gameDir.empty()) return FolderProblem::Empty;
    std::error_code ec;
    if (!std::filesystem::is_directory(gameDir, ec)) return FolderProblem::Missing;
    const auto has = [&](const std::filesystem::path& name) { return std::filesystem::is_regular_file(gameDir / name, ec); };
    const bool exe = std::any_of(kGameExes.begin(), kGameExes.end(), has);
    const bool archives = has(L"dark.gob");
    return exe && archives ? FolderProblem::None : FolderProblem::NotGame;
}

bool IsModInstalled(const std::filesystem::path& gameDir) {
    std::error_code ec;
    return CheckGameDir(gameDir) == FolderProblem::None &&
           (std::filesystem::is_regular_file(gameDir / L"df_coop.dll", ec) ||
            std::filesystem::is_regular_file(gameDir / kUninstallerName, ec));
}

Registration ReadRegistration() {
    return {ReadRegistryString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation"),
            ReadRegistryString(HKEY_CURRENT_USER, kUninstallKey, L"SetupLanguage")};
}

ActionResult RunInstall(const std::filesystem::path& gameDir, const InstallOptions& options, const ProgressCallback& progress) {
    ActionResult result;
    try {
        RequireGame(gameDir);
        std::vector<PackEntry> entries;
        if (!ParseEmbeddedPack(entries)) throw SetupError{Tr(Msg::ErrorDamaged)};
        std::map<std::string, const PackEntry*> pack; // sorted, so archives are always patched in the same order
        for (const auto& entry : entries) pack[ToLowerAscii(entry.relPath)] = &entry;
        const auto packed = [&](std::string_view folder, std::wstring_view name) -> const PackEntry& {
            const auto found = pack.find(ToLowerAscii(std::string(folder) + "/" + Narrow(name)));
            if (found == pack.end()) throw SetupError{Tr(Msg::ErrorDamaged)};
            return *found->second;
        };
        std::uint64_t size = 0;
        const auto install = [&](int percent, std::string_view folder, const wchar_t* name, const std::filesystem::path& target) {
            const auto& entry = packed(folder, name);
            progress(percent, Tr(Msg::StepCopy, {name}), true);
            WriteFileSafely(target / name, Decompress(entry));
            size += entry.rawSize;
        };

        // The uninstaller goes first, so an installation that stops halfway can still be removed.
        install(3, "uninstall", kUninstallerName, gameDir);
        Register(gameDir, size);

        if (options.mod) {
            int percent = 15;
            for (const auto* file : kModFiles) {
                install(percent, "mod_coop", file, gameDir);
                percent += 20;
            }
        }
        if (options.maps) {
            int percent = 55;
            for (const auto* file : kMapFiles) {
                install(percent, "df_maps", file, gameDir / L"df_maps");
                percent += 20;
            }
        }
        Register(gameDir, size);
        progress(100, Tr(Msg::StepDone), true);
        result.ok = true;
    } catch (const SetupError& error) {
        result.error = error.message;
    } catch (const std::bad_alloc&) {
        result.error = FormatLastError(ERROR_NOT_ENOUGH_MEMORY);
    }
    return result;
}

ActionResult RunRemove(const std::filesystem::path& gameDir, const ProgressCallback& progress) {
    ActionResult result;
    try {
        RequireGame(gameDir);
        std::error_code ec;
        // Restore any legacy GOB backups created by versions prior to 0.7.0.
        const auto backupDir = gameDir / kBackupDirName;
        int percent = 10;
        for (const auto* archive : kLegacyBackupArchives) {
            if (std::filesystem::is_regular_file(backupDir / archive, ec)) {
                progress(percent, Tr(Msg::StepRestore, {archive}), true);
                MoveIntoPlace(backupDir / archive, gameDir / archive);
            }
            percent += 20;
        }
        RemoveDirectoryW(backupDir.c_str()); // only when nothing else is in it
        for (const auto* file : kModFiles) {
            progress(80, Tr(Msg::StepRemove, {file}), true);
            RemoveFile(gameDir / file);
        }
        progress(90, Tr(Msg::StepRemove, {kUninstallerName}), true);
        RemoveFile(gameDir / kUninstallerName);
        const auto registered = ReadRegistration().gameDir;
        if (!registered.empty() && (std::filesystem::equivalent(registered, gameDir, ec) || ec)) {
            RegDeleteKeyW(HKEY_CURRENT_USER, kUninstallKey);
        }
        progress(100, Tr(Msg::StepDone), true);
        result.ok = true;
    } catch (const SetupError& error) {
        result.error = error.message;
    }
    return result;
}

} // namespace df_installer
