#include "ui/overlay.h"
#include "ui/game_assets.h"

#include "common/config.h"
#include "common/logger.h"
#include "common/thread_queue.h"
#include "game/coop_manager.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <MinHook.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <utility>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace df::ui {
namespace {
using Microsoft::WRL::ComPtr;
using Present = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Resize = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using SdlPollEvent = int (*)(void*);
using SdlSetRelativeMouseMode = int (*)(int);
using SdlSetWindowGrab = void (*)(void*, int);
using SdlShowCursor = int (*)(int);
using SdlWarpMouseInWindow = void (*)(void*, int, int);
using SdlGetRelativeMouseState = std::uint32_t (*)(int*, int*);
using SdlGetMouseState = std::uint32_t (*)(int*, int*);
constexpr std::size_t kPresentIndex = 8, kResizeIndex = 13;
constexpr ImVec4 kAmber{1.0f, 0.73f, 0.30f, 1.0f};
constexpr ImVec4 kCyan{0.29f, 0.83f, 0.89f, 1.0f};
constexpr ImVec4 kGreen{0.49f, 0.84f, 0.55f, 1.0f};
constexpr std::array kCharacters{
    "Comando", "Crix Madine", "Boba Fett", "Soldado de asalto",
    "Oficial imperial", "Ree-Yees", "Bossk", "Guardia gamorreano"
};
constexpr std::array kMissions{
    "Base secreta", "Talay: base Tak", "Ciudad de Anoat", "Centro de investigación",
    "Minas de Gromas", "Centro de detención", "Ramsees Hed", "Fábrica de robótica",
    "Nar Shaddaa", "Nave de Jabba", "Ciudad Imperial", "Estación de combustible",
    "Executor", "Arc Hammer"
};
constexpr std::array kDifficulty{"Fácil", "Medio", "Difícil"};

template<class Snapshot>
bool inMainMenu(const Snapshot& local) {
    if constexpr (requires { local.inMainMenu; }) return local.inMainMenu;
    return !local.loaded && !local.loading;
}

ImTextureID textureId(const GameTexture& texture) {
    return reinterpret_cast<ImTextureID>(texture.view.Get());
}


struct WindowMessage {
    HWND window{};
    UINT message{};
    WPARAM wParam{};
    LPARAM lParam{};
};
struct SdlKeyboardEvent {
    std::uint32_t type{}, timestamp{}, windowId{};
    std::uint8_t state{}, repeat{}, padding1{}, padding2{};
    std::int32_t scancode{}, symbol{};
    std::uint16_t modifiers{}, padding3{};
    std::uint32_t unused{};
};
struct SdlEvent {
    SdlKeyboardEvent key;
    std::array<std::uint8_t, 24> padding{};
};
static_assert(sizeof(SdlEvent) == 56 && offsetof(SdlKeyboardEvent, symbol) == 20);

struct VtableTargets { void* present{}; void* resize{}; };

VtableTargets findTargets() {
    const auto window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 32, 32,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return {};

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = desc.BufferDesc.Height = 32;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGISwapChain> chain;
    auto create = [&](D3D_DRIVER_TYPE type) {
        return D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
            &desc, chain.ReleaseAndGetAddressOf(), nullptr, nullptr, nullptr);
    };
    VtableTargets result;
    if (SUCCEEDED(create(D3D_DRIVER_TYPE_HARDWARE)) || SUCCEEDED(create(D3D_DRIVER_TYPE_WARP))) {
        const auto* table = *reinterpret_cast<void***>(chain.Get());
        result = {table[kPresentIndex], table[kResizeIndex]};
    }
    chain.Reset();
    DestroyWindow(window);
    return result;
}

ImVec4 color(net::Color bytes) {
    return {bytes[0] / 255.0f, bytes[1] / 255.0f, bytes[2] / 255.0f, 1};
}

void theme() {
    ImGui::StyleColorsDark();
    auto& style = ImGui::GetStyle();
    style.WindowRounding = 7;
    style.FrameRounding = 4;
    style.TabRounding = 4;
    style.WindowPadding = {14, 14};
    style.ItemSpacing = {9, 7};
    style.Colors[ImGuiCol_WindowBg] = {0.055f, 0.063f, 0.073f, 0.97f};
    style.Colors[ImGuiCol_ChildBg] = {0.08f, 0.09f, 0.10f, 1.0f};
    style.Colors[ImGuiCol_TitleBgActive] = {0.19f, 0.14f, 0.075f, 1.0f};
    style.Colors[ImGuiCol_Header] = {0.27f, 0.21f, 0.11f, 1.0f};
    style.Colors[ImGuiCol_HeaderHovered] = {0.34f, 0.25f, 0.12f, 1.0f};
    style.Colors[ImGuiCol_CheckMark] = kCyan;
    style.Colors[ImGuiCol_SliderGrab] = kAmber;
    style.Colors[ImGuiCol_Button] = {0.15f, 0.23f, 0.27f, 1.0f};
    style.Colors[ImGuiCol_ButtonHovered] = {0.19f, 0.35f, 0.39f, 1.0f};
    style.Colors[ImGuiCol_ButtonActive] = {0.19f, 0.42f, 0.46f, 1.0f};
    style.Colors[ImGuiCol_TabSelected] = {0.26f, 0.20f, 0.10f, 1.0f};
    style.Colors[ImGuiCol_TabHovered] = {0.34f, 0.25f, 0.12f, 1.0f};
}
} // namespace

class Overlay::Impl {
public:
    Impl(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
         std::filesystem::path configPath)
        : session_(session), manager_(manager), engine_(engine), configPath_(std::move(configPath)),
          config_(Config::load(configPath_)) {
        std::snprintf(name_, sizeof(name_), "%s", config_.identity.name.c_str());
        std::snprintf(address_, sizeof(address_), "%s", config_.lastIp.c_str());
        hostPort_ = joinPort_ = config_.port;
        tint_ = color(config_.identity.color);
        if (const char* ctrl = std::getenv("DF_COOP_CONTROL_FILE"); ctrl && *ctrl) {
            controlPath_ = ctrl;
        }
    }

    bool install() {
        targets_ = findTargets();
        if (!targets_.present || !targets_.resize) {
            Logger::instance().write(LogLevel::error, "Could not locate D3D11 swap-chain methods");
            return false;
        }
        void* presentAddress{};
        void* resizeAddress{};
        if (MH_CreateHook(targets_.present, std::bit_cast<void*>(&onPresent), &presentAddress) != MH_OK) return false;
        if (MH_CreateHook(targets_.resize, std::bit_cast<void*>(&onResize), &resizeAddress) != MH_OK) {
            MH_RemoveHook(targets_.present);
            return false;
        }
        realPresent_ = std::bit_cast<Present>(presentAddress);
        realResize_ = std::bit_cast<Resize>(resizeAddress);
        installed_ = true;
        active_.store(this, std::memory_order_release);
        rendering_.store(true, std::memory_order_release);
        if (MH_QueueEnableHook(targets_.present) != MH_OK ||
            MH_QueueEnableHook(targets_.resize) != MH_OK || MH_ApplyQueued() != MH_OK) {
            shutdown();
            return false;
        }
        Logger::instance().write(LogLevel::info, "D3D11 Present and ResizeBuffers hooks installed");
        installSdlInputHooks();
        companionThread_ = std::thread([this] { runCompanionFallback(); });
        return true;
    }

    void openMultiplayer() { openMultiplayerRequested_ = true; }
    void setNativeMultiplayerAvailable(bool available) { nativeMultiplayerAvailable_ = available; }

    void shutdown() {
        rendering_.store(false, std::memory_order_release);
        if (companionThread_.joinable()) companionThread_.join();
        uninstallSdlInputHooks();
        if (installed_) {
            MH_QueueDisableHook(targets_.present);
            MH_QueueDisableHook(targets_.resize);
            MH_ApplyQueued();
            installed_ = false;
        }
        std::scoped_lock lock(renderMutex_);
        releaseGraphics();
        // Keep the trampolines and WndProc chain valid for callbacks already in flight.
    }

private:
    static inline thread_local bool inCompanionPresent_{};

    void setScreen(OverlayScreen screen) {
        screen_ = screen;
        if (screen != OverlayScreen::None) chatOpen_ = false;
    }

    bool menuVisible() const { return screen_.load() != OverlayScreen::None; }

    void toggleQuickMenu() {
        const auto current = screen_.load();
        if (current == OverlayScreen::QuickMenu) setScreen(previousScreen_.exchange(OverlayScreen::None));
        else {
            previousScreen_ = current;
            setScreen(OverlayScreen::QuickMenu);
        }
    }

    void closeChat() {
        chatOpen_ = false;
        chatInput_[0] = 0;
    }


    void installSdlInputHooks() {
        HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
        if (!sdl) return;
        auto hookSdl = [&](const char* name, void* detour, auto& original) {
            void* target = reinterpret_cast<void*>(GetProcAddress(sdl, name));
            if (!target) return;
            void* orig{};
            if (MH_CreateHook(target, detour, &orig) == MH_OK && MH_QueueEnableHook(target) == MH_OK) {
                original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(orig);
                sdlHooked_.push_back(target);
            }
        };
        hookSdl("SDL_PollEvent", reinterpret_cast<void*>(&onSdlPollEvent), realSdlPollEvent_);
        hookSdl("SDL_SetRelativeMouseMode", reinterpret_cast<void*>(&onSdlSetRelativeMouseMode), realSdlSetRelative_);
        hookSdl("SDL_SetWindowGrab", reinterpret_cast<void*>(&onSdlSetWindowGrab), realSdlSetGrab_);
        hookSdl("SDL_ShowCursor", reinterpret_cast<void*>(&onSdlShowCursor), realSdlShowCursor_);
        hookSdl("SDL_WarpMouseInWindow", reinterpret_cast<void*>(&onSdlWarpMouseInWindow), realSdlWarpMouse_);
        hookSdl("SDL_GetRelativeMouseState", reinterpret_cast<void*>(&onSdlGetRelativeMouseState), realSdlGetRelMouse_);
        hookSdl("SDL_GetMouseState", reinterpret_cast<void*>(&onSdlGetMouseState), realSdlGetMouse_);
        if (!sdlHooked_.empty()) {
            MH_ApplyQueued();
            Logger::instance().write(LogLevel::info,
                "SDL2 input isolation hooks installed (" + std::to_string(sdlHooked_.size()) + ")");
        }
    }

    void uninstallSdlInputHooks() {
        for (void* target : sdlHooked_) MH_QueueDisableHook(target);
        if (!sdlHooked_.empty()) MH_ApplyQueued();
        sdlHooked_.clear();
    }

