#include "ui/overlay.h"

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

struct WindowMessage {
    HWND window{};
    UINT message{};
    WPARAM wParam{};
    LPARAM lParam{};
};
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
        const bool show = visible_.load(std::memory_order_acquire);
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
        return (type >= 0x300u && type <= 0x304u) || // keyboard / text input
               (type >= 0x400u && type <= 0x403u) || // mouse motion / buttons / wheel
               (type >= 0x600u && type <= 0x655u);   // joystick / gamepad
    }

    static int onSdlPollEvent(void* event) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire)) {
            self->syncSdlInputMode();
        }
        while (true) {
            const int has = realSdlPollEvent_(event);
            if (!has || !event || !self || !self->rendering_.load(std::memory_order_acquire)) return has;
            const auto type = *reinterpret_cast<const std::uint32_t*>(event);
            if (self->visible_.load(std::memory_order_acquire) && isSdlInputEvent(type)) {
                continue; // Keep all gameplay input isolated while the F9 menu is open.
            }
            return has;
        }
    }

    static int onSdlSetRelativeMouseMode(int enabled) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self) {
            self->sdlWantRelative_.store(enabled, std::memory_order_release);
            if (self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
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
            if (self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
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
            if (self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
                return realSdlShowCursor_(1);
            }
        }
        return realSdlShowCursor_(toggle);
    }

    static void onSdlWarpMouseInWindow(void* window, int x, int y) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
            return; // Never recenter cursor while user interacts with the F9 menu.
        }
        realSdlWarpMouse_(window, x, y);
    }

    static std::uint32_t onSdlGetRelativeMouseState(int* x, int* y) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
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
        if (self && self->rendering_.load(std::memory_order_acquire) && self->visible_.load(std::memory_order_acquire)) {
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
                    self->visible_.store(!self->visible_.load());
                }
                return 0;
            }
            if (msg == WM_KEYDOWN && w == VK_F11 && (static_cast<std::uintptr_t>(l) & (1ull << 30)) == 0) {
                self->f11Capture_.store(true, std::memory_order_release);
                return 0;
            }
            const bool keyboard = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_IME_COMPOSITION;
            const bool mouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
                               msg == WM_MOUSELEAVE || msg == WM_NCMOUSELEAVE;
            if (keyboard || mouse || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
                msg == WM_INPUTLANGCHANGE || msg == WM_DEVICECHANGE || msg == WM_CAPTURECHANGED) {
                self->messages_.push({window, msg, w, l});
            }
            if (self->visible_.load()) {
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
        captureMouse_ = captureKeyboard_ = false;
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
                visible_.store(v != 0, std::memory_order_release);
            } else if (verb == "tab") {
                int t = 0;
                ss >> t;
                requestedTab_ = t;
            } else if (verb == "host") {
                int port = hostPort_;
                ss >> port;
                hostPort_ = std::clamp(port, 1, 65535);
                readProfile();
                const auto local = manager_.local();
                const std::uint8_t level = local.loaded ? local.levelIndex : 0;
                const std::uint8_t diff = local.loaded ? local.difficulty : 1;
                if (session_.host(static_cast<std::uint16_t>(hostPort_), config_.identity, config_.rules, level, diff)) {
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
                if (!path.empty()) pendingCapturePath_ = path;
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
                        struct SdlKeyEvent {
                            std::uint32_t type, timestamp, windowID;
                            std::uint8_t state, repeat, pad2, pad3;
                            std::int32_t scancode, sym;
                            std::uint16_t mod, pad4;
                            std::uint32_t unused;
                            std::uint8_t tail[24];
                        };
                        const std::uint32_t ts = getTicks ? getTicks() : 0;
                        if (verb == "keydown" || verb == "key") {
                            SdlKeyEvent down{0x300, ts, 1, 1, 0, 0, 0, sc, sym, 0, 0, 0, {}};
                            pushEvent(&down);
                        }
                        if (verb == "keyup" || verb == "key") {
                            SdlKeyEvent up{0x301, ts + 40, 1, 0, 0, 0, 0, sc, sym, 0, 0, 0, {}};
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

    void drawUiFrame(bool visible) {
        const auto view = session_.view();
        const auto local = manager_.local();
        if (view.connected() && local.loaded && view.level.levelIndex == local.levelIndex &&
            (hasTeammates(view) || local.missionComplete)) {
            hud(view, local);
        }
        if (visible) menu(view, local);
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
            if (auto* self = active_.load(std::memory_order_acquire); self && self->visible_.load()) {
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

        ImGuiContext* imCtx = ImGui::CreateContext();
        ImGui::SetCurrentContext(imCtx);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        theme();
        ImGui_ImplWin32_Init(overlayHwnd);
        ImGui_ImplDX11_Init(dev.Get(), ctx.Get());

        bool lastInteractive = false;
        bool lastKeyDown = false;
        Logger::instance().write(LogLevel::info, "Vulkan companion overlay ready (press F9 or Insert to toggle menu)");

        while (rendering_.load(std::memory_order_acquire) && !nativePresentSeen_.load(std::memory_order_acquire)) {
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
                visible_.store(!visible_.load());
            }
            lastKeyDown = keyDown;

            const bool show = visible_.load();
            if (show != lastInteractive) {
                SetWindowLongPtrW(overlayHwnd, GWL_EXSTYLE, show ? exInteractive : exClickThrough);
                SetWindowPos(overlayHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | (show ? 0 : SWP_NOACTIVATE));
                if (show) {
                    ClipCursor(nullptr);
                    SetForegroundWindow(overlayHwnd);
                    SetFocus(overlayHwnd);
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                } else if (IsWindow(gameHwnd)) {
                    SetForegroundWindow(gameHwnd);
                }
                lastInteractive = show;
            }

            if (IsIconic(gameHwnd) || !IsWindowVisible(gameHwnd) || (!gameFocused && !show)) {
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

            ImGui::SetCurrentContext(imCtx);
            pollControlFile();
            ImGui::GetIO().MouseDrawCursor = show;
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            drawUiFrame(show);
            ImGui::Render();

            const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            auto* rt = rtv.Get();
            ctx->OMSetRenderTargets(1, &rt, nullptr);
            ctx->ClearRenderTargetView(rt, clearColor);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

            inCompanionPresent_ = true;
            sc->Present(1, 0);
            inCompanionPresent_ = false;
            if (!pendingCapturePath_.empty()) {
                const auto targetPath = std::exchange(pendingCapturePath_, {});
                captureBackbuffer(sc.Get(), dev.Get(), ctx.Get(), targetPath);
            }
        }

        ImGui::SetCurrentContext(imCtx);
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(imCtx);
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
        const auto visible = visible_.load();
        ImGui::GetIO().MouseDrawCursor = visible;
        for (const auto& event : messages_.drain()) {
            if (event.window == desc.OutputWindow) {
                ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.wParam, event.lParam);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        drawUiFrame(visible);
        auto& io = ImGui::GetIO();
        captureMouse_ = visible && io.WantCaptureMouse;
        captureKeyboard_ = visible && io.WantCaptureKeyboard;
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
        if (!pendingCapturePath_.empty()) {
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
        ImGui::InputText("Player name", name_, sizeof(name_));
        ImGui::InputInt("Game port", &hostPort_);
        int maxPlayers = config_.rules.maxPlayers;
        if (ImGui::SliderInt("Max players", &maxPlayers, 2, static_cast<int>(net::kMaxPlayers))) {
            config_.rules.maxPlayers = static_cast<std::uint8_t>(maxPlayers);
        }
        int sprite = config_.identity.sprite;
        if (ImGui::Combo("Sprite", &sprite, net::kSprites.data(), static_cast<int>(net::kSprites.size()))) {
            config_.identity.sprite = static_cast<std::uint8_t>(sprite);
        }
        ImGui::ColorEdit3("Color tint", &tint_.x, ImGuiColorEditFlags_NoInputs);
        ImGui::SeparatorText("Lobby rules");
        ImGui::Checkbox("Friendly fire", &config_.rules.friendlyFire);
        ImGui::Checkbox("Doom respawn", &config_.rules.doomRespawn);
        ImGui::Checkbox("Weapon stay", &config_.rules.weaponStay);
        ImGui::Checkbox("Shared keys", &config_.rules.sharedKeys);
        int delay = config_.rules.respawnDelaySec;
        if (ImGui::SliderInt("Respawn delay", &delay, 0, 60, "%d sec")) {
            config_.rules.respawnDelaySec = static_cast<std::uint8_t>(delay);
        }
        if (!hosting && ImGui::Button("Host LAN")) {
            readProfile();
            config_.port = static_cast<std::uint16_t>(std::clamp(hostPort_, 1, 65535));
            if (session_.host(config_.port, config_.identity, config_.rules, local.levelIndex,
                              local.loaded ? local.difficulty : 1)) {
                session_.startWorker();
                saved();
            }
        }
        ImGui::EndDisabled();
        if (hosting && ImGui::Button("Stop hosting")) session_.disconnect("Host stopped the lobby");
    }

    void join(net::Endpoint endpoint, std::string address) {
        readProfile();
        config_.lastIp = std::move(address);
        config_.port = endpoint.port;
        if (session_.join(endpoint, config_.identity)) {
            session_.startWorker();
            saved();
        }
    }

    void joinTab(const net::SessionView& view) {
        const bool busy = view.connected() || view.mode == net::SessionMode::joining ||
                          view.mode == net::SessionMode::closing;
        ImGui::BeginDisabled(busy);
        ImGui::InputText("Player name", name_, sizeof(name_));
        ImGui::SeparatorText("Discovered LAN games");
        if (ImGui::BeginTable("lan", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto* label : {"Host", "Level", "Players", "Ping", ""}) ImGui::TableSetupColumn(label);
            ImGui::TableHeadersRow();
            for (const auto& game : view.games) {
                const auto label = net::toString(game.endpoint);
                ImGui::PushID(label.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(game.info.serverName.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(game.info.levelName.c_str());
                ImGui::TableNextColumn(); ImGui::Text("%u/%u", unsigned(game.info.playerCount), unsigned(game.info.maxPlayers));
                ImGui::TableNextColumn(); ImGui::Text("%u ms", unsigned(game.pingMs));
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Join")) join(game.endpoint, label.substr(0, label.find(':')));
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (view.games.empty()) ImGui::TextDisabled("Searching for LAN hosts");
        ImGui::SeparatorText("Direct connect");
        ImGui::InputText("IP address", address_, sizeof(address_));
        ImGui::InputInt("Port", &joinPort_);
        if (ImGui::Button("Connect")) {
            IN_ADDR ip{};
            if (InetPtonA(AF_INET, address_, &ip) == 1) {
                connectError_.clear();
                join({ntohl(ip.s_addr), static_cast<std::uint16_t>(std::clamp(joinPort_, 1, 65535))}, address_);
            } else {
                connectError_ = "Enter a valid IPv4 address";
            }
        }
        if (!connectError_.empty()) ImGui::TextColored(kAmber, "%s", connectError_.c_str());
        ImGui::EndDisabled();
    }

    void sessionTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        const bool host = view.mode == net::SessionMode::hosting;
        if (!view.connected()) {
            ImGui::TextDisabled("Join or host a lobby to see the roster and chat.");
            return;
        }
        ImGui::TextColored(kAmber, "Mission %u: %s", unsigned(view.level.levelIndex) + 1, view.level.levelName.c_str());
        if (local.loaded && local.missionComplete) {
            ImGui::SameLine();
            ImGui::TextColored(kCyan, "[OBJECTIVES COMPLETE]");
        }
        if (host) {
            if (selectedMap_ < 0 || selectedMap_ >= static_cast<int>(net::kLevelNames.size())) {
                selectedMap_ = static_cast<int>(view.level.levelIndex);
            }
            ImGui::SetNextItemWidth(220.0f);
            ImGui::Combo("##map-select", &selectedMap_, net::kLevelNames.data(), static_cast<int>(net::kLevelNames.size()));
            ImGui::SameLine();
            if (ImGui::SmallButton("Change Map")) {
                session_.changeLevel(static_cast<std::uint8_t>(selectedMap_), view.level.difficulty);
            }
            ImGui::SameLine();
            const bool hasNext = static_cast<std::size_t>(view.level.levelIndex) + 1 < net::kLevelNames.size();
            ImGui::BeginDisabled(!hasNext);
            if (local.loaded && local.missionComplete) {
                ImGui::PushStyleColor(ImGuiCol_Button, {0.55f, 0.36f, 0.08f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.72f, 0.48f, 0.11f, 1.0f});
            }
            if (ImGui::SmallButton("Next Mission >>") && hasNext) {
                const auto nextIdx = static_cast<std::uint8_t>(view.level.levelIndex + 1);
                selectedMap_ = nextIdx;
                session_.changeLevel(nextIdx, view.level.difficulty);
            }
            if (local.loaded && local.missionComplete) ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton("Sync Level")) session_.changeLevel(view.level.levelIndex, view.level.difficulty);
        } else {
            ImGui::SameLine();
            if (ImGui::SmallButton("Leave")) session_.disconnect();
        }
        if (ImGui::BeginTable("roster", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto* label : {"ID", "Name", "Sprite", "HP / Shield", "Ping", "Status", "Ready", ""}) {
                ImGui::TableSetupColumn(label);
            }
            ImGui::TableHeadersRow();
            for (std::size_t id = 0; id < net::kMaxPlayers; ++id) {
                const auto& slot = view.lobby.slots[id];
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%u", static_cast<unsigned>(id));
                ImGui::TableNextColumn();
                if (!slot.occupied) {
                    ImGui::TextDisabled("Open");
                    continue;
                }
                ImGui::TextColored(color(slot.identity.color), "%s", slot.identity.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(net::kSprites[slot.identity.sprite]);
                ImGui::TableNextColumn(); ImGui::Text("%u / %u", unsigned(slot.health), unsigned(slot.shields));
                ImGui::TableNextColumn(); ImGui::Text("%u ms", unsigned(slot.pingMs));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.alive ? "Alive" : "Dead");
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.ready ? "Yes" : "No");
                ImGui::TableNextColumn();
                if (host && id != 0) {
                    ImGui::PushID(static_cast<int>(id));
                    if (ImGui::SmallButton("Kick")) session_.kick(static_cast<std::uint8_t>(id));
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
        if (ImGui::InputText("Message", chat_, sizeof(chat_), ImGuiInputTextFlags_EnterReturnsTrue) &&
            chat_[0] && net::validUtf8(chat_) && session_.send(net::ChatMessage{view.localId, chat_})) {
            chat_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }

    void debugTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        ImGui::SeparatorText("Engine bindings");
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
            ImGui::TextDisabled("Local player unavailable");
        }
        ImGui::SeparatorText("Network");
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

    void menu(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        ImGui::SetNextWindowSize({714, 527}, ImGuiCond_FirstUseEver);
        bool show = true;
        if (ImGui::Begin("Dark Forces Co-op", &show)) {
            if (!view.status.empty()) ImGui::TextColored(kCyan, "%s", view.status.c_str());
            if (ImGui::BeginTabBar("coop")) {
                auto tabFlag = [&](int idx) -> ImGuiTabItemFlags {
                    return requestedTab_ == idx ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
                };
                if (ImGui::BeginTabItem("Host", nullptr, tabFlag(0))) { hostTab(view, local); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Join LAN", nullptr, tabFlag(1))) { joinTab(view); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Session & Chat", nullptr, tabFlag(2))) { sessionTab(view, local); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Debug", nullptr, tabFlag(3))) { debugTab(view, local); ImGui::EndTabItem(); }
                requestedTab_ = -1;
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
        if (!show) visible_ = false;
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
                ImGui::TextColored(kAmber, "MISSION COMPLETE - F9: Next Mission");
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
                ImGui::TextDisabled("%s", !slot.ready ? "Loading" : slot.alive ? "Alive" : "Dead");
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
    std::atomic_bool rendering_{}, visible_{}, captureMouse_{}, captureKeyboard_{}, nativePresentSeen_{}, f11Capture_{};
    std::thread companionThread_;
    std::filesystem::path controlPath_, pendingCapturePath_;
    unsigned captureCounter_{};
    int requestedTab_{-1}, selectedMap_{-1};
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
void Overlay::shutdown() { impl_->shutdown(); }
} // namespace df::ui
