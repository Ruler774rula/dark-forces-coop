#include "common/character_library.h"
#include "common/logger.h"
#include "common/map_library.h"
#include "game/coop_manager.h"
#include "net/character_download.h"
#include "net/map_transfer.h"
#include "ui/overlay.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <mutex>

namespace {
HMODULE dllModule{};
SRWLOCK lifecycleLock = SRWLOCK_INIT;

std::filesystem::path moduleDirectory() {
    wchar_t file[32768]{};
    const auto length = GetModuleFileNameW(dllModule, file, static_cast<DWORD>(std::size(file)));
    if (!length || length == std::size(file)) return std::filesystem::current_path();
    return std::filesystem::path(file).parent_path();
}

template<class Bridge>
void bindMultiplayer(Bridge& engine, df::ui::Overlay& overlay) {
    if constexpr (requires { engine.setOpenMultiplayerCallback(std::function<void()>{}); }) {
        engine.setOpenMultiplayerCallback([&overlay] {
            overlay.setNativeMultiplayerAvailable(true);
            overlay.openMultiplayer();
        });
        const auto hooks = engine.hookStatus();
        overlay.setNativeMultiplayerAvailable(std::any_of(hooks.begin(), hooks.end(),
            [](const df::game::HookStatus& hook) { return hook.title == df::Text::DebugMainMenuButton && hook.resolved; }));
    }
}

struct Runtime {
    explicit Runtime(const std::filesystem::path& directory)
        : maps(directory), characters(directory), bridge(df::game::makeEngineBridge(&gameFrame, this)),
          manager(session, *bridge),
          overlay(session, manager, *bridge, maps, characters, directory / L"df_coop.ini") {
        maps.refresh();
        // Files an earlier version downloaded that the pack no longer keeps.
        df::net::prunePack(characters.directory() / "df21");
        characters.refresh();
        manager.setMapResolver([this](const df::net::MapRef& map) { return maps.find(map); });
        bridge->setCharacterResolver([this](df::net::CharacterId id) -> std::optional<std::filesystem::path> {
            if (const auto entry = characters.find(id)) return entry->path;
            return std::nullopt;
        });
    }

    static void gameFrame(void* context) {
        auto& self = *static_cast<Runtime*>(context);
        std::scoped_lock lock(self.gameMutex);
        if (self.stopRequested) {
            if (self.gameActive) {
                self.manager.shutdown();
                self.bridge->uninstallHooks();
            }
            self.gameActive = false;
            return;
        }
        self.gameActive = true;
        self.manager.tick(df::net::monotonicMilliseconds());
    }

    df::MapLibrary maps;
    df::CharacterLibrary characters;
    df::net::CoopSession session;
    df::net::MapServer mapServer{session, maps};
    std::unique_ptr<df::game::IEngineBridge> bridge;
    df::game::CoopManager manager;
    df::ui::Overlay overlay;
    std::mutex gameMutex;
    bool gameActive{}, stopRequested{};
    bool initialized{}, stopped{};
};

Runtime* runtime{};

// The game ends through ExitProcess when its window is closed or Quit is chosen. Tell the other
// players before the process goes: a host that vanishes silently leaves them waiting for a timeout.
void (WINAPI* originalExitProcess)(UINT){};
void WINAPI hookExitProcess(UINT code) {
    if (runtime && runtime->initialized && !runtime->stopped) {
        runtime->stopped = true;
        runtime->session.stop();
    }
    originalExitProcess(code);
}

struct LifecycleGuard {
    LifecycleGuard() { AcquireSRWLockExclusive(&lifecycleLock); }
    ~LifecycleGuard() { ReleaseSRWLockExclusive(&lifecycleLock); }
};
} // namespace

extern "C" __declspec(dllexport) BOOL WINAPI DfCoopInitialize() {
    LifecycleGuard guard;
    if (runtime) return runtime->initialized && !runtime->stopped;
    try {
        HMODULE pinned{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(dllModule), &pinned)) return FALSE;
        const auto directory = moduleDirectory();
        df::Logger::instance().open(directory / L"df_coop.log");
        runtime = new Runtime(directory);
        const auto status = MH_Initialize();
        if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            df::Logger::instance().write(df::LogLevel::error, "MinHook initialization failed");
            return FALSE;
        }
        if (const auto kernel = GetModuleHandleW(L"kernel32.dll")) {
            if (auto* exitProcess = reinterpret_cast<void*>(GetProcAddress(kernel, "ExitProcess"));
                exitProcess && MH_CreateHook(exitProcess, reinterpret_cast<void*>(&hookExitProcess),
                                             reinterpret_cast<void**>(&originalExitProcess)) == MH_OK) {
                MH_EnableHook(exitProcess);
            }
        }
        if (runtime->bridge->installHooks()) bindMultiplayer(*runtime->bridge, runtime->overlay);
        if (!runtime->overlay.install()) {
            runtime->bridge->uninstallHooks();
            df::Logger::instance().write(df::LogLevel::error, "D3D11 overlay setup failed");
            return FALSE;
        }
        if (runtime->session.discover()) runtime->session.startWorker();
        runtime->initialized = true;
        return TRUE;
    } catch (const std::exception& error) {
        if (runtime) {
            runtime->overlay.shutdown();
            runtime->bridge->uninstallHooks();
            runtime->session.stop();
        }
        df::Logger::instance().write(df::LogLevel::error, error.what());
        return FALSE;
    }
}

extern "C" __declspec(dllexport) void WINAPI DfCoopShutdown() {
    LifecycleGuard guard;
    if (!runtime || !runtime->initialized || runtime->stopped) return;
    runtime->overlay.shutdown();
    bool engineNeedsMainThread{};
    {
        std::scoped_lock lock(runtime->gameMutex);
        runtime->stopRequested = true;
        engineNeedsMainThread = runtime->gameActive;
    }
    if (!engineNeedsMainThread) runtime->bridge->uninstallHooks();
    runtime->session.stop();
    runtime->stopped = true;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) dllModule = module;
    // The pinned module is detached only at process exit. Do not join workers,
    // undo hooks, or call graphics APIs during loader-lock teardown.
    return TRUE;
}