    // Runs strictly on the SDL main thread inside SDL_PollEvent so mouse grab,
    // relative mode, and cursor visibility switch cleanly without thread races.
    void syncSdlInputMode() {
        const bool show = menuVisible();
        if (show == sdlLastVisible_) return;
        sdlLastVisible_ = show;
        if (show) {
            if (realSdlSetRelative_) realSdlSetRelative_(0);
            if (realSdlSetGrab_ && sdlGrabWindow_) realSdlSetGrab_(sdlGrabWindow_, 0);
            if (realSdlShowCursor_) realSdlShowCursor_(1);
            ClipCursor(nullptr);
            for (int i = 0; i < 8 && ShowCursor(TRUE) < 0; ++i) {}
        } else {
            if (realSdlSetRelative_) realSdlSetRelative_(sdlWantRelative_.load(std::memory_order_acquire));
            if (realSdlSetGrab_ && sdlGrabWindow_) realSdlSetGrab_(sdlGrabWindow_, sdlWantGrab_.load(std::memory_order_acquire));
            if (realSdlShowCursor_) realSdlShowCursor_(sdlWantCursor_.load(std::memory_order_acquire));
        }
    }

    static bool isSdlInputEvent(std::uint32_t type) {
        return (type >= 0x300u && type <= 0x305u) || // keyboard / text input
               (type >= 0x400u && type <= 0x403u) || // mouse motion / buttons / wheel
               (type >= 0x600u && type <= 0x655u);   // joystick / gamepad
    }

    static int onSdlPollEvent(void* event) {
        auto* self = active_.load(std::memory_order_acquire);
        if (!self || !self->rendering_.load() || !event) return realSdlPollEvent_(event);
        self->syncSdlInputMode();
        // Release keys already delivered to gameplay before suppressing subsequent
        // key events so opening chat with a movement key held cannot leave it stuck.
        if (self->menuVisible() || self->chatOpen_.load()) {
            for (auto& key : self->sdlPressedKeys_) {
                if (key.type) {
                    key.type = 0x301u;
                    key.state = key.repeat = 0;
                    std::memcpy(event, &key, sizeof(key));
                    key = {};
                    return 1;
                }
            }
        }
        while (realSdlPollEvent_(event)) {
            std::uint32_t type{};
            std::memcpy(&type, event, sizeof(type));
            const bool keyboard = type >= 0x300u && type <= 0x305u;
            SdlKeyboardEvent key{};
            if (type == 0x300u || type == 0x301u) {
                std::memcpy(&key, event, sizeof(key));
                if (type == 0x300u && !key.repeat && self->chatEligible_.load() && !self->menuVisible() &&
                    !self->chatOpen_.load() && (key.symbol == 't' || key.symbol == 'y')) {
                    self->chatOpen_ = true;
                }
            }
            if ((self->menuVisible() && isSdlInputEvent(type)) ||
                (keyboard && self->chatOpen_.load()) ||
                (type >= 0x400u && type <= 0x403u && self->captureMouse_.load())) continue;
            if (key.type && key.scancode >= 0 && key.scancode < static_cast<int>(self->sdlPressedKeys_.size())) {
                self->sdlPressedKeys_[key.scancode] = type == 0x300u ? key : SdlKeyboardEvent{};
            }
            return 1;
        }
        return 0;
    }

    static int onSdlSetRelativeMouseMode(int enabled) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self) {
            self->sdlWantRelative_.store(enabled, std::memory_order_release);
            if (self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
                return realSdlSetRelative_(0);
            }
        }
        return realSdlSetRelative_(enabled);
    }

    static void onSdlSetWindowGrab(void* window, int grabbed) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self) {
            self->sdlGrabWindow_ = window;
            self->sdlWantGrab_.store(grabbed, std::memory_order_release);
            if (self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
                realSdlSetGrab_(window, 0);
                return;
            }
        }
        realSdlSetGrab_(window, grabbed);
    }

    static int onSdlShowCursor(int toggle) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self) {
            if (toggle >= 0) self->sdlWantCursor_.store(toggle, std::memory_order_release);
            if (self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
                return realSdlShowCursor_(1);
            }
        }
        return realSdlShowCursor_(toggle);
    }

    static void onSdlWarpMouseInWindow(void* window, int x, int y) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
            return; // Never recenter cursor while user interacts with the F9 menu.
        }
        realSdlWarpMouse_(window, x, y);
    }

    static std::uint32_t onSdlGetRelativeMouseState(int* x, int* y) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
            realSdlGetRelMouse_(nullptr, nullptr); // Drain delta so closing F9 does not snap camera.
            if (x) *x = 0;
            if (y) *y = 0;
            return 0;
        }
        return realSdlGetRelMouse_(x, y);
    }

    static std::uint32_t onSdlGetMouseState(int* x, int* y) {
        auto* self = active_.load(std::memory_order_acquire);
        const auto buttons = realSdlGetMouse_(x, y);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) {
            return 0;
        }
        return buttons;
    }

    static HRESULT STDMETHODCALLTYPE onPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && !inCompanionPresent_ && self->rendering_.load(std::memory_order_acquire) &&
            !(flags & DXGI_PRESENT_TEST)) {
            self->nativePresentSeen_.store(true, std::memory_order_release);
            self->draw(chain);
        }
        const auto result = realPresent_(chain, sync, flags);
        if (self && !inCompanionPresent_ && (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET)) {
            std::scoped_lock lock(self->renderMutex_);
            if (self->chain_ == chain) self->releaseGraphics();
        }
        return result;
    }

    static HRESULT STDMETHODCALLTYPE onResize(IDXGISwapChain* chain, UINT count, UINT width, UINT height,
                                               DXGI_FORMAT format, UINT flags) {
        auto* self = active_.load(std::memory_order_acquire);
        {
            std::scoped_lock lock(self->renderMutex_);
            ++self->resizeCount_;
            if (self->chain_ == chain) self->target_.Reset();
        }
        const auto result = realResize_(chain, count, width, height, format, flags);
        {
            std::scoped_lock lock(self->renderMutex_);
            --self->resizeCount_;
            if (self->chain_ == chain && (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET)) {
                self->releaseGraphics();
            }
        }
        return result;
    }

    static LRESULT CALLBACK onWindowMessage(HWND window, UINT msg, WPARAM w, LPARAM l) {
        auto* self = active_.load(std::memory_order_acquire);
        if (!self) return DefWindowProcW(window, msg, w, l);
        WNDPROC previous{};
        {
            std::scoped_lock lock(self->windowMutex_);
            const auto entry = self->previous_.find(window);
            if (entry != self->previous_.end()) {
                previous = entry->second;
                if (msg == WM_NCDESTROY) self->previous_.erase(entry);
            }
        }
        if (self->rendering_.load(std::memory_order_acquire) &&
            self->window_.load(std::memory_order_acquire) == window) {
            if ((msg == WM_KEYDOWN || msg == WM_KEYUP) && (w == VK_F9 || w == VK_INSERT)) {
                if (msg == WM_KEYDOWN && (static_cast<std::uintptr_t>(l) & (1ull << 30)) == 0) {
                    self->toggleQuickMenu();
                }
                return 0;
            }
            if (msg == WM_KEYDOWN && w == VK_F11 && (static_cast<std::uintptr_t>(l) & (1ull << 30)) == 0) {
                self->f11Capture_.store(true, std::memory_order_release);
                return 0;
            }
            if (msg == WM_KEYDOWN && (w == 'T' || w == 'Y') && !self->menuVisible() &&
                !self->chatOpen_.load() && self->chatEligible_.load() &&
                (static_cast<std::uintptr_t>(l) & (1ull << 30)) == 0) {
                self->chatOpen_ = true;
                self->ignoreChatTriggerChar_ = true;
                return 0;
            }
            if (msg == WM_CHAR && self->ignoreChatTriggerChar_.exchange(false) &&
                (w == 't' || w == 'T' || w == 'y' || w == 'Y')) return 0;
            const bool keyboard = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_IME_COMPOSITION;
            const bool mouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
                               msg == WM_MOUSELEAVE || msg == WM_NCMOUSELEAVE;
            if (keyboard || mouse || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
                msg == WM_INPUTLANGCHANGE || msg == WM_DEVICECHANGE || msg == WM_CAPTURECHANGED) {
                self->messages_.push({window, msg, w, l});
            }
            if (self->chatOpen_.load() && keyboard) return 0;
            if (self->captureMouse_.load() && mouse) return 0;
            if (self->menuVisible()) {
                if (msg == WM_SETCURSOR && LOWORD(l) == HTCLIENT) {
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                    return TRUE;
                }
                if (msg == WM_INPUT || keyboard || mouse) {
                    return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP || msg == WM_XBUTTONDBLCLK ? TRUE : 0;
                }
            }
        }
        return previous ? CallWindowProcW(previous, window, msg, w, l) : DefWindowProcW(window, msg, w, l);
    }

    bool subclass(HWND window) {
        std::scoped_lock lock(windowMutex_);
        if (!previous_.contains(window)) {
            SetLastError(0);
            const auto previous = SetWindowLongPtrW(window, GWLP_WNDPROC, std::bit_cast<LONG_PTR>(&onWindowMessage));
            if (!previous && GetLastError()) return false;
            previous_.emplace(window, std::bit_cast<WNDPROC>(previous));
        }
        window_.store(window, std::memory_order_release);
        return true;
    }

    void restoreWindow() {
        const auto window = window_.exchange(nullptr);
        if (!window) return;
        std::scoped_lock lock(windowMutex_);
        const auto entry = previous_.find(window);
        if (entry == previous_.end()) return;
        if (GetWindowLongPtrW(window, GWLP_WNDPROC) == std::bit_cast<LONG_PTR>(&onWindowMessage)) {
            SetLastError(0);
            if (SetWindowLongPtrW(window, GWLP_WNDPROC, std::bit_cast<LONG_PTR>(entry->second)) || !GetLastError()) {
                // A window thread may already have fetched our WNDPROC address.
                restoredWindow_ = window;
            }
        }
    }

    bool initializeGraphics(IDXGISwapChain* chain, HWND window) {
        if (FAILED(chain->GetDevice(IID_PPV_ARGS(device_.ReleaseAndGetAddressOf())))) return false;
        device_->GetImmediateContext(context_.ReleaseAndGetAddressOf());
        imgui_ = ImGui::CreateContext();
        ImGui::SetCurrentContext(imgui_);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        theme();
        nativeAssets_.load(configPath_.parent_path(), device_.Get());
        platformReady_ = ImGui_ImplWin32_Init(window);
        rendererReady_ = platformReady_ && ImGui_ImplDX11_Init(device_.Get(), context_.Get());
        {
            std::scoped_lock lock(windowMutex_);
            if (restoredWindow_ == window && GetWindowLongPtrW(window, GWLP_WNDPROC) !=
                std::bit_cast<LONG_PTR>(&onWindowMessage)) {
                previous_.erase(window);
                restoredWindow_ = nullptr;
            }
        }
        if (!rendererReady_ || !subclass(window)) {
            releaseGraphics();
            return false;
        }
        chain_ = chain;
        return true;
    }

    void releaseGraphics() {
        restoreWindow();
        captureMouse_ = false;
        (void)messages_.drain();
        target_.Reset();
        if (imgui_) {
            const auto previousContext = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(imgui_);
            if (rendererReady_) ImGui_ImplDX11_Shutdown();
            if (platformReady_) ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext(imgui_);
            if (previousContext != imgui_) ImGui::SetCurrentContext(previousContext);
            imgui_ = nullptr;
        }
        nativeAssets_ = {};
        platformReady_ = rendererReady_ = false;
        context_.Reset();
        device_.Reset();
        chain_ = nullptr;
    }

    void pollControlFile() {
        if (controlPath_.empty()) return;
        std::error_code ec;
        if (!std::filesystem::exists(controlPath_, ec)) return;
        std::ifstream in(controlPath_);
        if (!in) return;
        std::string line;
        std::vector<std::string> lines;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) lines.push_back(line);
        }
        in.close();
        std::filesystem::remove(controlPath_, ec);
        for (const auto& cmd : lines) {
            std::istringstream ss(cmd);
            std::string verb;
            ss >> verb;
            if (verb == "menu") {
                int v = 1;
                ss >> v;
                setScreen(v ? OverlayScreen::QuickMenu : OverlayScreen::None);
            } else if (verb == "screen") {
                std::string choice;
                ss >> choice;
                if (choice == "hub") setScreen(OverlayScreen::MultiplayerHub);
                else if (choice == "browser") openBrowser();
                else if (choice == "lobby") setScreen(OverlayScreen::Lobby);
                else if (choice == "quick") setScreen(OverlayScreen::QuickMenu);
                else if (choice == "none") setScreen(OverlayScreen::None);
            } else if (verb == "chatopen") {
                int open{};
                if (ss >> open) {
                    forceChat_ = open == 1;
                    if (forceChat_) {
                        setScreen(OverlayScreen::None);
                        chatOpen_ = true;
                    } else closeChat();
                }
            } else if (verb == "tab") {
                int t = 0;
                ss >> t;
                requestedTab_ = t;
            } else if (verb == "host") {
                int port = hostPort_;
                ss >> port;
                hostPort_ = std::clamp(port, 1, 65535);
                std::string mode;
                ss >> mode;
                readProfile();
                const auto local = manager_.local();
                const std::uint8_t level = local.loaded ? local.levelIndex : 0;
                const std::uint8_t diff = local.loaded ? local.difficulty : 1;
                if (session_.host(static_cast<std::uint16_t>(hostPort_), config_.identity, config_.rules, level, diff, mode != "lobby")) {
                    session_.startWorker();
                    Logger::instance().write(LogLevel::info, "Control command started host on port " + std::to_string(hostPort_));
                }
            } else if (verb == "chat") {
                std::string text;
                std::getline(ss >> std::ws, text);
                if (!text.empty()) session_.send(net::ChatMessage{0, text});
            } else if (verb == "capture") {
                std::string path;
                std::getline(ss >> std::ws, path);
                if (!path.empty()) {
                    pendingCapturePath_ = path;
                    captureFrames_ = 2;
                }
            } else if (verb == "startmatch") {
                session_.startMatch(true);
            } else if (verb == "retlobby") {
                session_.returnToLobby();
            } else if (verb == "openmain") {
                const_cast<game::IEngineBridge&>(engine_).openMainMenu();
            } else if (verb == "settings") {
                int open = 1;
                ss >> open;
                openSettingsPopup_ = (open != 0);
            } else if (verb == "click") {
                if (auto* sdl = GetModuleHandleW(L"SDL2.dll")) {
                    using PushEventFn = int (*)(void*);
                    using GetTicksFn = std::uint32_t (*)();
                    const auto rawPush = reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_PushEvent"));
                    const auto rawTicks = reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_GetTicks"));
                    auto pushEvent = reinterpret_cast<PushEventFn>(rawPush);
                    auto getTicks = reinterpret_cast<GetTicksFn>(rawTicks);
                    if (pushEvent) {
                        struct SdlMouseBtn {
                            std::uint32_t type, timestamp, windowID, which;
                            std::uint8_t button, state, clicks, pad;
                            std::int32_t x, y;
                            std::uint8_t tail[28];
                        };
                        const std::uint32_t ts = getTicks ? getTicks() : 0;
                        SdlMouseBtn down{0x401, ts, 1, 0, 1, 1, 1, 0, 960, 540, {}};
                        SdlMouseBtn up{0x402, ts + 40, 1, 0, 1, 0, 1, 0, 960, 540, {}};
                        pushEvent(&down);
                        pushEvent(&up);
                    }
                }
            } else if (verb == "warp") {
                int lvl = 0;
                ss >> lvl;
                if (lvl >= 0 && lvl < static_cast<int>(net::kLevelNames.size())) {
                    const auto local = manager_.local();
                    session_.changeLevel(static_cast<std::uint8_t>(lvl), local.loaded ? local.difficulty : 1);
                }
            } else if (verb == "keydown" || verb == "keyup" || verb == "key") {
                int sc = 0, sym = 0;
                ss >> sc >> sym;
                if (auto* sdl = GetModuleHandleW(L"SDL2.dll")) {
                    using PushEventFn = int (*)(void*);
                    using GetTicksFn = std::uint32_t (*)();
                    const auto rawPush = reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_PushEvent"));
                    const auto rawTicks = reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_GetTicks"));
                    auto pushEvent = reinterpret_cast<PushEventFn>(rawPush);
                    auto getTicks = reinterpret_cast<GetTicksFn>(rawTicks);
                    if (pushEvent) {
                        const std::uint32_t ts = getTicks ? getTicks() : 0;
                        if (verb == "keydown" || verb == "key") {
                            SdlEvent down{{0x300, ts, 1, 1, 0, 0, 0, sc, sym, 0, 0, 0}, {}};
                            pushEvent(&down);
                        }
                        if (verb == "keyup" || verb == "key") {
                            SdlEvent up{{0x301, ts + 40, 1, 0, 0, 0, 0, sc, sym, 0, 0, 0}, {}};
                            pushEvent(&up);
                        }
                    }
                }
            }
        }
    }

    bool captureBackbuffer(IDXGISwapChain* chain, ID3D11Device* dev, ID3D11DeviceContext* ctx,
                           const std::filesystem::path& outPath) {
        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf())))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        backBuffer->GetDesc(&desc);
        if (desc.Width == 0 || desc.Height == 0) return false;

        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingDesc.MiscFlags = 0;
        stagingDesc.SampleDesc.Count = 1;
        stagingDesc.SampleDesc.Quality = 0;

        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(dev->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf()))) return false;
        if (desc.SampleDesc.Count > 1) {
            ctx->ResolveSubresource(staging.Get(), 0, backBuffer.Get(), 0, desc.Format);
        } else {
            ctx->CopyResource(staging.Get(), backBuffer.Get());
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

        const bool isBgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                            desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
        const std::uint32_t w = desc.Width, h = desc.Height;
        const std::uint32_t rowBytes = (w * 3u + 3u) & ~3u;
        const std::uint32_t pixelBytes = rowBytes * h;

        std::uint8_t hdr[54]{};
        hdr[0] = 'B'; hdr[1] = 'M';
        auto put32 = [&](std::size_t off, std::uint32_t v) { std::memcpy(hdr + off, &v, 4); };
        auto put16 = [&](std::size_t off, std::uint16_t v) { std::memcpy(hdr + off, &v, 2); };
        put32(2, 54u + pixelBytes);
        put32(10, 54u);
        put32(14, 40u);
        put32(18, w);
        put32(22, h);
        put16(26, 1);
        put16(28, 24);
        put32(34, pixelBytes);

        std::ofstream out(outPath, std::ios::binary);
        bool ok = static_cast<bool>(out);
        if (ok) {
            out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
            std::vector<std::uint8_t> row(rowBytes, 0);
            const auto* srcBase = static_cast<const std::uint8_t*>(mapped.pData);
            for (std::int64_t y = static_cast<std::int64_t>(h) - 1; y >= 0; --y) {
                const auto* src = srcBase + static_cast<std::size_t>(y) * mapped.RowPitch;
                for (std::uint32_t x = 0; x < w; ++x) {
                    const std::uint8_t c0 = src[x * 4 + 0];
                    const std::uint8_t c1 = src[x * 4 + 1];
                    const std::uint8_t c2 = src[x * 4 + 2];
                    row[x * 3 + 0] = isBgra ? c0 : c2; // B
                    row[x * 3 + 1] = c1;               // G
                    row[x * 3 + 2] = isBgra ? c2 : c0; // R
                }
                out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
            }
            ok = static_cast<bool>(out);
        }
        ctx->Unmap(staging.Get(), 0);
        if (ok) Logger::instance().write(LogLevel::info, "Captured screenshot to " + outPath.string());
        return ok;
    }

    static bool hasTeammates(const net::SessionView& view) {
        for (std::size_t id = 0; id < net::kMaxPlayers; ++id) {
            if (id != view.localId && view.lobby.slots[id].occupied) return true;
        }
        return false;
    }

    void drawUiFrame(GameAssets& assets) {
        const auto view = session_.view();
        const auto local = manager_.local();
        buttonFont_ = assets.button;
        const bool playing = view.connected() && view.matchJoined && view.lobby.inMatch &&
            local.loaded && !local.loading && local.levelIndex == view.level.levelIndex;
        chatEligible_ = playing;
        if (openMultiplayerRequested_.exchange(false)) {
            setScreen(view.connected() ? OverlayScreen::Lobby : OverlayScreen::MultiplayerHub);
        }
        auto screen = screen_.load();
        if (view.epoch != uiEpoch_) {
            uiEpoch_ = view.epoch;
            wasInMatch_ = wasMatchJoined_ = wasConnected_ = false;
            profilePending_ = false;
        }
        if (view.connected() && view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].occupied) {
            if (screen == OverlayScreen::ServerBrowser) screen = OverlayScreen::Lobby;
            if (wasInMatch_ && !view.lobby.inMatch) {
                screen = OverlayScreen::Lobby;
                forceStart_ = false;
            } else if (view.matchJoined && view.lobby.inMatch && !wasMatchJoined_ && wasConnected_ &&
                       screen == OverlayScreen::Lobby) {
                screen = OverlayScreen::None;
            }
            wasConnected_ = true;
            wasInMatch_ = view.lobby.inMatch;
            wasMatchJoined_ = view.matchJoined;
        } else if (wasConnected_) {
            if (screen == OverlayScreen::Lobby) screen = OverlayScreen::ServerBrowser;
            wasConnected_ = wasInMatch_ = wasMatchJoined_ = false;
        }
        if (screen != screen_.load()) setScreen(screen);
        if (!playing && !forceChat_) closeChat();
        if (screen != OverlayScreen::None && chatOpen_.load()) closeChat();
        fallbackHovered_ = false;
        showMenuFallback_ = screen == OverlayScreen::None && !chatOpen_.load() &&
            !nativeMultiplayerAvailable_.load() && inMainMenu(local);
        if (screen == OverlayScreen::QuickMenu) {
            menu(view, local, assets);
        } else if (screen != OverlayScreen::None) {
            fullScreen(screen, view, local, assets);
        } else {
            if (playing && (hasTeammates(view) || local.missionComplete)) hud(view, local);
            if (playing || forceChat_) cornerChat(view);
            if (showMenuFallback_) menuFallback();
        }
        captureMouse_ = fallbackHovered_;
        wasChatOpen_ = chatOpen_.load();
    }

    static ImVec2 fallbackPosition(ImVec2 size) { return {size.x - 206, size.y - 63}; }

    void menuFallback() {
        const auto* viewport = ImGui::GetMainViewport();
        const auto p = fallbackPosition(viewport->Size);
        ImGui::SetNextWindowPos({viewport->Pos.x + p.x, viewport->Pos.y + p.y});
        ImGui::SetNextWindowSize({185, 42});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBackground;
        if (ImGui::Begin("##entrada multijugador", nullptr, flags)) {
            if (ImGui::Button("MULTIJUGADOR LAN", {185, 42})) openMultiplayer();
            fallbackHovered_ = ImGui::IsItemHovered();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    static HWND findGameWindow(HWND exclude) {
        struct Search { DWORD pid; HWND exclude; HWND best; LONG bestArea; };
        Search s{GetCurrentProcessId(), exclude, nullptr, 0};
        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            auto& st = *reinterpret_cast<Search*>(lp);
            if (hwnd == st.exclude || !IsWindowVisible(hwnd)) return TRUE;
            DWORD pid{};
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != st.pid) return TRUE;
            RECT rc{};
            if (!GetClientRect(hwnd, &rc)) return TRUE;
            const LONG area = (rc.right - rc.left) * (rc.bottom - rc.top);
            if (area > st.bestArea && (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 200) {
                st.best = hwnd;
                st.bestArea = area;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&s));
        return s.best;
    }

    static LRESULT CALLBACK companionWndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, w, l)) return TRUE;
        if (msg == WM_SETCURSOR && LOWORD(l) == HTCLIENT) {
            if (auto* self = active_.load(std::memory_order_acquire); self && self->menuVisible()) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
        }
        if (msg == WM_CLOSE) return 0;
        return DefWindowProcW(hwnd, msg, w, l);
    }

    // Automatic transparent D3D11 overlay when the game uses Vulkan (default on modern GPUs)
    // and therefore never calls IDXGISwapChain::Present.
    void runCompanionFallback() {
        HWND gameHwnd{};
        int waitedMs = 0;
        while (rendering_.load(std::memory_order_acquire)) {
            if (nativePresentSeen_.load(std::memory_order_acquire)) return;
            gameHwnd = findGameWindow(nullptr);
            if (gameHwnd && waitedMs >= 2500) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            waitedMs += 100;
        }
        if (!rendering_.load(std::memory_order_acquire) || nativePresentSeen_.load(std::memory_order_acquire) || !gameHwnd) {
            return;
        }

        Logger::instance().write(LogLevel::info, "Vulkan renderer detected (no D3D11 Present); starting transparent companion overlay");
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &companionWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"DarkForcesCoopOverlayWnd";
        RegisterClassExW(&wc);

        RECT rc{};
        GetClientRect(gameHwnd, &rc);
        POINT tl{rc.left, rc.top};
        ClientToScreen(gameHwnd, &tl);
        UINT width = std::max<UINT>(1, static_cast<UINT>(rc.right - rc.left));
        UINT height = std::max<UINT>(1, static_cast<UINT>(rc.bottom - rc.top));

        const DWORD exClickThrough = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
        const DWORD exInteractive = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED;
        HWND overlayHwnd = CreateWindowExW(exClickThrough, wc.lpszClassName, L"Dark Forces Co-op Overlay",
            WS_POPUP | WS_VISIBLE, tl.x, tl.y, static_cast<int>(width), static_cast<int>(height),
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!overlayHwnd) {
            Logger::instance().write(LogLevel::error, "Failed to create Vulkan companion overlay window");
            return;
        }
        SetLayeredWindowAttributes(overlayHwnd, 0, 255, LWA_ALPHA);
        const MARGINS margins{-1, -1, -1, -1};
        DwmExtendFrameIntoClientArea(overlayHwnd, &margins);

        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferDesc.Width = width;
        desc.BufferDesc.Height = height;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.OutputWindow = overlayHwnd;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<IDXGISwapChain> sc;
        ComPtr<ID3D11RenderTargetView> rtv;
        auto createDevice = [&](D3D_DRIVER_TYPE type) {
            return D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                &desc, sc.ReleaseAndGetAddressOf(), dev.ReleaseAndGetAddressOf(), nullptr, ctx.ReleaseAndGetAddressOf());
        };
        if (FAILED(createDevice(D3D_DRIVER_TYPE_HARDWARE)) && FAILED(createDevice(D3D_DRIVER_TYPE_WARP))) {
            DestroyWindow(overlayHwnd);
            Logger::instance().write(LogLevel::error, "Failed to create D3D11 device for Vulkan companion overlay");
            return;
        }
        auto rebuildRtv = [&]() -> bool {
            rtv.Reset();
            ComPtr<ID3D11Texture2D> bb;
            return SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf()))) &&
                   SUCCEEDED(dev->CreateRenderTargetView(bb.Get(), nullptr, rtv.GetAddressOf()));
        };
        if (!rebuildRtv()) {
            DestroyWindow(overlayHwnd);
            return;
        }

        std::unique_lock graphicsLock(renderMutex_);
        if (nativePresentSeen_.load()) {
            DestroyWindow(overlayHwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return;
        }
        ImGuiContext* imCtx = ImGui::CreateContext();
        ImGui::SetCurrentContext(imCtx);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        theme();
        ImGui_ImplWin32_Init(overlayHwnd);
        ImGui_ImplDX11_Init(dev.Get(), ctx.Get());

        GameAssets assets;
        assets.load(configPath_.parent_path(), dev.Get());
        graphicsLock.unlock();
        bool lastInteractive = false;
        bool lastFocus = false;
        bool lastKeyDown = false, lastScreenshot = false;
        Logger::instance().write(LogLevel::info, "Vulkan companion overlay ready (press F9 or Insert to toggle menu)");

        while (rendering_.load(std::memory_order_acquire) && !nativePresentSeen_.load(std::memory_order_acquire)) {
            std::unique_lock lock(renderMutex_);
            if (nativePresentSeen_.load()) break;
            ImGui::SetCurrentContext(imCtx);
            pollControlFile();
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!IsWindow(gameHwnd)) {
                gameHwnd = findGameWindow(overlayHwnd);
                if (!gameHwnd) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
            }
            const HWND fg = GetForegroundWindow();
            const bool gameFocused = (fg == gameHwnd || fg == overlayHwnd);
            const bool keyDown = gameFocused &&
                ((GetAsyncKeyState(VK_F9) & 0x8000) != 0 || (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0);
            if (keyDown && !lastKeyDown) {
                toggleQuickMenu();
            }
            lastKeyDown = keyDown;

            const bool screenshot = gameFocused && (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            if (screenshot && !lastScreenshot) f11Capture_ = true;
            lastScreenshot = screenshot;
            const bool show = menuVisible();
            const bool focus = show || chatOpen_.load();
            POINT mouse{};
            GetCursorPos(&mouse);
            const auto corner = fallbackPosition({static_cast<float>(width), static_cast<float>(height)});
            const bool overFallback = showMenuFallback_ && gameFocused && mouse.x >= tl.x + corner.x &&
                mouse.y >= tl.y + corner.y && mouse.x < tl.x + corner.x + 185 && mouse.y < tl.y + corner.y + 42;
            const bool interactive = show || overFallback;
            if (interactive != lastInteractive || focus != lastFocus) {
                auto style = (interactive ? exInteractive : exClickThrough) & ~WS_EX_NOACTIVATE;
                if (!focus) style |= WS_EX_NOACTIVATE;
                SetWindowLongPtrW(overlayHwnd, GWL_EXSTYLE, style);
                SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
                if (focus && !lastFocus) {
                    if (show) ClipCursor(nullptr);
                    SetForegroundWindow(overlayHwnd);
                    SetFocus(overlayHwnd);
                } else if (!focus && lastFocus && IsWindow(gameHwnd)) {
                    SetForegroundWindow(gameHwnd);
                }
                lastInteractive = interactive;
                lastFocus = focus;
            }

            if (IsIconic(gameHwnd) || !IsWindowVisible(gameHwnd) || (!gameFocused && !focus)) {
                ShowWindow(overlayHwnd, SW_HIDE);
                std::this_thread::sleep_for(std::chrono::milliseconds(32));
                continue;
            }
            if (!IsWindowVisible(overlayHwnd)) ShowWindow(overlayHwnd, SW_SHOWNOACTIVATE);

            RECT cur{};
            GetClientRect(gameHwnd, &cur);
            POINT origin{cur.left, cur.top};
            ClientToScreen(gameHwnd, &origin);
            const UINT curW = std::max<UINT>(1, static_cast<UINT>(cur.right - cur.left));
            const UINT curH = std::max<UINT>(1, static_cast<UINT>(cur.bottom - cur.top));
            if (curW != width || curH != height || origin.x != tl.x || origin.y != tl.y) {
                tl = origin;
                SetWindowPos(overlayHwnd, HWND_TOPMOST, tl.x, tl.y, static_cast<int>(curW), static_cast<int>(curH),
                    SWP_NOACTIVATE);
                if (curW != width || curH != height) {
                    width = curW;
                    height = curH;
                    rtv.Reset();
                    inCompanionPresent_ = true;
                    sc->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
                    inCompanionPresent_ = false;
                    rebuildRtv();
                }
            }

            ImGui::GetIO().MouseDrawCursor = show;
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            drawUiFrame(assets);
            ImGui::Render();

            const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            auto* rt = rtv.Get();
            ctx->OMSetRenderTargets(1, &rt, nullptr);
            ctx->ClearRenderTargetView(rt, clearColor);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

            inCompanionPresent_ = true;
            sc->Present(1, 0);
            inCompanionPresent_ = false;
            if (f11Capture_.exchange(false)) {
                char fname[64];
                std::snprintf(fname, sizeof(fname), "df_coop_shot_%03u.bmp", ++captureCounter_);
                captureBackbuffer(sc.Get(), dev.Get(), ctx.Get(), configPath_.parent_path() / fname);
            }
            if (!pendingCapturePath_.empty() && --captureFrames_ == 0) {
                const auto targetPath = std::exchange(pendingCapturePath_, {});
                captureBackbuffer(sc.Get(), dev.Get(), ctx.Get(), targetPath);
            }
        }

        graphicsLock.lock();
        const auto previousContext = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(imCtx);
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(imCtx);
        if (previousContext != imCtx) ImGui::SetCurrentContext(previousContext);
        rtv.Reset();
        sc.Reset();
        ctx.Reset();
        dev.Reset();
        DestroyWindow(overlayHwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    void draw(IDXGISwapChain* chain) {
        std::scoped_lock lock(renderMutex_);
        if (!rendering_.load() || resizeCount_ != 0) return;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(chain->GetDesc(&desc)) || !desc.OutputWindow || !IsWindowVisible(desc.OutputWindow)) return;
        DWORD pid{};
        GetWindowThreadProcessId(desc.OutputWindow, &pid);
        if (pid != GetCurrentProcessId()) return;
        const auto currentWindow = window_.load();
        if (chain_ != chain || currentWindow != desc.OutputWindow) {
            if (currentWindow && currentWindow != desc.OutputWindow && IsWindowVisible(currentWindow)) return;
            releaseGraphics();
            if (!initializeGraphics(chain, desc.OutputWindow)) return;
        }
        if (FAILED(device_->GetDeviceRemovedReason())) {
            releaseGraphics();
            return;
        }
        if (!target_) {
            ComPtr<ID3D11Texture2D> backBuffer;
            if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()))) ||
                FAILED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, target_.GetAddressOf()))) return;
        }

        ImGui::SetCurrentContext(imgui_);
        pollControlFile();
        const auto visible = menuVisible();
        ImGui::GetIO().MouseDrawCursor = visible;
        for (const auto& event : messages_.drain()) {
            if (event.window == desc.OutputWindow) {
                ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.wParam, event.lParam);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        drawUiFrame(nativeAssets_);
        ImGui::Render();

        const auto* drawData = ImGui::GetDrawData();
        if (drawData->TotalVtxCount > 0) {
            ID3D11RenderTargetView* saved[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            ComPtr<ID3D11DepthStencilView> depth;
            context_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, depth.GetAddressOf());
            auto* target = target_.Get();
            context_->OMSetRenderTargets(1, &target, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            context_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, depth.Get());
            for (auto* viewTarget : saved) if (viewTarget) viewTarget->Release();
        }
        if (f11Capture_.exchange(false, std::memory_order_acq_rel)) {
            char fname[64];
            std::snprintf(fname, sizeof(fname), "df_coop_shot_%03u.bmp", ++captureCounter_);
            captureBackbuffer(chain, device_.Get(), context_.Get(), configPath_.parent_path() / fname);
        }
        if (!pendingCapturePath_.empty() && --captureFrames_ == 0) {
            const auto targetPath = std::exchange(pendingCapturePath_, {});
            captureBackbuffer(chain, device_.Get(), context_.Get(), targetPath);
        }
    }

    void readProfile() {
        config_.identity.name = name_;
        config_.identity.color = {static_cast<std::uint8_t>(tint_.x * 255 + 0.5f),
                                  static_cast<std::uint8_t>(tint_.y * 255 + 0.5f),
                                  static_cast<std::uint8_t>(tint_.z * 255 + 0.5f)};
    }

    void saved() {
        if (!config_.save(configPath_)) {
            Logger::instance().write(LogLevel::warning, "Could not save df_coop.ini");
        }
    }

    void hostTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        const bool hosting = view.mode == net::SessionMode::hosting;
        ImGui::BeginDisabled(view.connected() || view.mode == net::SessionMode::joining ||
                             view.mode == net::SessionMode::closing);
        ImGui::InputText("Nombre", name_, sizeof(name_));
        ImGui::InputInt("Puerto", &hostPort_);
        int maxPlayers = config_.rules.maxPlayers;
        if (ImGui::SliderInt("Máx. jugadores", &maxPlayers, 2, static_cast<int>(net::kMaxPlayers))) {
            config_.rules.maxPlayers = static_cast<std::uint8_t>(maxPlayers);
        }
        int sprite = config_.identity.sprite;
        if (ImGui::Combo("Personaje", &sprite, kCharacters.data(), static_cast<int>(kCharacters.size()))) {
            config_.identity.sprite = static_cast<std::uint8_t>(sprite);
        }
        ImGui::ColorEdit3("Color personalizado", &tint_.x, ImGuiColorEditFlags_NoInputs);
        ImGui::SeparatorText("Ajustes de sala");
        ImGui::Checkbox("Fuego amigo", &config_.rules.friendlyFire);
        ImGui::Checkbox("Respawn estilo Doom", &config_.rules.doomRespawn);
        ImGui::Checkbox("Conservar armas", &config_.rules.weaponStay);
        ImGui::Checkbox("Llaves compartidas", &config_.rules.sharedKeys);
        int delay = config_.rules.respawnDelaySec;
        if (ImGui::SliderInt("Retraso de respawn", &delay, 0, 60, "%d sec")) {
            config_.rules.respawnDelaySec = static_cast<std::uint8_t>(delay);
        }
        if (!hosting && ImGui::Button("Hospedar partida")) hostLobby(local);
        ImGui::EndDisabled();
        if (hosting && ImGui::Button("Cerrar sala")) session_.disconnect("Host stopped the lobby");
    }

    void join(net::Endpoint endpoint, std::string address) {
        readProfile();
        config_.lastIp = std::move(address);
        config_.port = endpoint.port;
        connectError_.clear();
        if (session_.join(endpoint, config_.identity)) {
            setScreen(OverlayScreen::ServerBrowser);
            session_.startWorker();
            saved();
        }
    }

    void sessionTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        const bool host = view.mode == net::SessionMode::hosting;
        if (!view.connected()) {
            ImGui::TextDisabled("Hospeda una sala o únete a una para ver jugadores y chat.");
            return;
        }
        ImGui::TextColored(kAmber, "Misión %u · %s", unsigned(view.level.levelIndex) + 1, kMissions[view.level.levelIndex]);
        if (local.loaded && local.missionComplete) {
            ImGui::SameLine();
            ImGui::TextColored(kCyan, "OBJETIVOS COMPLETADOS");
        }
        if (host) {
            if (selectedMap_ < 0 || selectedMap_ >= static_cast<int>(net::kLevelNames.size())) {
                selectedMap_ = static_cast<int>(view.level.levelIndex);
            }
            ImGui::SetNextItemWidth(220.0f);
            ImGui::Combo("##map-select", &selectedMap_, kMissions.data(), static_cast<int>(kMissions.size()));
            ImGui::SameLine();
            if (ImGui::SmallButton("Cambiar mapa")) {
                session_.changeLevel(static_cast<std::uint8_t>(selectedMap_), view.level.difficulty);
            }
            ImGui::SameLine();
            const bool hasNext = static_cast<std::size_t>(view.level.levelIndex) + 1 < net::kLevelNames.size();
            ImGui::BeginDisabled(!hasNext);
            if (local.loaded && local.missionComplete) {
                ImGui::PushStyleColor(ImGuiCol_Button, {0.55f, 0.36f, 0.08f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.72f, 0.48f, 0.11f, 1.0f});
            }
            if (ImGui::SmallButton("Siguiente misión >>") && hasNext) {
                const auto nextIdx = static_cast<std::uint8_t>(view.level.levelIndex + 1);
                selectedMap_ = nextIdx;
                session_.changeLevel(nextIdx, view.level.difficulty);
            }
            if (local.loaded && local.missionComplete) ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton("Sincronizar misión")) session_.changeLevel(view.level.levelIndex, view.level.difficulty);
        } else {
            ImGui::SameLine();
            if (ImGui::SmallButton("Salir de la sala")) session_.disconnect();
        }
        if (ImGui::BeginTable("roster", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto* label : {"ID", "Nombre", "Personaje", "Vida / escudo", "Ping", "Estado", "Cargado", ""}) {
                ImGui::TableSetupColumn(label);
            }
            ImGui::TableHeadersRow();
            for (std::size_t id = 0; id < net::kMaxPlayers; ++id) {
                const auto& slot = view.lobby.slots[id];
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%u", static_cast<unsigned>(id));
                ImGui::TableNextColumn();
                if (!slot.occupied) {
                    ImGui::TextDisabled("Libre");
                    continue;
                }
                ImGui::TextColored(color(slot.identity.color), "%s", slot.identity.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(kCharacters[slot.identity.sprite]);
                ImGui::TableNextColumn(); ImGui::Text("%u / %u", unsigned(slot.health), unsigned(slot.shields));
                ImGui::TableNextColumn(); ImGui::Text("%u ms", unsigned(slot.pingMs));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.alive ? "Vivo" : "Muerto");
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.ready ? "Sí" : "No");
                ImGui::TableNextColumn();
                if (host && id != 0) {
                    ImGui::PushID(static_cast<int>(id));
                    if (ImGui::SmallButton("Expulsar")) session_.kick(static_cast<std::uint8_t>(id));
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        if (ImGui::BeginChild("chat", {0, 136}, ImGuiChildFlags_Borders)) {
            const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 3;
            for (const auto& line : view.chat) {
                ImGui::TextColored(color(line.color), "%s", line.name.c_str());
                ImGui::SameLine();
                ImGui::TextWrapped("%s", line.text.c_str());
            }
            if (atBottom) ImGui::SetScrollHereY(1);
        }
        ImGui::EndChild();
        if (ImGui::InputText("Mensaje", chat_, sizeof(chat_), ImGuiInputTextFlags_EnterReturnsTrue) &&
            chat_[0] && net::validUtf8(chat_) && session_.send(net::ChatMessage{view.localId, chat_})) {
            chat_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }


    void groupTitle(const char* label) {
        ImGui::TextColored(kAmber, "%s", label);
        const auto min = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(min, {min.x + ImGui::GetContentRegionAvail().x, min.y},
                                           IM_COL32(164, 125, 68, 105));
        ImGui::Dummy({0, 3});
    }

    bool primary(const char* label, ImVec2 size = {0, 39}) {
        ImGui::PushStyleColor(ImGuiCol_Button, {0.44f, 0.30f, 0.12f, 1});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.57f, 0.39f, 0.15f, 1});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, {0.33f, 0.23f, 0.09f, 1});
        if (buttonFont_) ImGui::PushFont(buttonFont_);
        const bool pressed = ImGui::Button(label, size);
        if (buttonFont_) ImGui::PopFont();
        ImGui::PopStyleColor(3);
        return pressed;
    }

    void openBrowser() {
        const auto view = session_.view();
        if (view.connected()) {
            setScreen(OverlayScreen::Lobby);
            return;
        }
        if (view.mode != net::SessionMode::browsing && view.mode != net::SessionMode::joining &&
            session_.discover()) session_.startWorker();
        setScreen(OverlayScreen::ServerBrowser);
    }

    bool hostLobby(const game::LocalPlayerSnapshot& local) {
        readProfile();
        config_.port = static_cast<std::uint16_t>(std::clamp(hostPort_, 1, 65535));
        const auto level = local.loaded ? local.levelIndex : std::uint8_t{0};
        const auto difficulty = local.loaded ? local.difficulty : std::uint8_t{1};
        if (!session_.host(config_.port, config_.identity, config_.rules, level, difficulty)) return false;
        session_.startWorker();
        saved();
        forceStart_ = false;
        setScreen(OverlayScreen::Lobby);
        return true;
    }

    void hub(const net::SessionView& view, const game::LocalPlayerSnapshot& local, const GameAssets& assets) {
        const auto area = ImGui::GetContentRegionAvail();
        const float width = std::min(area.x, 560.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (area.x - width) * 0.5f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::max(0.0f, area.y * 0.30f - 76.0f));
        const auto pos = ImGui::GetCursorScreenPos();
        if (assets.panel.view) ImGui::GetWindowDrawList()->AddImage(textureId(assets.panel), pos,
            {pos.x + width, pos.y + 256}, {0, 0}, {1, 1}, IM_COL32(145, 153, 170, 210));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.034f, 0.051f, 0.068f, assets.panel.view ? 0.85f : 1.0f});
        if (ImGui::BeginChild("hub controls", {width, 256}, ImGuiChildFlags_Borders)) {
            ImGui::Spacing();
            if (view.connected()) {
                if (primary("ABRIR SALA", {-1, 51})) setScreen(OverlayScreen::Lobby);
            } else {
                if (primary("HOSPEDAR PARTIDA", {-1, 51})) hostLobby(local);
                if (ImGui::Button("UNIRSE A PARTIDA", {-1, 51})) openBrowser();
            }
            if (ImGui::Button("VOLVER AL MENÚ", {-1, 51})) setScreen(OverlayScreen::None);
            if (!view.status.empty() && view.mode == net::SessionMode::idle) {
                ImGui::PushTextWrapPos();
                ImGui::TextColored(kAmber, "%s", view.status.c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    void browser(const net::SessionView& view, const GameAssets& assets) {
        groupTitle("EXPLORADOR LAN");
        const auto avail = ImGui::GetContentRegionAvail();
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        if (ImGui::BeginTable("Salas LAN", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
            ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_ScrollY, {0, std::max(115.0f, avail.y - 190.0f)})) {
            ImGui::TableSetupColumn("Sala / Host", ImGuiTableColumnFlags_WidthStretch, 1.5f);
            ImGui::TableSetupColumn("Misión", ImGuiTableColumnFlags_WidthStretch, 1.5f);
            ImGui::TableSetupColumn("Jugadores", ImGuiTableColumnFlags_WidthStretch, 0.9f);
            ImGui::TableSetupColumn("Estado", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthStretch, 0.6f);
            ImGui::TableSetupColumn("##join", ImGuiTableColumnFlags_WidthFixed, 165);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (const auto& game : view.games) {
                const auto endpoint = net::toString(game.endpoint);
                ImGui::PushID(endpoint.c_str());
                ImGui::TableNextRow(0, 36);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(game.info.serverName.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(kMissions[game.info.levelIndex]);
                ImGui::TableNextColumn(); ImGui::Text("%u/%u", unsigned(game.info.playerCount), unsigned(game.info.maxPlayers));
                ImGui::TableNextColumn();
                ImGui::TextColored(game.info.inMatch ? kAmber : kGreen, "%s",
                    game.info.inMatch ? "EN PARTIDA" : "EN SALA");
                ImGui::TableNextColumn();
                if (assets.mono) ImGui::PushFont(assets.mono);
                ImGui::Text("%u ms", unsigned(game.pingMs));
                if (assets.mono) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(game.info.playerCount >= game.info.maxPlayers);
                if (ImGui::Button(game.info.inMatch ? "ENTRAR EN PARTIDA" : "UNIRSE")) {
                    join(game.endpoint, endpoint.substr(0, endpoint.find(':')));
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            if (view.games.empty()) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Buscando salas en la red local…");
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        groupTitle("CONEXIÓN DIRECTA POR IP");
        ImGui::SetNextItemWidth(200);
        if (assets.mono) ImGui::PushFont(assets.mono);
        ImGui::InputText("IPv4", address_, sizeof(address_));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130);
        ImGui::InputInt("Puerto", &joinPort_, 0);
        if (assets.mono) ImGui::PopFont();
        ImGui::SameLine();
        if (primary("CONECTAR", {0, ImGui::GetFrameHeight()})) connectDirect();
        ImGui::EndDisabled();
        if (!connectError_.empty()) ImGui::TextColored(kAmber, "%s", connectError_.c_str());
        if (view.mode == net::SessionMode::joining || !view.status.empty()) {
            ImGui::TextDisabled("%s", view.mode == net::SessionMode::joining ? "Conectando…" : view.status.c_str());
        }
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        if (ImGui::Button("ACTUALIZAR", {140, 38}) && session_.discover()) session_.startWorker();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("VOLVER", {120, 38})) {
            if (view.mode == net::SessionMode::joining) session_.stop();
            setScreen(OverlayScreen::MultiplayerHub);
        }
    }

    void connectDirect() {
        IN_ADDR ip{};
        if (InetPtonA(AF_INET, address_, &ip) != 1 || joinPort_ < 1 || joinPort_ > 65535) {
            connectError_ = "Introduce una dirección IPv4 y un puerto válido (1–65535).";
            return;
        }
        connectError_.clear();
        join({ntohl(ip.s_addr), static_cast<std::uint16_t>(joinPort_)}, address_);
    }

    void lobbyRoster(const net::SessionView& view, const GameAssets& assets, bool host) {
        groupTitle("JUGADORES");
        const auto rowHeight = std::clamp(ImGui::GetContentRegionAvail().y / 8 - ImGui::GetStyle().ItemSpacing.y,
                                          50.0f, 68.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {8, 5});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6, 3});
        for (std::size_t id = 0; id < view.lobby.slots.size(); ++id) {
            const auto& slot = view.lobby.slots[id];
            ImGui::PushID(static_cast<int>(id));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.095f, 0.12f, 0.15f, 0.95f});
            if (ImGui::BeginChild("jugador", {0, rowHeight}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar)) {
                if (assets.mono) ImGui::PushFont(assets.mono);
                ImGui::TextDisabled("%02u", unsigned(id + 1));
                if (assets.mono) ImGui::PopFont();
                ImGui::SameLine();
                if (slot.occupied) {
                    const auto tint = color(slot.identity.color);
                    const auto p = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddCircleFilled({p.x + 5, p.y + 8}, 4,
                        ImGui::ColorConvertFloat4ToU32(tint));
                    ImGui::Dummy({10, 0});
                    ImGui::SameLine();
                    const auto* badge = id == net::kHostId ? "HOST" : slot.lobbyReady ? "LISTO" : "ESPERANDO";
                    const float badgeWidth = ImGui::CalcTextSize(badge).x;
                    const float nameWidth = std::max(28.0f, ImGui::GetContentRegionAvail().x - badgeWidth - 8);
                    const auto textPos = ImGui::GetCursorScreenPos();
                    const auto textHeight = ImGui::GetTextLineHeight();
                    auto& draw = *ImGui::GetWindowDrawList();
                    draw.PushClipRect(textPos, {textPos.x + nameWidth, textPos.y + textHeight}, true);
                    draw.AddText(textPos, ImGui::ColorConvertFloat4ToU32(tint), slot.identity.name.c_str());
                    draw.PopClipRect();
                    ImGui::Dummy({nameWidth, textHeight});
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", slot.identity.name.c_str());
                    ImGui::SameLine();
                    ImGui::TextColored(id == net::kHostId ? kAmber : slot.lobbyReady ? kGreen :
                        ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s", badge);
                    ImGui::TextDisabled("%s", kCharacters[slot.identity.sprite]);
                    ImGui::SameLine();
                    if (assets.mono) ImGui::PushFont(assets.mono);
                    ImGui::TextDisabled("%u ms", unsigned(slot.pingMs));
                    if (assets.mono) ImGui::PopFont();
                    if (host && id != net::kHostId) {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Expulsar")) session_.kick(static_cast<std::uint8_t>(id), "Expulsado por el anfitrión");
                    }
                } else {
                    ImGui::TextDisabled("Libre");
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::PopStyleVar(2);
    }

    void characterPreview(GameAssets& assets) {
        const auto p = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = std::clamp(ImGui::GetContentRegionAvail().y - 184.0f, 115.0f, 300.0f);
        const ImVec2 end{p.x + width, p.y + height};
        auto& draw = *ImGui::GetWindowDrawList();
        draw.AddRectFilled(p, end, IM_COL32(6, 15, 23, 255), 3);
        draw.PushClipRect(p, end, true);
        constexpr auto grid = IM_COL32(66, 177, 197, 34);
        const ImVec2 center{p.x + width * 0.5f, p.y + height * 0.48f};
        for (float x = center.x - 20; x > p.x; x -= 20) draw.AddLine({x, p.y}, {x, end.y}, grid);
        for (float x = center.x; x < end.x; x += 20) draw.AddLine({x, p.y}, {x, end.y}, grid);
        for (float y = p.y + 10; y < end.y; y += 20) draw.AddLine({p.x, y}, {end.x, y}, grid);
        draw.AddEllipse({center.x, end.y - height * 0.13f}, {width * 0.26f, height * 0.067f},
                        IM_COL32(69, 195, 220, 96));
        if (const auto* frame = assets.character(config_.identity.sprite, previewPose_, previewDirection_,
                                                  ImGui::GetTime() - previewStarted_)) {
            const float resolution = frame->pointSampled ? 1.0f : 2.0f;
            const float w = frame->texture.width / resolution;
            const float h = frame->texture.height / resolution;
            const float canvasW = static_cast<float>(frame->canvasRight - frame->canvasLeft);
            const float canvasH = static_cast<float>(frame->canvasBottom - frame->canvasTop);
            const float scale = std::min(height * 0.80f / canvasH, width * 0.80f / canvasW);
            const ImVec2 min{center.x + (frame->offsetX - frame->canvasLeft - canvasW * 0.5f) * scale,
                end.y - height * 0.13f + (frame->offsetY - frame->canvasBottom) * scale};
            const ImVec4 tint{0.29f + tint_.x * 0.71f, 0.29f + tint_.y * 0.71f, 0.29f + tint_.z * 0.71f, 1};
            assets.drawCharacter(draw, *frame, min, {min.x + w * scale, min.y + h * scale},
                                 ImGui::ColorConvertFloat4ToU32(tint));
        } else {
            draw.AddText({p.x + 14, center.y}, IM_COL32(180, 193, 205, 255), "Vista previa no disponible");
        }
        draw.PopClipRect();
        draw.AddRect(p, end, IM_COL32(96, 142, 153, 155), 3);
        ImGui::Dummy({width, height});
    }

    void lobbyProfile(const net::SessionView& view, GameAssets& assets) {
        groupTitle("PERSONAJE");
        characterPreview(assets);
        if (ImGui::SmallButton("< Rotar")) previewDirection_ = (previewDirection_ + 7) % 8;
        ImGui::SameLine();
        if (ImGui::SmallButton("Rotar >")) previewDirection_ = (previewDirection_ + 1) % 8;
        ImGui::SameLine();
        constexpr std::array poses{"Quieto", "Caminar", "Disparar"};
        auto pose = static_cast<int>(previewPose_);
        ImGui::SetNextItemWidth(112);
        if (ImGui::Combo("##postura", &pose, poses.data(), static_cast<int>(poses.size()))) {
            previewPose_ = static_cast<unsigned>(pose);
            previewStarted_ = ImGui::GetTime();
        }
        ImGui::BeginDisabled(view.lobby.inMatch);
        ImGui::SetNextItemWidth(-64);
        bool changed = ImGui::InputText("Nombre", name_, sizeof(name_));
        const auto sprite = config_.identity.sprite;
        if (ImGui::SmallButton("<##personaje")) {
            config_.identity.sprite = static_cast<std::uint8_t>((sprite + kCharacters.size() - 1) % kCharacters.size());
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(kCharacters[config_.identity.sprite]);
        ImGui::SameLine();
        if (ImGui::SmallButton(">##personaje")) {
            config_.identity.sprite = static_cast<std::uint8_t>((sprite + 1) % kCharacters.size());
        }
        changed |= sprite != config_.identity.sprite;
        struct Preset { const char* name; net::Color rgb; };
        constexpr std::array<Preset, 8> presets{{
            {"Azul Rebelde", {70, 145, 242}}, {"Ámbar Jedi", {246, 184, 82}},
            {"Verde Endor", {107, 200, 104}}, {"Rojo Sith", {232, 69, 75}},
            {"Púrpura Mace", {181, 108, 225}}, {"Cian Hoth", {79, 212, 226}},
            {"Naranja Piloto", {240, 129, 59}}, {"Blanco Storm", {239, 242, 247}}
        }};
        const float swatch = std::clamp((ImGui::GetContentRegionAvail().x - 7 * ImGui::GetStyle().ItemSpacing.x) / 8,
                                        13.0f, 28.0f);
        for (std::size_t i = 0; i < presets.size(); ++i) {
            if (i) ImGui::SameLine();
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::ColorButton("##tono", color(presets[i].rgb), ImGuiColorEditFlags_NoTooltip, {swatch, 22})) {
                tint_ = color(presets[i].rgb);
                changed = true;
            }
            ImGui::SetItemTooltip("%s", presets[i].name);
            ImGui::PopID();
        }
        changed |= ImGui::ColorEdit3("Color personalizado", &tint_.x, ImGuiColorEditFlags_NoInputs);
        ImGui::EndDisabled();
        if (changed) profilePending_ = true;
        const auto now = net::monotonicMilliseconds();
        if (profilePending_ && now >= nextProfileAt_ && !view.lobby.inMatch && name_[0] && net::validUtf8(name_)) {
            readProfile();
            if (session_.updateProfile(config_.identity)) {
                profilePending_ = false;
                nextProfileAt_ = now + 55;
                saved();
            }
        }
    }

    void lobbyChat(const net::SessionView& view) {
        if (ImGui::BeginChild("chat history", {0, -ImGui::GetFrameHeightWithSpacing()}, ImGuiChildFlags_Borders)) {
            const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 3;
            for (const auto& line : view.chat) chatLine(line);
            if (atBottom) ImGui::SetScrollHereY(1);
        }
        ImGui::EndChild();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##mensaje", "Escribe un mensaje · Enter para enviar", chat_, sizeof(chat_),
                                   ImGuiInputTextFlags_EnterReturnsTrue) &&
            chat_[0] && net::validUtf8(chat_) && session_.send(net::ChatMessage{view.localId, chat_})) {
            chat_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }

    void lobbyMission(const net::SessionView& view, const GameAssets& assets, bool host, int count) {
        groupTitle("MISIÓN");
        auto mission = static_cast<int>(view.lobby.levelIndex);
        auto difficulty = static_cast<int>(view.lobby.difficulty);
        auto rules = view.lobby.rules;
        ImGui::BeginDisabled(!host || view.lobby.inMatch);
        ImGui::SetNextItemWidth(-1);
        bool changed = ImGui::Combo("##misión", &mission, kMissions.data(), static_cast<int>(kMissions.size()));
        const auto& icon = assets.difficulty[difficulty];
        if (icon.view) {
            ImGui::Image(textureId(icon), {34, 34 * float(icon.height) / float(icon.width)});
            ImGui::SameLine();
        }
        ImGui::SetNextItemWidth(-1);
        changed |= ImGui::Combo("##dificultad", &difficulty, kDifficulty.data(), static_cast<int>(kDifficulty.size()));
        ImGui::EndDisabled();
        if (ImGui::Button("AJUSTES DE SALA", {-1, 34}) || std::exchange(openSettingsPopup_, false)) {
            ImGui::OpenPopup("Ajustes de sala");
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
        ImGui::SetNextWindowSize({410, 0}, ImGuiCond_Appearing);
        if (ImGui::BeginPopup("Ajustes de sala")) {
            if (assets.dialog.view) {
                const auto p = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddImage(textureId(assets.dialog), p, {p.x + 380, p.y + 220},
                    {0, 0}, {1, 1}, IM_COL32(105, 117, 135, 125));
            }
            groupTitle("AJUSTES DE SALA");
            ImGui::BeginDisabled(!host || view.lobby.inMatch);
            int seats = rules.maxPlayers;
            const auto minimum = std::max(2, count);
            if (ImGui::SliderInt("Máx. jugadores", &seats, minimum, 8, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                rules.maxPlayers = static_cast<std::uint8_t>(seats);
                changed = true;
            }
            changed |= ImGui::Checkbox("Fuego amigo", &rules.friendlyFire);
            changed |= ImGui::Checkbox("Respawn estilo Doom", &rules.doomRespawn);
            int delay = rules.respawnDelaySec;
            if (ImGui::SliderInt("Retraso de respawn", &delay, 0, 60, "%d s", ImGuiSliderFlags_AlwaysClamp)) {
                rules.respawnDelaySec = static_cast<std::uint8_t>(delay);
                changed = true;
            }
            changed |= ImGui::Checkbox("Conservar armas al recogerlas", &rules.weaponStay);
            changed |= ImGui::Checkbox("Llaves compartidas", &rules.sharedKeys);
            ImGui::EndDisabled();
            ImGui::TextDisabled("Puerto de la sala %u", unsigned(view.gamePort));
            if (host) {
                ImGui::SetNextItemWidth(120);
                if (ImGui::InputInt("Puerto para la próxima sala", &hostPort_, 0)) {
                    hostPort_ = std::clamp(hostPort_, 1, 65535);
                    config_.port = static_cast<std::uint16_t>(hostPort_);
                    saved();
                }
            }
            if (ImGui::Button("CERRAR")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        if (changed && host && !view.lobby.inMatch) {
            session_.updateLobbyConfig(rules, static_cast<std::uint8_t>(mission), static_cast<std::uint8_t>(difficulty));
            if (config_.rules != rules) {
                config_.rules = rules;
                saved();
            }
        }
        groupTitle("CHAT DE SALA");
        lobbyChat(view);
    }

    void lobby(const net::SessionView& view, GameAssets& assets) {
        if (!view.connected() || view.localId >= net::kMaxPlayers) {
            ImGui::TextDisabled("%s", view.mode == net::SessionMode::joining ? "Conectando…" : "Sala no disponible");
            if (ImGui::Button("VOLVER")) setScreen(OverlayScreen::MultiplayerHub);
            return;
        }
        const bool host = view.mode == net::SessionMode::hosting;
        const int count = static_cast<int>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
            [](const net::Slot& slot) { return slot.occupied; }));
        const auto& ownSlot = view.lobby.slots[view.localId];
        const float buttonsHeight = view.lobby.inMatch ? 99.0f : 71.0f;
        const auto avail = ImGui::GetContentRegionAvail();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float width = (avail.x - 2 * gap) / 3.0f;
        const float height = std::max(140.0f, avail.y - buttonsHeight);
        if (ImGui::BeginChild("Jugadores", {width, height}, ImGuiChildFlags_Borders)) lobbyRoster(view, assets, host);
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("Perfil", {width, height}, ImGuiChildFlags_Borders)) lobbyProfile(view, assets);
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("Misión y chat", {0, height}, ImGuiChildFlags_Borders)) lobbyMission(view, assets, host, count);
        ImGui::EndChild();
        ImGui::Spacing();
        if (view.lobby.inMatch) {
            ImGui::TextColored(kAmber, "PARTIDA EN CURSO — Misión actual: %s", kMissions[view.lobby.levelIndex]);
            if (primary(view.matchJoined ? "CONTINUAR PARTIDA" : "UNIRSE A LA PARTIDA", {245, 43})) {
                if (view.matchJoined) setScreen(OverlayScreen::None);
                else session_.joinMatch();
            }
            ImGui::SameLine();
        } else if (host) {
            const auto ready = 1 + std::count_if(view.lobby.slots.begin() + 1, view.lobby.slots.end(),
                [](const net::Slot& slot) { return slot.occupied && slot.lobbyReady; });
            ImGui::TextColored(ready == count ? kGreen : kAmber, "Listos: %d / %d", static_cast<int>(ready), count);
            ImGui::SameLine();
            ImGui::BeginDisabled(ready == count);
            ImGui::Checkbox("Forzar inicio", &forceStart_);
            ImGui::EndDisabled();
            ImGui::BeginDisabled(ready != count && !forceStart_);
            if (primary("EMPEZAR PARTIDA", {232, 43})) session_.startMatch(forceStart_);
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else {
            if (primary(ownSlot.lobbyReady ? "CANCELAR LISTO" : "¡ESTOY LISTO!", {207, 43})) {
                session_.setLobbyReady(!ownSlot.lobbyReady);
            }
            ImGui::SameLine();
        }
        if (ImGui::Button(host ? "CERRAR SALA" : "SALIR DE LA SALA", {174, 43})) {
            session_.disconnect(host ? "El anfitrión cerró la sala" : "Salió de la sala");
            setScreen(host ? OverlayScreen::MultiplayerHub : OverlayScreen::ServerBrowser);
        }
    }

    void fullScreen(OverlayScreen screen, const net::SessionView& view, const game::LocalPlayerSnapshot& local,
                    GameAssets& assets) {
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {26, 19});
        ImGui::PushStyleColor(ImGuiCol_WindowBg, {0.023f, 0.033f, 0.048f, 1});
        if (ImGui::Begin("##Multijugador", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings)) {
            const auto p = viewport->Pos;
            const auto size = viewport->Size;
            auto& draw = *ImGui::GetWindowDrawList();
            if (assets.title.view) {
                const auto& image = assets.title;
                const float cover = std::max(size.x / float(image.width), size.y / float(image.height));
                const ImVec2 uv{size.x / (cover * float(image.width)), size.y / (cover * float(image.height))};
                draw.AddImage(textureId(image), p, {p.x + size.x, p.y + size.y},
                    {(1 - uv.x) * 0.5f, (1 - uv.y) * 0.5f}, {(1 + uv.x) * 0.5f, (1 + uv.y) * 0.5f},
                    IM_COL32(255, 255, 255, screen == OverlayScreen::MultiplayerHub ? 92 : 56));
            }
            const auto titleEnd = ImVec2{p.x + size.x, p.y + 92};
            draw.AddRectFilled(p, titleEnd, IM_COL32(8, 14, 23, 235));
            draw.AddLine({p.x, titleEnd.y}, titleEnd, IM_COL32(190, 140, 57, 175), 2);
            if (assets.heading) ImGui::PushFont(assets.heading);
            ImGui::TextColored(kAmber, "STAR WARS: DARK FORCES — MULTIJUGADOR LAN");
            if (assets.heading) ImGui::PopFont();
            const auto* title = screen == OverlayScreen::Lobby ? "Sala multijugador" :
                screen == OverlayScreen::ServerBrowser ? "Unirse a partida" : "Multijugador";
            ImGui::TextColored(kCyan, "%s", title);
            ImGui::SetCursorPosY(std::max(111.0f, ImGui::GetCursorPosY()));
            if (screen == OverlayScreen::MultiplayerHub) hub(view, local, assets);
            else if (screen == OverlayScreen::ServerBrowser) browser(view, assets);
            else lobby(view, assets);
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

    static void chatLine(const net::SessionChatLine& line) {
        ImGui::TextColored(color(line.color), "%s:", line.name.c_str());
        ImGui::SameLine(0, 5);
        ImGui::TextWrapped("%s", line.text.c_str());
    }

    void cornerChat(const net::SessionView& view) {
        const auto now = net::monotonicMilliseconds();
        const bool typing = chatOpen_.load();
        const auto age = view.chat.empty() ? std::uint64_t{10000} : now - std::min(now, view.chat.back().receivedAt);
        const float fade = typing ? 1.0f : 1.0f - std::clamp((float(age) - 8500.0f) / 1500.0f, 0.0f, 1.0f);
        if (fade <= 0) return;
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({viewport->WorkPos.x + 18, viewport->WorkPos.y + viewport->WorkSize.y - 196},
                               ImGuiCond_Always, {0, 1});
        ImGui::SetNextWindowSize({std::min(570.0f, viewport->WorkSize.x * 0.58f), 0});
        ImGui::SetNextWindowBgAlpha(0.76f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fade);
        const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize | (typing ? ImGuiWindowFlags_None :
                ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
        if (ImGui::Begin("##chat en partida", nullptr, flags)) {
            const auto skip = view.chat.size() > 6 ? view.chat.size() - 6 : 0;
            for (std::size_t i = skip; i < view.chat.size(); ++i) chatLine(view.chat[i]);
            if (typing) {
                if (!wasChatOpen_) {
                    ImGui::SetWindowFocus();
                    ImGui::SetKeyboardFocusHere();
                }
                const bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape);
                ImGui::SetNextItemWidth(-1);
                const bool submit = ImGui::InputTextWithHint("##chat", "Chat · Enter enviar / Esc cancelar",
                    chatInput_, sizeof(chatInput_), ImGuiInputTextFlags_EnterReturnsTrue);
                if (submit && chatInput_[0] && net::validUtf8(chatInput_) && view.connected()) {
                    session_.send(net::ChatMessage{view.localId, chatInput_});
                }
                if (submit || cancel) {
                    closeChat();
                    forceChat_ = false;
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }

    void debugTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        ImGui::SeparatorText("Enlaces del motor");
        for (const auto& hook : engine_.hookStatus()) {
            ImGui::TextColored(hook.resolved ? kCyan : kAmber, "%s", hook.name.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", hook.detail.c_str());
        }
        if (local.loaded) {
            const auto& p = local.player.pos;
            ImGui::Text("Level %u   Sector %d   (%.2f, %.2f, %.2f)", unsigned(local.levelIndex),
                        local.player.sectorId, p.x / 65536.0, p.y / 65536.0, p.z / 65536.0);
        } else {
            ImGui::TextDisabled("Jugador local no disponible");
        }
        ImGui::SeparatorText("Red");
        const auto now = net::monotonicMilliseconds();
        if (view.epoch != trafficEpoch_ || view.traffic.sent < lastTraffic_.sent) {
            trafficAt_ = 0;
            trafficEpoch_ = view.epoch;
            packetsIn_ = packetsOut_ = loss_ = 0;
        }
        if (trafficAt_ && now - trafficAt_ >= 1000) {
            const double seconds = double(now - trafficAt_) / 1000;
            const auto sent = view.traffic.sent - lastTraffic_.sent;
            packetsOut_ = double(sent) / seconds;
            packetsIn_ = double(view.traffic.received - lastTraffic_.received) / seconds;
            loss_ = sent ? 100.0 * double(view.traffic.retransmissions - lastTraffic_.retransmissions) / double(sent) : 0;
        }
        if (!trafficAt_ || now - trafficAt_ >= 1000) {
            trafficAt_ = now;
            lastTraffic_ = view.traffic;
        }
        ImGui::Text("TX %.1f pps, %llu bytes   RX %.1f pps, %llu bytes", packetsOut_,
                    static_cast<unsigned long long>(view.traffic.bytesSent), packetsIn_,
                    static_cast<unsigned long long>(view.traffic.bytesReceived));
        ImGui::Text("Retries %llu (%.1f%% of TX)   Reliable timeouts %llu",
                    static_cast<unsigned long long>(view.traffic.retransmissions), loss_,
                    static_cast<unsigned long long>(view.traffic.dropped));
        ImGui::SeparatorText("Log");
        if (ImGui::BeginChild("logs", {0, 150}, ImGuiChildFlags_Borders)) {
            const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 3;
            for (const auto& line : Logger::instance().lines()) ImGui::TextUnformatted(line.c_str());
            if (atBottom) ImGui::SetScrollHereY(1);
        }
        ImGui::EndChild();
    }

    void menu(const net::SessionView& view, const game::LocalPlayerSnapshot& local, const GameAssets& assets) {
        ImGui::SetNextWindowSize({714, 527}, ImGuiCond_FirstUseEver);
        bool show = true;
        if (ImGui::Begin("Multijugador · Menú rápido", &show)) {
            if (!view.status.empty()) ImGui::TextColored(kCyan, "%s", view.status.c_str());
            const bool host = view.mode == net::SessionMode::hosting;
            if (view.connected()) {
                if (host && view.lobby.inMatch && ImGui::Button("VOLVER TODOS A LA SALA")) session_.returnToLobby();
                if (host && view.lobby.inMatch) ImGui::SameLine();
                if (ImGui::Button("ABRIR SALA")) setScreen(OverlayScreen::Lobby);
            } else if (ImGui::Button("MULTIJUGADOR LAN")) setScreen(OverlayScreen::MultiplayerHub);
            if (ImGui::BeginTabBar("coop")) {
                auto tabFlag = [&](int idx) -> ImGuiTabItemFlags {
                    return requestedTab_ == idx ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
                };
                if (ImGui::BeginTabItem("Ajustes", nullptr, tabFlag(0))) { hostTab(view, local); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Red LAN", nullptr, tabFlag(1))) { browser(view, assets); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Jugadores y chat", nullptr, tabFlag(2))) { sessionTab(view, local); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Debug / Hooks", nullptr, tabFlag(3))) { debugTab(view, local); ImGui::EndTabItem(); }
                requestedTab_ = -1;
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
        if (!show) setScreen(previousScreen_.exchange(OverlayScreen::None));
    }

    void hud(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({viewport->WorkPos.x + viewport->WorkSize.x - 16, viewport->WorkPos.y + 16},
                                ImGuiCond_Always, {1, 0});
        ImGui::SetNextWindowBgAlpha(0.75f);
        constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##coop-hud", nullptr, flags)) {
            if (local.missionComplete) {
                ImGui::TextColored(kAmber, "MISIÓN COMPLETADA · F9: Siguiente misión");
                ImGui::Separator();
            }
            for (std::size_t id = 0; id < net::kMaxPlayers; ++id) {
                const auto& slot = view.lobby.slots[id];
                if (!slot.occupied || id == view.localId) continue;
                const auto dot = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddCircleFilled({dot.x + 4, dot.y + 6}, 4,
                    ImGui::ColorConvertFloat4ToU32(color(slot.identity.color)));
                ImGui::Dummy({8, 8});
                ImGui::SameLine();
                ImGui::Text("%s", slot.identity.name.c_str());
                ImGui::SameLine(145);
                ImGui::TextDisabled("%s", !slot.ready ? "Cargando" : slot.alive ? "Vivo" : "Muerto");
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kAmber);
                ImGui::ProgressBar(std::min(slot.health / 100.0f, 1.0f), {88, 4}, "");
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kCyan);
                ImGui::ProgressBar(std::min(slot.shields / 200.0f, 1.0f), {88, 4}, "");
                ImGui::PopStyleColor();
            }
        }
        ImGui::End();
    }

    static inline std::atomic<Impl*> active_{};
    static inline Present realPresent_{};
    static inline Resize realResize_{};
    static inline SdlPollEvent realSdlPollEvent_{};
    static inline SdlSetRelativeMouseMode realSdlSetRelative_{};
    static inline SdlSetWindowGrab realSdlSetGrab_{};
    static inline SdlShowCursor realSdlShowCursor_{};
    static inline SdlWarpMouseInWindow realSdlWarpMouse_{};
    static inline SdlGetRelativeMouseState realSdlGetRelMouse_{};
    static inline SdlGetMouseState realSdlGetMouse_{};
    std::vector<void*> sdlHooked_;
    std::array<SdlKeyboardEvent, 512> sdlPressedKeys_{};
    void* sdlGrabWindow_{};
    std::atomic<int> sdlWantRelative_{0}, sdlWantGrab_{0}, sdlWantCursor_{1};
    bool sdlLastVisible_{false};
    net::CoopSession& session_;
    game::CoopManager& manager_;
    const game::IEngineBridge& engine_;
    std::filesystem::path configPath_;
    Config config_;
    std::mutex renderMutex_, windowMutex_;
    std::map<HWND, WNDPROC> previous_;
    ThreadQueue<WindowMessage> messages_{1024};
    std::atomic<HWND> window_{};
    HWND restoredWindow_{};
    IDXGISwapChain* chain_{};
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11RenderTargetView> target_;
    ImGuiContext* imgui_{};
    GameAssets nativeAssets_;
    ImFont* buttonFont_{};
    std::atomic<OverlayScreen> screen_{OverlayScreen::None}, previousScreen_{OverlayScreen::None};
    std::atomic_bool rendering_{}, captureMouse_{}, nativePresentSeen_{}, f11Capture_{};
    std::atomic_bool chatOpen_{}, chatEligible_{}, ignoreChatTriggerChar_{};
    std::atomic_bool openMultiplayerRequested_{}, nativeMultiplayerAvailable_{};
    bool wasChatOpen_{}, forceChat_{}, wasInMatch_{}, wasMatchJoined_{}, wasConnected_{}, fallbackHovered_{}, showMenuFallback_{}, forceStart_{};
    bool profilePending_{};
    std::uint64_t nextProfileAt_{};
    std::uint64_t uiEpoch_{};
    unsigned previewDirection_{}, previewPose_{};
    double previewStarted_{};
    char chatInput_[net::kMaxChat + 1]{};
    std::thread companionThread_;
    std::filesystem::path controlPath_, pendingCapturePath_;
    unsigned captureCounter_{}, captureFrames_{};
    int requestedTab_{-1}, selectedMap_{-1};
    bool openSettingsPopup_{};
    bool installed_{}, platformReady_{}, rendererReady_{};
    VtableTargets targets_;
    unsigned resizeCount_{};
    char name_[net::kMaxName + 1]{}, address_[254]{}, chat_[net::kMaxChat + 1]{};
    int hostPort_{}, joinPort_{};
    ImVec4 tint_;
    std::string connectError_;
    std::uint64_t trafficAt_{}, trafficEpoch_{};
    net::TransportStats lastTraffic_;
    double packetsIn_{}, packetsOut_{}, loss_{};
};

Overlay::Overlay(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
                 std::filesystem::path configPath)
    : impl_(std::make_unique<Impl>(session, manager, engine, std::move(configPath))) {}

Overlay::~Overlay() = default;
bool Overlay::install() { return impl_->install(); }
void Overlay::openMultiplayer() { impl_->openMultiplayer(); }
void Overlay::setNativeMultiplayerAvailable(bool available) { impl_->setNativeMultiplayerAvailable(available); }
void Overlay::shutdown() { impl_->shutdown(); }
} // namespace df::ui
