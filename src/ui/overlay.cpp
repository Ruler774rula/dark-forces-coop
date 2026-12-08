#include "ui/overlay.h"
#include "ui/game_assets.h"

#include "common/config.h"
#include "common/logger.h"
#include "common/map_library.h"
#include "common/thread_queue.h"
#include "game/coop_manager.h"
#include "net/map_transfer.h"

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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <numbers>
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
constexpr ImVec4 kAmber{1.0f, 0.80f, 0.28f, 1.0f};
constexpr ImVec4 kCyan{0.42f, 0.94f, 0.48f, 1.0f};
constexpr ImVec4 kGreen{0.25f, 0.94f, 0.28f, 1.0f};
constexpr ImVec4 kMutedGreen{0.58f, 0.68f, 0.58f, 1.0f};
constexpr ImU32 kNativeGreenBar = IM_COL32(0, 142, 0, 255);
constexpr ImU32 kNativeGreenBg = IM_COL32(0, 31, 0, 255);
constexpr ImU32 kNativeGreenInset = IM_COL32(0, 21, 0, 232);
constexpr ImU32 kNativeGreenBorder = IM_COL32(22, 122, 28, 200);
constexpr ImU32 kNativeMutedText = IM_COL32(123, 125, 123, 255); // exact DAT_1403f4e70
constexpr ImU32 kNativeWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kNativeShadow = IM_COL32(0, 0, 0, 255);
constexpr ImU32 kNativeTitleTint = IM_COL32(100, 100, 100, 255); // exact 1400802e0 menu dim
constexpr ImU32 kNativeLegendBg = IM_COL32(0, 0, 0, 240);        // opaque enough to prevent native bar ghosting
constexpr float kNativeLegendRatio = 40.0f / 444.444458f;        // exact bar height ratio in 1402343c0
constexpr double kMenuTransitionSec = 0.250;                     // exact menu_transitionTime = 250ms
constexpr std::array kCharacters{
    "Comando", "Crix Madine", "Boba Fett", "Soldado de asalto",
    "Oficial imperial", "Ree-Yees", "Bossk", "Guardia gamorreano"
};
constexpr std::array kMissions{
    "Base secreta", "Talay: base Tak", "Ciudad de Anoat", "Centro de investigación",
    "Minas de Gromas", "Centro de detención", "Ramsees Hed", "Fábrica de robótica",
    "Nar Shaddaa", "Nave de Jabba", "Ciudad Imperial", "Estación de combustible",
    "Executor", "Arc Hammer", "El Vengador"
};
static_assert(kMissions.size() == net::kLevelNames.size());
constexpr std::array kDifficulty{"Fácil", "Medio", "Difícil"};

// GPU backbuffer snapshot used to render KEX's Menu_Transition scanline distortion smoothly.
struct TransitionBuffer {
    ComPtr<ID3D11Texture2D> prevTex, lastTex;
    ComPtr<ID3D11ShaderResourceView> prevSrv, lastSrv;
    UINT width{}, height{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    bool hasPrev{}, hasLast{};

    void reset() {
        prevSrv.Reset();
        lastSrv.Reset();
        prevTex.Reset();
        lastTex.Reset();
        width = height = 0;
        format = DXGI_FORMAT_UNKNOWN;
        hasPrev = hasLast = false;
    }

    static DXGI_FORMAT srvFormat(DXGI_FORMAT fmt) {
        switch (fmt) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
            default: return fmt;
        }
    }

    bool ensure(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC& srcDesc) {
        if (!dev || srcDesc.Width == 0 || srcDesc.Height == 0) return false;
        const DXGI_FORMAT fmt = srvFormat(srcDesc.Format);
        if (prevTex && lastTex && width == srcDesc.Width && height == srcDesc.Height && format == fmt) return true;
        reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = srcDesc.Width;
        td.Height = srcDesc.Height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, prevTex.ReleaseAndGetAddressOf())) ||
            FAILED(dev->CreateTexture2D(&td, nullptr, lastTex.ReleaseAndGetAddressOf())) ||
            FAILED(dev->CreateShaderResourceView(prevTex.Get(), nullptr, prevSrv.ReleaseAndGetAddressOf())) ||
            FAILED(dev->CreateShaderResourceView(lastTex.Get(), nullptr, lastSrv.ReleaseAndGetAddressOf()))) {
            reset();
            return false;
        }
        width = td.Width;
        height = td.Height;
        format = fmt;
        return true;
    }

    bool capture(IDXGISwapChain* chain, ID3D11Device* dev, ID3D11DeviceContext* ctx, bool toPrev) {
        if (!chain || !dev || !ctx) return false;
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf())))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        bb->GetDesc(&desc);
        if (!ensure(dev, desc)) return false;
        ID3D11Texture2D* dst = toPrev ? prevTex.Get() : lastTex.Get();
        if (desc.SampleDesc.Count > 1) {
            ctx->ResolveSubresource(dst, 0, bb.Get(), 0, format);
        } else {
            ctx->CopyResource(dst, bb.Get());
        }
        if (toPrev) hasPrev = true;
        else hasLast = true;
        return true;
    }

    void promoteLastToPrev(ID3D11DeviceContext* ctx) {
        if (!ctx || !hasLast || !prevTex || !lastTex) return;
        ctx->CopyResource(prevTex.Get(), lastTex.Get());
        hasPrev = true;
    }
};

template<class Snapshot>
bool inMainMenu(const Snapshot& local) {
    if constexpr (requires { local.inMainMenu; }) return local.inMainMenu;
    return !local.loaded && !local.loading;
}

std::string missionTitle(std::uint8_t index, const net::MapRef& map) {
    return map.custom() ? "Mapa: " + map.name : std::string(kMissions[index]);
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
    style.WindowRounding = 0.0f;
    style.ChildRounding = 2.0f;
    style.FrameRounding = 2.0f;
    style.PopupRounding = 0.0f;
    style.TabRounding = 2.0f;
    style.ScrollbarRounding = 2.0f;
    style.GrabRounding = 2.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.WindowPadding = {12, 10};
    style.FramePadding = {8, 5};
    style.ItemSpacing = {9, 7};

    // Authentic Dark Forces Remaster phosphor-green datapad + gunmetal palette.
    style.Colors[ImGuiCol_Text] = {0.94f, 0.98f, 0.94f, 1.0f};
    style.Colors[ImGuiCol_TextDisabled] = {0.50f, 0.62f, 0.50f, 1.0f};
    style.Colors[ImGuiCol_WindowBg] = {0.000f, 0.122f, 0.000f, 0.96f};
    style.Colors[ImGuiCol_ChildBg] = {0.000f, 0.086f, 0.000f, 0.88f};
    style.Colors[ImGuiCol_PopupBg] = {0.000f, 0.125f, 0.000f, 0.98f};
    style.Colors[ImGuiCol_Border] = {0.09f, 0.45f, 0.11f, 0.82f};
    style.Colors[ImGuiCol_BorderShadow] = {0.0f, 0.0f, 0.0f, 0.45f};
    style.Colors[ImGuiCol_FrameBg] = {0.000f, 0.068f, 0.000f, 0.95f};
    style.Colors[ImGuiCol_FrameBgHovered] = {0.000f, 0.240f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_FrameBgActive] = {0.000f, 0.360f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_TitleBg] = {0.16f, 0.18f, 0.22f, 1.0f};
    style.Colors[ImGuiCol_TitleBgActive] = {0.21f, 0.24f, 0.29f, 1.0f};
    style.Colors[ImGuiCol_TitleBgCollapsed] = {0.13f, 0.15f, 0.18f, 0.90f};
    style.Colors[ImGuiCol_ScrollbarBg] = {0.08f, 0.10f, 0.12f, 0.92f};
    style.Colors[ImGuiCol_ScrollbarGrab] = {0.000f, 0.360f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_ScrollbarGrabHovered] = {0.000f, 0.557f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_ScrollbarGrabActive] = {0.080f, 0.680f, 0.100f, 1.0f};
    style.Colors[ImGuiCol_CheckMark] = {0.28f, 0.96f, 0.30f, 1.0f};
    style.Colors[ImGuiCol_SliderGrab] = {0.000f, 0.557f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_SliderGrabActive] = {0.20f, 0.85f, 0.22f, 1.0f};
    style.Colors[ImGuiCol_Button] = {0.000f, 0.235f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_ButtonHovered] = {0.000f, 0.557f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_ButtonActive] = {0.000f, 0.420f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_Header] = {0.000f, 0.380f, 0.000f, 0.92f};
    style.Colors[ImGuiCol_HeaderHovered] = {0.000f, 0.557f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_HeaderActive] = {0.000f, 0.480f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_Separator] = {0.09f, 0.48f, 0.12f, 0.78f};
    style.Colors[ImGuiCol_Tab] = {0.000f, 0.185f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_TabHovered] = {0.000f, 0.557f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_TabSelected] = {0.000f, 0.450f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_TableHeaderBg] = {0.000f, 0.215f, 0.000f, 1.0f};
    style.Colors[ImGuiCol_TableBorderStrong] = {0.09f, 0.48f, 0.12f, 0.85f};
    style.Colors[ImGuiCol_TableBorderLight] = {0.06f, 0.34f, 0.08f, 0.65f};
    style.Colors[ImGuiCol_TableRowBg] = {0.000f, 0.085f, 0.000f, 0.40f};
    style.Colors[ImGuiCol_TableRowBgAlt] = {0.000f, 0.155f, 0.000f, 0.58f};
    style.Colors[ImGuiCol_TextSelectedBg] = {0.000f, 0.557f, 0.000f, 0.65f};
    style.Colors[ImGuiCol_NavHighlight] = {0.000f, 0.650f, 0.000f, 1.0f};
}
} // namespace

class Overlay::Impl {
public:
    Impl(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
         MapLibrary& maps, std::filesystem::path configPath)
        : maps_(maps), downloader_(maps), session_(session), manager_(manager), engine_(engine),
          configPath_(std::move(configPath)),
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
        const auto prev = screen_.exchange(screen);
        if (prev != screen) {
            const bool prevFull = (prev == OverlayScreen::MultiplayerHub ||
                                   prev == OverlayScreen::ServerBrowser ||
                                   prev == OverlayScreen::Lobby);
            const bool nextFull = (screen == OverlayScreen::MultiplayerHub ||
                                   screen == OverlayScreen::ServerBrowser ||
                                   screen == OverlayScreen::Lobby);
            if (prevFull || nextFull) {
                transitionFrom_ = prev;
                transitionTo_ = screen;
                transitionStartMs_ = net::monotonicMilliseconds();
                transitionActive_ = true;
                transitionCaptureFromBackbuffer_ = (prev == OverlayScreen::None && nextFull && !preCapturedBackbuffer_);
                preCapturedBackbuffer_ = false;
                transitionPromoteLast_ = prevFull;
                transitionTestFrac_ = -1.0f;
            }
            screenJustOpened_ = true;
        }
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
                if (type == 0x300u && !key.repeat && self->missionVoteEligible_.load() && !self->menuVisible() &&
                    !self->chatOpen_.load() && (key.symbol == 13 || key.symbol == 0x40000058)) {
                    self->missionVoteTogglePending_.store(true, std::memory_order_release);
                }
            }
            if ((self->menuVisible() && isSdlInputEvent(type)) ||
                (keyboard && self->chatOpen_.load()) ||
                ((type == 0x300u || type == 0x301u) && self->missionVoteEligible_.load() &&
                 !self->menuVisible() && !self->chatOpen_.load() &&
                 (key.symbol == 13 || key.symbol == 0x40000058)) ||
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
            if (msg == WM_KEYDOWN && w == VK_RETURN && !self->menuVisible() &&
                !self->chatOpen_.load() && self->missionVoteEligible_.load() &&
                (static_cast<std::uintptr_t>(l) & (1ull << 30)) == 0) {
                self->missionVoteTogglePending_.store(true, std::memory_order_release);
                return 0;
            }
            if (msg == WM_KEYUP && w == VK_RETURN && !self->menuVisible() &&
                !self->chatOpen_.load() && self->missionVoteEligible_.load()) {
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
                    SetCursor(self->customCursorReady_.load(std::memory_order_acquire)
                                  ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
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
        nativeTransition_.reset();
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
            } else if (verb == "map") {
                std::string name;
                std::getline(ss >> std::ws, name);
                maps_.refresh();
                const auto view = session_.view();
                for (const auto& entry : maps_.list()) {
                    if (entry.ref.name == name) session_.updateLobbyConfig(view.lobby.rules, 0, view.lobby.difficulty, entry.ref);
                }
            } else if (verb == "join") {
                int port = joinPort_;
                ss >> port;
                readProfile();
                if (const auto target = net::resolveEndpoint("127.0.0.1", static_cast<std::uint16_t>(port));
                    target && session_.join(*target, config_.identity)) {
                    session_.startWorker();
                    setScreen(OverlayScreen::Lobby);
                }
            } else if (verb == "download") {
                const auto view = session_.view();
                downloader_.start(view.server, view.lobby.map);
            } else if (verb == "ready") {
                session_.setLobbyReady(true);
            } else if (verb == "startmatch") {
                session_.startMatch(true);
            } else if (verb == "retlobby") {
                session_.returnToLobby();
            } else if (verb == "openmain") {
                const_cast<game::IEngineBridge&>(engine_).openMainMenu();
            } else if (verb == "automap") {
                int open = 1;
                std::int32_t zoom = 0;
                ss >> open >> zoom;
                const_cast<game::IEngineBridge&>(engine_).setAutomapForTest(open != 0, zoom);
            } else if (verb == "settings") {
                int open = 1;
                ss >> open;
                openSettingsPopup_ = (open != 0);
            } else if (verb == "playerpopup") {
                int slot = -1;
                ss >> slot;
                openPlayerPopupSlot_ = slot;
            } else if (verb == "transition") {
                float frac = 0.35f;
                ss >> frac;
                transitionActive_ = (frac >= 0.0f && frac < 1.0f);
                transitionTestFrac_ = transitionActive_ ? frac : -1.0f;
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

    float transitionFraction() {
        if (!transitionActive_) return -1.0f;
        if (transitionTestFrac_ >= 0.0f) return transitionTestFrac_;
        const double elapsed = static_cast<double>(net::monotonicMilliseconds() - transitionStartMs_) / 1000.0;
        if (elapsed >= kMenuTransitionSec) {
            transitionActive_ = false;
            return -1.0f;
        }
        return static_cast<float>(std::clamp(elapsed / kMenuTransitionSec, 0.0, 1.0));
    }

    // Reproduces KEX progs/Menu_Transition.shader pixel-for-pixel inside the datapad viewport:
    // KEX renders the datapad at 557x304 (main_window native resolution), so the shader's
    // 16px displacement equals (16 / 557) of the datapad width (~2.87% = ~35px at 1080p)
    // and its vertical wave frequency is frac * (304 / 3) cycles across the green viewport.
    static void drawTransitionDistortion(ImDrawList& draw, const TransitionBuffer* tb, ImVec2 vpPos, ImVec2 vpSize,
                                         ImVec2 innerMin, ImVec2 innerMax, float frac) {
        if (frac < 0.0f || frac >= 1.0f || vpSize.x <= 1.0f || vpSize.y <= 1.0f) return;
        const float innerW = innerMax.x - innerMin.x;
        const float innerH = innerMax.y - innerMin.y;
        if (innerW <= 2.0f || innerH <= 2.0f) return;

        constexpr int kStrips = 180;
        constexpr float kKexPanelW = 557.0f;
        constexpr float kKexPanelH = 304.0f;
        const float twoPi = 2.0f * std::numbers::pi_v<float>;
        // Hold strong opacity during the first half of the wipe, then smoothly dissolve into the new screen.
        const float fade = frac < 0.45f ? 1.0f : std::clamp((1.0f - frac) / 0.55f, 0.0f, 1.0f);
        const auto alpha = static_cast<ImU32>(fade * 255.0f);
        draw.PushClipRect(innerMin, innerMax, true);

        if (tb && tb->hasPrev && tb->prevSrv && tb->width > 0 && tb->height > 0) {
            const float uMinX = std::clamp((innerMin.x - vpPos.x) / vpSize.x, 0.0f, 1.0f);
            const float uMaxX = std::clamp((innerMax.x - vpPos.x) / vpSize.x, 0.0f, 1.0f);
            const float uMinY = std::clamp((innerMin.y - vpPos.y) / vpSize.y, 0.0f, 1.0f);
            const float uMaxY = std::clamp((innerMax.y - vpPos.y) / vpSize.y, 0.0f, 1.0f);
            const float uSpanX = uMaxX - uMinX;
            const float ampUv = uSpanX * (16.0f / kKexPanelW);
            const auto texId = reinterpret_cast<ImTextureID>(tb->prevSrv.Get());
            const ImU32 tint = IM_COL32(255, 255, 255, alpha);

            for (int i = 0; i < kStrips; ++i) {
                const float t0 = static_cast<float>(i) / static_cast<float>(kStrips);
                const float t1 = static_cast<float>(i + 1) / static_cast<float>(kStrips);
                const float yNorm = (t0 + t1) * 0.5f;
                const float sy0 = innerMin.y + innerH * t0;
                const float sy1 = innerMin.y + innerH * t1;
                const float v0 = uMinY + (uMaxY - uMinY) * t0;
                const float v1 = uMinY + (uMaxY - uMinY) * t1;
                const float addAmount = ampUv *
                    std::sin(twoPi * frac * (kKexPanelH / 3.0f) * yNorm);
                const float u0 = std::clamp(uMinX + addAmount, uMinX, uMaxX);
                const float u1 = std::clamp(uMaxX + addAmount, uMinX, uMaxX);
                draw.AddImage(texId, {innerMin.x, sy0}, {innerMax.x, sy1}, {u0, v0}, {u1, v1}, tint);
            }
        } else {
            // Companion fallback when entering from the Vulkan main menu (no Vulkan backbuffer access):
            // phosphor CRT horizontal wave sweep matching the exact 250ms distortion cadence.
            const float ampPx = innerW * (16.0f / kKexPanelW);
            for (int i = 0; i < kStrips; ++i) {
                const float t0 = static_cast<float>(i) / static_cast<float>(kStrips);
                const float t1 = static_cast<float>(i + 1) / static_cast<float>(kStrips);
                const float yNorm = (t0 + t1) * 0.5f;
                const float wave = std::sin(twoPi * frac * (kKexPanelH / 3.0f) * yNorm);
                const float intensity = std::abs(wave) * fade;
                const ImU32 col = wave >= 0.0f
                    ? IM_COL32(0, 142, 0, static_cast<int>(intensity * 135.0f))
                    : IM_COL32(0, 18, 0, static_cast<int>(intensity * 210.0f));
                const float shift = wave * ampPx;
                draw.AddRectFilled({innerMin.x + shift, innerMin.y + innerH * t0},
                                   {innerMax.x + shift, innerMin.y + innerH * t1}, col);
            }
        }
        draw.PopClipRect();
    }

    void drawClosingTransition(const TransitionBuffer* tb) {
        const float frac = transitionFraction();
        if (frac < 0.0f || transitionTo_ != OverlayScreen::None || transitionFrom_ == OverlayScreen::None) return;
        const auto* vp = ImGui::GetMainViewport();
        const float scale = std::clamp(vp->Size.y / 1080.0f, 0.55f, 1.5f);
        const bool fromHub = (transitionFrom_ == OverlayScreen::MultiplayerHub);
        const float frameW = fromHub ? std::min(vp->Size.x * 0.88f, 1225.0f * scale)
                                     : std::min(vp->Size.x * 0.92f, 1656.0f * scale);
        const float frameH = fromHub ? std::min(vp->Size.y * 0.725f, 782.0f * scale)
                                     : std::min(vp->Size.y * 0.730f, 786.0f * scale);
        const ImVec2 frameMin{vp->Pos.x + (vp->Size.x - frameW) * 0.5f,
                              vp->Pos.y + (fromHub ? 186.0f : 182.0f) * scale};
        const float x0Ratio = fromHub ? 0.070f : 0.044f;
        const float x1Ratio = fromHub ? 0.912f : 0.945f;
        const float y0Ratio = fromHub ? 0.108f : 0.078f;
        const float y1Ratio = fromHub ? 0.886f : 0.918f;
        const ImVec2 innerMin{frameMin.x + frameW * x0Ratio, frameMin.y + frameH * y0Ratio};
        const ImVec2 innerMax{frameMin.x + frameW * x1Ratio, frameMin.y + frameH * y1Ratio};
        drawTransitionDistortion(*ImGui::GetForegroundDrawList(), tb, vp->Pos, vp->Size, innerMin, innerMax, frac);
    }

    void drawUiFrame(GameAssets& assets, const TransitionBuffer* tb = nullptr) {
        const auto view = session_.view();
        const auto local = manager_.local();
        buttonFont_ = assets.button;
        const bool playing = view.connected() && view.matchJoined && view.lobby.inMatch &&
            local.loaded && !local.loading && local.levelIndex == view.level.levelIndex;
        chatEligible_ = playing;
        const bool voteActive = playing && view.lobby.missionComplete &&
            view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].occupied;
        missionVoteEligible_.store(voteActive && screen_.load() == OverlayScreen::None &&
                                   !chatOpen_.load() && !local.pauseMenuOpen,
                                   std::memory_order_release);
        if (missionVoteTogglePending_.exchange(false, std::memory_order_acq_rel) &&
            voteActive && screen_.load() == OverlayScreen::None && !chatOpen_.load() && !local.pauseMenuOpen) {
            const bool currentlyReady = view.lobby.slots[view.localId].lobbyReady;
            session_.setLobbyReady(!currentlyReady);
        }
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
                       screen == OverlayScreen::Lobby && hasMap(view.level.map)) {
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
            fullScreen(screen, view, local, assets, tb);
        } else {
            drawClosingTransition(tb);
            if (voteActive && !local.pauseMenuOpen) missionCompleteBanner(view, assets);
            if (playing || forceChat_) cornerChat(view);
            if (showMenuFallback_) menuFallback();
        }
        if (screen != OverlayScreen::None && assets.cursor.view) {
            const auto mousePos = ImGui::GetMousePos();
            if (mousePos.x > -1000.0f && mousePos.y > -1000.0f) {
                const float cw = static_cast<float>(assets.cursor.width);
                const float ch = static_cast<float>(assets.cursor.height);
                ImGui::GetForegroundDrawList()->AddImage(textureId(assets.cursor), mousePos,
                                                         {mousePos.x + cw, mousePos.y + ch});
            }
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
                SetCursor(self->customCursorReady_.load(std::memory_order_acquire)
                              ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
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
        TransitionBuffer companionTransition;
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
                    companionTransition.reset();
                    inCompanionPresent_ = true;
                    sc->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
                    inCompanionPresent_ = false;
                    rebuildRtv();
                }
            }

            if (transitionPromoteLast_.exchange(false)) {
                companionTransition.promoteLastToPrev(ctx.Get());
            }
            if (transitionCaptureFromBackbuffer_.exchange(false)) {
                companionTransition.hasPrev = false; // Vulkan main menu isn't in companion swapchain
            }

            const bool hasJediCursor = assets.cursor.view != nullptr;
            customCursorReady_.store(hasJediCursor, std::memory_order_release);
            ImGui::GetIO().MouseDrawCursor = show && !hasJediCursor;
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            drawUiFrame(assets, &companionTransition);
            ImGui::Render();

            const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            auto* rt = rtv.Get();
            ctx->OMSetRenderTargets(1, &rt, nullptr);
            ctx->ClearRenderTargetView(rt, clearColor);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

            if (menuVisible()) {
                companionTransition.capture(sc.Get(), dev.Get(), ctx.Get(), false);
            }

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
        // Pre-draw transition snapshot: if entering Multiplayer from the real native Main Menu,
        // grab the game's actual Main Menu backbuffer BEFORE ImGui draws over it!
        preCapturedBackbuffer_ = false;
        if (openMultiplayerRequested_.load(std::memory_order_acquire) && screen_.load() == OverlayScreen::None) {
            preCapturedBackbuffer_ = nativeTransition_.capture(chain, device_.Get(), context_.Get(), true);
        }
        if (transitionCaptureFromBackbuffer_.exchange(false)) {
            nativeTransition_.capture(chain, device_.Get(), context_.Get(), true);
        }
        if (transitionPromoteLast_.exchange(false)) {
            nativeTransition_.promoteLastToPrev(context_.Get());
        }
        const auto visible = menuVisible();
        const bool hasJediCursor = nativeAssets_.cursor.view != nullptr;
        customCursorReady_.store(hasJediCursor, std::memory_order_release);
        ImGui::GetIO().MouseDrawCursor = visible && !hasJediCursor;
        for (const auto& event : messages_.drain()) {
            if (event.window == desc.OutputWindow) {
                ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.wParam, event.lParam);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        drawUiFrame(nativeAssets_, &nativeTransition_);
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
        if (menuVisible()) {
            nativeTransition_.capture(chain, device_.Get(), context_.Get(), false);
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
        ImGui::TextColored(kAmber, "%s", missionTitle(view.level.levelIndex, view.level.map).c_str());
        if (local.loaded && local.missionComplete) {
            ImGui::SameLine();
            ImGui::TextColored(kCyan, "OBJETIVOS COMPLETADOS");
        }
        if (host) {
            if (selectedEpoch_ != view.level.sessionGeneration) {
                selectedEpoch_ = view.level.sessionGeneration;
                selectedLevel_ = view.level.levelIndex;
                selectedCustom_ = view.level.map;
            }
            ImGui::SetNextItemWidth(220.0f);
            missionCombo("##map-select", selectedLevel_, selectedCustom_);
            ImGui::SameLine();
            if (ImGui::SmallButton("Cambiar mapa")) {
                session_.changeLevel(selectedLevel_, view.level.difficulty, selectedCustom_);
            }
            ImGui::SameLine();
            const bool hasNext = !view.level.map.custom() &&
                static_cast<std::size_t>(view.level.levelIndex) + 1 < net::kCampaignLevelCount;
            ImGui::BeginDisabled(!hasNext);
            if (local.loaded && local.missionComplete) {
                ImGui::PushStyleColor(ImGuiCol_Button, {0.55f, 0.36f, 0.08f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.72f, 0.48f, 0.11f, 1.0f});
            }
            if (ImGui::SmallButton("Siguiente misión >>") && hasNext) {
                const auto nextIdx = static_cast<std::uint8_t>(view.level.levelIndex + 1);
                session_.changeLevel(nextIdx, view.level.difficulty);
            }
            if (local.loaded && local.missionComplete) ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton("Sincronizar misión")) {
                session_.changeLevel(view.level.levelIndex, view.level.difficulty, view.level.map);
            }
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
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##session_chat", "Escribe un mensaje · Enter para enviar", chat_, sizeof(chat_),
                                     ImGuiInputTextFlags_EnterReturnsTrue) &&
            chat_[0] && net::validUtf8(chat_) && session_.send(net::ChatMessage{view.localId, chat_})) {
            chat_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }


    static void drawShadowText(ImDrawList& draw, ImFont* font, float size, ImVec2 pos, ImU32 col,
                               const char* text, float shadow = 2.0f) {
        if (!text || !*text) return;
        draw.AddText(font, size, {pos.x + shadow, pos.y + shadow}, kNativeShadow, text);
        draw.AddText(font, size, pos, col, text);
    }

    static const GameTexture* rebelIcon(const GameAssets& assets, bool small) {
        const auto& frames = small ? assets.smallRebelCursor : assets.rebelCursor;
        const auto idx = static_cast<std::size_t>(std::max(0.0, ImGui::GetTime()) * 14.0) % frames.size();
        if (frames[idx].view) return &frames[idx];
        for (const auto& f : frames) if (f.view) return &f;
        return nullptr;
    }

    void groupTitle(const char* label, const GameAssets* assets = nullptr) {
        auto& draw = *ImGui::GetWindowDrawList();
        if (assets) {
            if (const auto* crest = rebelIcon(*assets, true)) {
                const auto p = ImGui::GetCursorScreenPos();
                const float iconSz = 19.0f;
                draw.AddImage(textureId(*crest), {p.x, p.y + 2.0f}, {p.x + iconSz, p.y + 2.0f + iconSz});
                ImGui::Dummy({iconSz + 7.0f, 0.0f});
                ImGui::SameLine(0.0f, 0.0f);
            }
        }
        if (assets && assets->heading) ImGui::PushFont(assets->heading);
        const auto textPos = ImGui::GetCursorScreenPos();
        auto* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        drawShadowText(draw, font, fontSize, textPos, kNativeWhite, label, 1.5f);
        ImGui::Dummy(ImGui::CalcTextSize(label));
        if (assets && assets->heading) ImGui::PopFont();
        const auto min = ImGui::GetCursorScreenPos();
        draw.AddLine(min, {min.x + ImGui::GetContentRegionAvail().x, min.y}, kNativeGreenBar, 2.0f);
        ImGui::Dummy({0, 6});
    }

    bool nativeDangerButton(const char* label, const GameAssets& assets, ImVec2 size = {0, 36}) {
        const float availW = ImGui::GetContentRegionAvail().x;
        const float w = size.x < 0.0f ? std::max(40.0f, availW) : size.x;
        const float h = size.y <= 0.0f ? 36.0f : size.y;
        const auto pos = ImGui::GetCursorScreenPos();
        bool pressed = ImGui::InvisibleButton(label, {w, h});
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool highlighted = hovered || focused;
        auto& draw = *ImGui::GetWindowDrawList();
        const ImVec2 end{pos.x + w, pos.y + h};
        const ImU32 fill = active ? IM_COL32(130, 18, 18, 255)
                         : highlighted ? IM_COL32(172, 24, 24, 255)
                         : IM_COL32(78, 14, 14, 245);
        draw.AddRectFilled(pos, end, fill, 2.0f);
        draw.AddRect(pos, end, highlighted ? IM_COL32(255, 92, 92, 255) : IM_COL32(175, 42, 42, 230),
                     2.0f, 0, focused ? 2.5f : 1.8f);
        if (focused) {
            if (const auto* crest = rebelIcon(assets, true)) {
                const float isz = std::min(18.0f, h - 10.0f);
                draw.AddImage(textureId(*crest), {pos.x + 8.0f, pos.y + (h - isz) * 0.5f},
                              {pos.x + 8.0f + isz, pos.y + (h + isz) * 0.5f});
            }
        }
        ImFont* font = assets.button ? assets.button : ImGui::GetFont();
        const float fontSize = font->FontSize;
        const char* hash = std::strstr(label, "##");
        const std::string visible = hash ? std::string(label, hash) : std::string(label);
        const auto ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, visible.c_str());
        drawShadowText(draw, font, fontSize, {pos.x + (w - ts.x) * 0.5f, pos.y + (h - ts.y) * 0.5f},
                       kNativeWhite, visible.c_str(), 1.5f);
        return pressed;
    }

    bool nativeActionButton(const char* label, const GameAssets& assets, ImVec2 size = {0, 42}, bool highlight = false) {
        const float availW = ImGui::GetContentRegionAvail().x;
        const float w = size.x < 0.0f ? std::max(40.0f, availW) : (size.x == 0.0f ? std::max(120.0f, ImGui::CalcTextSize(label).x + 36.0f) : size.x);
        const float h = size.y <= 0.0f ? 40.0f : size.y;
        const auto pos = ImGui::GetCursorScreenPos();
        bool pressed = ImGui::InvisibleButton(label, {w, h});
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool highlighted = hovered || focused;
        const float alpha = ImGui::GetStyle().Alpha;
        auto& draw = *ImGui::GetWindowDrawList();
        const ImVec2 end{pos.x + w, pos.y + h};
        const auto alphaByte = static_cast<ImU32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f);

        const GameTexture* tex = nullptr;
        if (active && assets.confirmBtnPressed.view) tex = &assets.confirmBtnPressed;
        else if (highlighted && assets.confirmBtnHover.view) tex = &assets.confirmBtnHover;
        else if (assets.confirmBtn.view) tex = &assets.confirmBtn;

        if (tex) {
            draw.AddImage(textureId(*tex), pos, end, {0, 0}, {1, 1}, IM_COL32(255, 255, 255, alphaByte));
            if (highlight && !active) {
                const ImU32 tint = highlighted ? IM_COL32(0, 152, 0, static_cast<int>(150 * alpha))
                                               : IM_COL32(0, 125, 0, static_cast<int>(90 * alpha));
                draw.AddRectFilled({pos.x + 5, pos.y + 4}, {end.x - 5, end.y - 4}, tint);
            } else if (focused && !active) {
                draw.AddRectFilled({pos.x + 5, pos.y + 4}, {end.x - 5, end.y - 4},
                                   IM_COL32(0, 142, 0, static_cast<int>(110 * alpha)));
            }
        } else {
            const ImU32 fill = active ? IM_COL32(0, 96, 0, alphaByte)
                             : highlighted ? IM_COL32(0, 142, 0, alphaByte)
                             : highlight ? IM_COL32(0, 88, 0, alphaByte)
                             : IM_COL32(0, 48, 0, alphaByte);
            draw.AddRectFilled(pos, end, fill, 2.0f);
            draw.AddRect(pos, end, highlighted ? IM_COL32(215, 36, 36, alphaByte) : IM_COL32(34, 140, 40, alphaByte), 2.0f, 0, 2.0f);
        }
        if (focused) {
            draw.AddRect({pos.x - 1.0f, pos.y - 1.0f}, {end.x + 1.0f, end.y + 1.0f},
                         IM_COL32(58, 232, 66, alphaByte), 2.0f, 0, 2.2f);
            if (const auto* crest = rebelIcon(assets, true)) {
                const float isz = std::min(18.0f, h - 10.0f);
                draw.AddImage(textureId(*crest), {pos.x + 9.0f, pos.y + (h - isz) * 0.5f},
                              {pos.x + 9.0f + isz, pos.y + (h + isz) * 0.5f});
            }
        }

        ImFont* font = assets.button ? assets.button : ImGui::GetFont();
        const float fontSize = font->FontSize;
        const char* hash = std::strstr(label, "##");
        const std::string visible = hash ? std::string(label, hash) : std::string(label);
        const auto ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, visible.c_str());
        const ImVec2 textPos{pos.x + (w - ts.x) * 0.5f, pos.y + (h - ts.y) * 0.5f};
        const ImU32 textCol = IM_COL32(255, 255, 255, alphaByte);
        drawShadowText(draw, font, fontSize, textPos, textCol, visible.c_str(), 1.5f);
        return pressed;
    }

    bool nativeArrowButton(const char* id, const GameAssets& assets, bool left, float sz = 28.0f) {
        const auto pos = ImGui::GetCursorScreenPos();
        bool pressed = ImGui::InvisibleButton(id, {sz, sz});
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool highlighted = hovered || focused;
        const auto alphaByte = static_cast<ImU32>(std::clamp(ImGui::GetStyle().Alpha, 0.0f, 1.0f) * 255.0f);
        auto& draw = *ImGui::GetWindowDrawList();
        const GameTexture& tex = left
            ? ((highlighted || active) && assets.arrowLeftActive.view ? assets.arrowLeftActive : assets.arrowLeft)
            : ((highlighted || active) && assets.arrowRightActive.view ? assets.arrowRightActive : assets.arrowRight);
        if (tex.view) {
            draw.AddImage(textureId(tex), pos, {pos.x + sz, pos.y + sz}, {0, 0}, {1, 1},
                          IM_COL32(255, 255, 255, alphaByte));
        } else {
            draw.AddRectFilled(pos, {pos.x + sz, pos.y + sz},
                               highlighted ? kNativeGreenBar : IM_COL32(0, 56, 0, alphaByte), 2.0f);
            drawShadowText(draw, ImGui::GetFont(), ImGui::GetFontSize(),
                           {pos.x + sz * 0.3f, pos.y + sz * 0.15f}, kNativeWhite, left ? "<" : ">", 1.0f);
        }
        if (focused) {
            draw.AddRect(pos, {pos.x + sz, pos.y + sz}, IM_COL32(58, 232, 66, alphaByte), 2.0f, 0, 2.0f);
        }
        return pressed;
    }

    bool primary(const char* label, ImVec2 size = {0, 40}) {
        ImGui::PushStyleColor(ImGuiCol_Button, {0.000f, 0.355f, 0.000f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.000f, 0.557f, 0.000f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, {0.000f, 0.430f, 0.000f, 1.0f});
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

    const char* hubHint(const net::SessionView& view) const {
        if (view.connected()) {
            return hubSelected_ == 0 ? "Vuelve a tu sala cooperativa LAN activa"
                                     : "Regresa al menú principal de Dark Forces";
        }
        if (hubSelected_ == 0) return "¡Crea una sala cooperativa LAN para hasta 8 jugadores!";
        if (hubSelected_ == 1) return "Explora salas en red local o conéctate mediante IP directa";
        return "Regresa al menú principal de Dark Forces";
    }

    void hub(const net::SessionView& view, const game::LocalPlayerSnapshot& local, const GameAssets& assets, float scale) {
        struct Entry { const char* label; int action; };
        std::vector<Entry> items;
        if (view.connected()) {
            items.push_back({"Abrir sala", 0});
            items.push_back({"Volver al menú", 3});
        } else {
            items.push_back({"Hospedar partida", 1});
            items.push_back({"Unirse a partida", 2});
            items.push_back({"Volver al menú", 3});
        }
        const int count = static_cast<int>(items.size());
        hubSelected_ = std::clamp(hubSelected_, 0, count - 1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_S)) hubSelected_ = (hubSelected_ + 1) % count;
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_W)) hubSelected_ = (hubSelected_ + count - 1) % count;

        // Pixel-matched to native Menú principal (10_main_menu_multijugador.png at 1920x1080):
        // rowH = 62px, 0px row gap, left = 111px, right = 33px, top = 135px, Rebel icon = 34x41 (1.2x CRT).
        const auto area = ImGui::GetContentRegionAvail();
        const float rowH = std::clamp(62.0f * scale, 34.0f, 92.0f);
        const float leftMargin = std::clamp(111.0f * scale, 56.0f, 168.0f);
        const float rightMargin = std::clamp(33.0f * scale, 16.0f, 50.0f);
        const float barWidth = std::max(220.0f, area.x - leftMargin - rightMargin);
        const float topStart = std::clamp(135.0f * scale, 52.0f, 204.0f);
        const float iconW = std::clamp(34.0f * scale, 18.0f, 52.0f);
        const float iconH = iconW * 1.2f;
        ImFont* itemFont = assets.menuItemFont ? assets.menuItemFont : (assets.heading ? assets.heading : ImGui::GetFont());
        const float fontSize = std::clamp(55.0f * scale, 28.0f, 82.0f);
        auto& draw = *ImGui::GetWindowDrawList();

        int triggered = -1;
        const bool confirmPressed = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ||
                                    ImGui::IsKeyPressed(ImGuiKey_Space);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + topStart);

        for (int i = 0; i < count; ++i) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + leftMargin);
            const auto rowPos = ImGui::GetCursorScreenPos();
            ImGui::PushID(i);
            const bool clicked = ImGui::InvisibleButton("##hubrow", {barWidth, rowH});
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            if (hovered) hubSelected_ = i;
            const bool selected = (hubSelected_ == i);

            if (selected) {
                draw.AddRectFilled(rowPos, {rowPos.x + barWidth, rowPos.y + rowH}, kNativeGreenBar);
                if (const auto* crest = rebelIcon(assets, false)) {
                    const float ix = rowPos.x - iconW - 14.0f * scale;
                    const float iy = rowPos.y + (rowH - iconH) * 0.5f;
                    draw.AddImage(textureId(*crest), {ix, iy}, {ix + iconW, iy + iconH});
                }
            }
            const auto ts = itemFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, items[i].label);
            const ImVec2 textPos{rowPos.x + 5.0f * scale, rowPos.y + (rowH - ts.y) * 0.5f};
            drawShadowText(draw, itemFont, fontSize, textPos, selected ? kNativeWhite : kNativeMutedText,
                           items[i].label, std::max(1.5f, 2.5f * scale));
            if (clicked || (selected && confirmPressed)) triggered = items[i].action;
        }
        ImGui::PopStyleVar();

        if (!view.status.empty() && view.mode == net::SessionMode::idle) {
            ImGui::SetCursorPosX(leftMargin);
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + barWidth);
            ImGui::TextColored(kAmber, "%s", view.status.c_str());
            ImGui::PopTextWrapPos();
        }

        if (triggered == 0) setScreen(OverlayScreen::Lobby);
        else if (triggered == 1) hostLobby(local);
        else if (triggered == 2) openBrowser();
        else if (triggered == 3) setScreen(OverlayScreen::None);
    }

    void browser(const net::SessionView& view, const GameAssets& assets, bool embedded = false) {
        groupTitle("SALAS EN RED LOCAL", &assets);
        const auto avail = ImGui::GetContentRegionAvail();
        const float tableH = std::max(115.0f, avail.y - (embedded ? 172.0f : 186.0f));
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        if (ImGui::BeginTable("Salas LAN", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
            ImGuiTableFlags_BordersOuter | ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_ScrollY,
            {0, tableH})) {
            ImGui::TableSetupColumn("Sala / Host", ImGuiTableColumnFlags_WidthStretch, 1.55f);
            ImGui::TableSetupColumn("Misión", ImGuiTableColumnFlags_WidthStretch, 1.45f);
            ImGui::TableSetupColumn("Jugadores", ImGuiTableColumnFlags_WidthStretch, 0.85f);
            ImGui::TableSetupColumn("Estado", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthStretch, 0.65f);
            ImGui::TableSetupColumn("##join", ImGuiTableColumnFlags_WidthFixed, 175.0f);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (const auto& game : view.games) {
                const auto endpoint = net::toString(game.endpoint);
                ImGui::PushID(endpoint.c_str());
                ImGui::TableNextRow(0, 42);
                ImGui::TableNextColumn();
                if (const auto* crest = rebelIcon(assets, true)) {
                    const auto cp = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddImage(textureId(*crest), {cp.x, cp.y + 4}, {cp.x + 18, cp.y + 22});
                    ImGui::Dummy({22, 0});
                    ImGui::SameLine(0, 0);
                }
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(game.info.serverName.c_str());
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                if (game.info.levelName == net::kLevelNames[game.info.levelIndex]) {
                    ImGui::TextUnformatted(kMissions[game.info.levelIndex]);
                } else {
                    ImGui::Text("Mapa: %s", game.info.levelName.c_str());
                }
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%u / %u", unsigned(game.info.playerCount), unsigned(game.info.maxPlayers));
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(game.info.inMatch ? kAmber : kGreen, "%s",
                    game.info.inMatch ? "EN PARTIDA" : "EN SALA");
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                if (assets.mono) ImGui::PushFont(assets.mono);
                ImGui::Text("%u ms", unsigned(game.pingMs));
                if (assets.mono) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(game.info.playerCount >= game.info.maxPlayers);
                if (nativeActionButton(game.info.inMatch ? "Entrar" : "Unirse", assets, {158, 32}, true)) {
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
        groupTitle("CONEXIÓN DIRECTA POR IP", &assets);
        ImGui::SetNextItemWidth(220);
        if (assets.mono) ImGui::PushFont(assets.mono);
        ImGui::InputText("IPv4", address_, sizeof(address_));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130);
        ImGui::InputInt("Puerto", &joinPort_, 0);
        if (assets.mono) ImGui::PopFont();
        ImGui::SameLine();
        if (nativeActionButton("Conectar", assets, {146, ImGui::GetFrameHeight() + 4.0f}, true)) connectDirect();
        ImGui::EndDisabled();
        if (!connectError_.empty()) ImGui::TextColored(kAmber, "%s", connectError_.c_str());
        if (view.mode == net::SessionMode::joining || !view.status.empty()) {
            ImGui::TextColored(kMutedGreen, "%s", view.mode == net::SessionMode::joining ? "Conectando…" : view.status.c_str());
        }
        ImGui::Spacing();
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        if (nativeActionButton("Actualizar", assets, {154, 40}, false) && session_.discover()) session_.startWorker();
        ImGui::EndDisabled();
        if (!embedded) {
            ImGui::SameLine();
            if (nativeActionButton("Volver", assets, {140, 40}, false)) {
                if (view.mode == net::SessionMode::joining) session_.stop();
                setScreen(OverlayScreen::MultiplayerHub);
            }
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
        groupTitle("JUGADORES", &assets);
        const float spacingY = 6.0f;
        const auto rowHeight = std::clamp((ImGui::GetContentRegionAvail().y - spacingY * 7.0f) / 8.0f,
                                          46.0f, 64.0f);
        if (inspectSlot_ >= 0 && (inspectSlot_ >= static_cast<int>(view.lobby.slots.size()) ||
                                  !view.lobby.slots[inspectSlot_].occupied)) {
            inspectSlot_ = -1;
        }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12, 6});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8, spacingY});
        const int pendingPopup = std::exchange(openPlayerPopupSlot_, -1);
        for (std::size_t id = 0; id < view.lobby.slots.size(); ++id) {
            const auto& slot = view.lobby.slots[id];
            const int slotId = static_cast<int>(id);
            const bool isSelected = (selectedRosterSlot_ == slotId && ImGui::IsPopupOpen("Opciones de jugador"));
            const bool isHoveredPrev = (hoveredRosterSlot_ == slotId);
            ImGui::PushID(slotId);
            const ImVec4 bg = !slot.occupied ? ImVec4{0.000f, 0.070f, 0.000f, 0.68f}
                            : (isSelected || isHoveredPrev) ? ImVec4{0.000f, 0.300f, 0.000f, 0.96f}
                            : ImVec4{0.000f, 0.145f, 0.000f, 0.92f};
            const ImVec4 border = (slot.occupied && (isSelected || isHoveredPrev))
                                ? ImVec4{0.18f, 0.86f, 0.22f, 1.0f}
                                : ImGui::GetStyleColorVec4(ImGuiCol_Border);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
            ImGui::PushStyleColor(ImGuiCol_Border, border);
            const auto cardPos = ImGui::GetCursorScreenPos();
            if (ImGui::BeginChild("jugador", {0, rowHeight}, ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                  ImGuiWindowFlags_NavFlattened)) {
                if (assets.mono) ImGui::PushFont(assets.mono);
                ImGui::TextColored(kMutedGreen, "%02u", unsigned(id + 1));
                if (assets.mono) ImGui::PopFont();
                ImGui::SameLine(0.0f, 10.0f);
                if (slot.occupied) {
                    const auto tint = color(slot.identity.color);
                    const auto p = ImGui::GetCursorScreenPos();
                    auto& draw = *ImGui::GetWindowDrawList();
                    draw.AddCircleFilled({p.x + 5.0f, p.y + 8.5f}, 4.5f, ImGui::ColorConvertFloat4ToU32(tint));
                    ImGui::Dummy({13.0f, 0.0f});
                    ImGui::SameLine(0.0f, 6.0f);
                    const auto* badge = id == net::kHostId ? "HOST" : slot.lobbyReady ? "LISTO" : "ESPERANDO";
                    const float badgeWidth = ImGui::CalcTextSize(badge).x;
                    const float nameWidth = std::max(36.0f, ImGui::GetContentRegionAvail().x - badgeWidth - 12.0f);
                    const auto textPos = ImGui::GetCursorScreenPos();
                    const auto textHeight = ImGui::GetTextLineHeight();
                    draw.PushClipRect(textPos, {textPos.x + nameWidth, textPos.y + textHeight}, true);
                    draw.AddText(textPos, ImGui::ColorConvertFloat4ToU32(tint), slot.identity.name.c_str());
                    draw.PopClipRect();
                    ImGui::Dummy({nameWidth, textHeight});
                    ImGui::SameLine(0.0f, 10.0f);
                    ImGui::TextColored(id == net::kHostId ? kAmber : slot.lobbyReady ? kGreen :
                        ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s", badge);

                    // Second line: character name on the left, ping cleanly aligned on the right.
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 1.0f);
                    char pingBuf[24];
                    std::snprintf(pingBuf, sizeof(pingBuf), "%u ms", unsigned(slot.pingMs));
                    if (assets.mono) ImGui::PushFont(assets.mono);
                    const float pingW = ImGui::CalcTextSize(pingBuf).x;
                    if (assets.mono) ImGui::PopFont();
                    ImGui::TextColored(kMutedGreen, "%s", kCharacters[slot.identity.sprite]);
                    ImGui::SameLine(std::max(120.0f, ImGui::GetWindowContentRegionMax().x - pingW - 2.0f));
                    if (assets.mono) ImGui::PushFont(assets.mono);
                    ImGui::TextDisabled("%s", pingBuf);
                    if (assets.mono) ImGui::PopFont();

                    // Full-card interactive button so both mouse and keyboard arrows/Enter open player options.
                    ImGui::SetCursorScreenPos(cardPos);
                    bool activated = ImGui::InvisibleButton("##slot_action", {ImGui::GetWindowWidth(), rowHeight});
                    const bool cardHovered = ImGui::IsItemHovered();
                    const bool cardFocused = ImGui::IsItemFocused();
                    if (!activated && cardFocused && !ImGui::GetIO().WantTextInput &&
                        (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
                        activated = true;
                    }
                    if (cardHovered || cardFocused) {
                        hoveredRosterSlot_ = slotId;
                        if (cardHovered) {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            ImGui::SetTooltip("Clic o Enter para opciones de %s", slot.identity.name.c_str());
                        }
                        if (activated) {
                            selectedRosterSlot_ = slotId;
                            playerPopupPos_ = {cardPos.x + ImGui::GetWindowWidth() * 0.42f, cardPos.y + rowHeight * 0.7f};
                            openPlayerPopupNow_ = true;
                        }
                    } else if (hoveredRosterSlot_ == slotId) {
                        hoveredRosterSlot_ = -1;
                    }
                    if (pendingPopup == slotId) {
                        selectedRosterSlot_ = slotId;
                        playerPopupPos_ = {cardPos.x + ImGui::GetWindowWidth() * 0.45f, cardPos.y + rowHeight * 0.65f};
                        openPlayerPopupNow_ = true;
                    }
                } else {
                    ImGui::TextDisabled("Libre");
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor(2);
            ImGui::PopID();
        }
        ImGui::PopStyleVar(2);

        if (std::exchange(openPlayerPopupNow_, false)) {
            ImGui::OpenPopup("Opciones de jugador");
        }

        if (selectedRosterSlot_ >= 0 && selectedRosterSlot_ < static_cast<int>(view.lobby.slots.size())) {
            const auto& target = view.lobby.slots[selectedRosterSlot_];
            const auto* vp = ImGui::GetMainViewport();
            const float popW = 310.0f;
            const ImVec2 clampedPos{
                std::clamp(playerPopupPos_.x, vp->Pos.x + 16.0f, vp->Pos.x + vp->Size.x - popW - 16.0f),
                std::clamp(playerPopupPos_.y, vp->Pos.y + 16.0f, vp->Pos.y + vp->Size.y - 290.0f)
            };
            ImGui::SetNextWindowPos(clampedPos, ImGuiCond_Appearing);
            ImGui::SetNextWindowSize({popW, 0.0f}, ImGuiCond_Always);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16, 14});
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8, 8});
            ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 2.0f);
            ImGui::PushStyleColor(ImGuiCol_PopupBg, {0.000f, 0.135f, 0.000f, 0.98f});
            ImGui::PushStyleColor(ImGuiCol_Border, {0.16f, 0.72f, 0.20f, 1.0f});
            if (ImGui::BeginPopup("Opciones de jugador")) {
                if (!target.occupied) {
                    ImGui::CloseCurrentPopup();
                } else {
                    const auto tint = color(target.identity.color);
                    const bool isHostSlot = (selectedRosterSlot_ == static_cast<int>(net::kHostId));
                    const bool isSelf = (selectedRosterSlot_ == static_cast<int>(view.localId));
                    if (const auto* crest = rebelIcon(assets, true)) {
                        const auto cp = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddImage(textureId(*crest), {cp.x, cp.y + 2}, {cp.x + 18, cp.y + 20});
                        ImGui::Dummy({22, 0});
                        ImGui::SameLine(0, 4);
                    }
                    if (assets.button) ImGui::PushFont(assets.button);
                    ImGui::TextColored(tint, "%s", target.identity.name.c_str());
                    if (assets.button) ImGui::PopFont();
                    ImGui::TextColored(kMutedGreen, "%s  ·  %u ms  ·  %s",
                        kCharacters[target.identity.sprite], unsigned(target.pingMs),
                        isHostSlot ? "HOST" : target.lobbyReady ? "LISTO" : "ESPERANDO");
                    const auto lineMin = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddLine(lineMin,
                        {lineMin.x + ImGui::GetContentRegionAvail().x, lineMin.y}, kNativeGreenBar, 1.5f);
                    ImGui::Dummy({0, 4});

                    if (!isSelf) {
                        const bool inspecting = (inspectSlot_ == selectedRosterSlot_);
                        if (nativeActionButton(inspecting ? "Volver a mi personaje" : "Ver personaje", assets, {-1, 34}, true)) {
                            inspectSlot_ = inspecting ? -1 : selectedRosterSlot_;
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    if (nativeActionButton("Mencionar en chat", assets, {-1, 34}, false)) {
                        std::snprintf(chat_, sizeof(chat_), "@%s ", target.identity.name.c_str());
                        focusLobbyChat_ = true;
                        ImGui::CloseCurrentPopup();
                    }
                    if (nativeActionButton("Copiar nombre", assets, {-1, 34}, false)) {
                        ImGui::SetClipboardText(target.identity.name.c_str());
                        ImGui::CloseCurrentPopup();
                    }
                    if (host && !isHostSlot) {
                        if (nativeDangerButton("Expulsar de la sala", assets, {-1, 36})) {
                            session_.kick(static_cast<std::uint8_t>(selectedRosterSlot_), "Expulsado por el anfitrión");
                            if (inspectSlot_ == selectedRosterSlot_) inspectSlot_ = -1;
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    if (nativeActionButton("Cerrar", assets, {-1, 32}, false) ||
                        (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::EndPopup();
            }
            ImGui::PopStyleColor(2);
            ImGui::PopStyleVar(3);
        }
    }

    void characterPreview(const net::SessionView& view, GameAssets& assets) {
        const bool inspecting = inspectSlot_ >= 0 && inspectSlot_ < static_cast<int>(view.lobby.slots.size()) &&
                                view.lobby.slots[inspectSlot_].occupied;
        const std::uint8_t displaySprite = inspecting ? view.lobby.slots[inspectSlot_].identity.sprite
                                                      : config_.identity.sprite;
        const ImVec4 displayTint = inspecting ? color(view.lobby.slots[inspectSlot_].identity.color) : tint_;

        const auto p = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = std::clamp(ImGui::GetContentRegionAvail().y - (inspecting ? 236.0f : 210.0f), 118.0f, 275.0f);
        const ImVec2 end{p.x + width, p.y + height};
        auto& draw = *ImGui::GetWindowDrawList();
        draw.AddRectFilled(p, end, IM_COL32(0, 18, 0, 255), 2);
        draw.PushClipRect(p, end, true);
        constexpr auto grid = IM_COL32(24, 148, 32, 42);
        const ImVec2 center{p.x + width * 0.5f, p.y + height * 0.48f};
        for (float x = center.x - 20; x > p.x; x -= 20) draw.AddLine({x, p.y}, {x, end.y}, grid);
        for (float x = center.x; x < end.x; x += 20) draw.AddLine({x, p.y}, {x, end.y}, grid);
        for (float y = p.y + 10; y < end.y; y += 20) draw.AddLine({p.x, y}, {end.x, y}, grid);
        draw.AddEllipse({center.x, end.y - height * 0.13f}, {width * 0.27f, height * 0.068f},
                        IM_COL32(36, 200, 44, 120), 0, 2.0f);
        if (const auto* frame = assets.character(displaySprite, previewPose_, previewDirection_,
                                                  ImGui::GetTime() - previewStarted_)) {
            const float resolution = frame->pointSampled ? 1.0f : 2.0f;
            const float w = frame->texture.width / resolution;
            const float h = frame->texture.height / resolution;
            const float canvasW = static_cast<float>(frame->canvasRight - frame->canvasLeft);
            const float canvasH = static_cast<float>(frame->canvasBottom - frame->canvasTop);
            const float scale = std::min(height * 0.80f / canvasH, width * 0.80f / canvasW);
            const ImVec2 min{center.x + (frame->offsetX - frame->canvasLeft - canvasW * 0.5f) * scale,
                end.y - height * 0.13f + (frame->offsetY - frame->canvasBottom) * scale};
            const ImVec4 tint{0.29f + displayTint.x * 0.71f, 0.29f + displayTint.y * 0.71f,
                              0.29f + displayTint.z * 0.71f, 1};
            assets.drawCharacter(draw, *frame, min, {min.x + w * scale, min.y + h * scale},
                                 ImGui::ColorConvertFloat4ToU32(tint));
        } else {
            draw.AddText({p.x + 14, center.y}, IM_COL32(150, 185, 150, 255), "Vista previa no disponible");
        }
        draw.PopClipRect();
        draw.AddRect(p, end, kNativeGreenBorder, 2, 0, 1.5f);
        ImGui::Dummy({width, height});
        if (inspecting) {
            ImGui::TextColored(kAmber, "Inspeccionando: %s", view.lobby.slots[inspectSlot_].identity.name.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Mi personaje")) inspectSlot_ = -1;
        }
    }

    void lobbyProfile(const net::SessionView& view, GameAssets& assets) {
        groupTitle("PERSONAJE", &assets);
        characterPreview(view, assets);
        ImGui::Dummy({0, 3});
        if (nativeArrowButton("##rotL", assets, true, 26.0f)) previewDirection_ = (previewDirection_ + 7) % 8;
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kMutedGreen, "Rotar");
        ImGui::SameLine();
        if (nativeArrowButton("##rotR", assets, false, 26.0f)) previewDirection_ = (previewDirection_ + 1) % 8;
        ImGui::SameLine(0.0f, 12.0f);
        constexpr std::array poses{"Quieto", "Caminar", "Disparar"};
        auto pose = static_cast<int>(previewPose_);
        ImGui::SetNextItemWidth(std::max(105.0f, ImGui::GetContentRegionAvail().x));
        if (ImGui::Combo("##postura", &pose, poses.data(), static_cast<int>(poses.size()))) {
            previewPose_ = static_cast<unsigned>(pose);
            previewStarted_ = ImGui::GetTime();
        }
        ImGui::Dummy({0, 2});
        ImGui::BeginDisabled(view.lobby.inMatch);
        ImGui::SetNextItemWidth(-74);
        bool changed = ImGui::InputText("Nombre", name_, sizeof(name_));
        const auto sprite = config_.identity.sprite;
        if (nativeArrowButton("##charL", assets, true, 26.0f)) {
            config_.identity.sprite = static_cast<std::uint8_t>((sprite + kCharacters.size() - 1) % kCharacters.size());
            inspectSlot_ = -1;
        }
        ImGui::SameLine();
        const float labelSpace = std::max(80.0f, ImGui::GetContentRegionAvail().x - 36.0f);
        const auto charLabel = kCharacters[config_.identity.sprite];
        const auto textSz = ImGui::CalcTextSize(charLabel);
        const auto labelPos = ImGui::GetCursorScreenPos();
        drawShadowText(*ImGui::GetWindowDrawList(), ImGui::GetFont(), ImGui::GetFontSize(),
                       {labelPos.x + std::max(0.0f, (labelSpace - textSz.x) * 0.5f), labelPos.y + 4.0f},
                       kNativeWhite, charLabel, 1.0f);
        ImGui::Dummy({labelSpace, 26.0f});
        ImGui::SameLine();
        if (nativeArrowButton("##charR", assets, false, 26.0f)) {
            config_.identity.sprite = static_cast<std::uint8_t>((sprite + 1) % kCharacters.size());
            inspectSlot_ = -1;
        }
        changed |= sprite != config_.identity.sprite;
        ImGui::Dummy({0, 2});
        struct Preset { const char* name; net::Color rgb; };
        constexpr std::array<Preset, 8> presets{{
            {"Azul Rebelde", {70, 145, 242}}, {"Ámbar Jedi", {246, 184, 82}},
            {"Verde Endor", {107, 200, 104}}, {"Rojo Sith", {232, 69, 75}},
            {"Púrpura Mace", {181, 108, 225}}, {"Cian Hoth", {79, 212, 226}},
            {"Naranja Piloto", {240, 129, 59}}, {"Blanco Storm", {239, 242, 247}}
        }};
        const float swatch = std::clamp((ImGui::GetContentRegionAvail().x - 7 * ImGui::GetStyle().ItemSpacing.x) / 8,
                                        13.0f, 30.0f);
        for (std::size_t i = 0; i < presets.size(); ++i) {
            if (i) ImGui::SameLine();
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::ColorButton("##tono", color(presets[i].rgb), ImGuiColorEditFlags_NoTooltip, {swatch, 24})) {
                tint_ = color(presets[i].rgb);
                inspectSlot_ = -1;
                changed = true;
            }
            ImGui::SetItemTooltip("%s", presets[i].name);
            ImGui::PopID();
        }
        ImGui::Dummy({0, 2});
        if (ImGui::ColorEdit3("Color personalizado", &tint_.x, ImGuiColorEditFlags_NoInputs)) {
            inspectSlot_ = -1;
            changed = true;
        }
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
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10, 8});
        if (ImGui::BeginChild("chat history", {0, -ImGui::GetFrameHeightWithSpacing() - 4.0f}, ImGuiChildFlags_Borders)) {
            const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 3;
            for (const auto& line : view.chat) chatLine(line);
            if (atBottom) ImGui::SetScrollHereY(1);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::SetNextItemWidth(-1);
        if (std::exchange(focusLobbyChat_, false)) ImGui::SetKeyboardFocusHere();
        if (ImGui::InputTextWithHint("##mensaje", "Escribe un mensaje · Enter para enviar", chat_, sizeof(chat_),
                                   ImGuiInputTextFlags_EnterReturnsTrue) &&
            chat_[0] && net::validUtf8(chat_) && session_.send(net::ChatMessage{view.localId, chat_})) {
            chat_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }

    bool hasMap(const net::MapRef& map) const { return !map.custom() || maps_.find(map).has_value(); }

    void scanMaps() {
        const auto now = net::monotonicMilliseconds();
        if (now < nextMapScan_) return;
        nextMapScan_ = now + 3000;
        maps_.refresh(); // only new or changed files are read again
    }

    // Campaign missions followed by the custom maps found on this PC.
    bool missionCombo(const char* id, std::uint8_t& level, net::MapRef& map) {
        scanMaps();
        bool changed = false;
        if (!ImGui::BeginCombo(id, missionTitle(level, map).c_str(), ImGuiComboFlags_HeightLarge)) return false;
        const auto custom = maps_.list();
        if (!custom.empty()) {
            ImGui::TextColored(kAmber, "MAPAS PERSONALIZADOS");
            for (std::size_t i = 0; i < custom.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(custom[i].ref.name.c_str(), map.hash == custom[i].ref.hash && map.custom())) {
                    level = 0;
                    map = custom[i].ref;
                    changed = true;
                }
                ImGui::PopID();
            }
            ImGui::Separator();
        }
        ImGui::TextColored(kAmber, "CÁMARA ACORAZADA");
        if (ImGui::Selectable("El Vengador (Prototipo)", !map.custom() && level == net::kAvengerLevelIndex)) {
            level = net::kAvengerLevelIndex;
            map = {};
            changed = true;
        }
        ImGui::Separator();
        ImGui::TextColored(kAmber, "CAMPAÑA");
        for (std::size_t i = 0; i < net::kCampaignLevelCount; ++i) {
            if (ImGui::Selectable(kMissions[i], !map.custom() && level == i)) {
                level = static_cast<std::uint8_t>(i);
                map = {};
                changed = true;
            }
        }
        ImGui::EndCombo();
        return changed;
    }

    // Shown to a player who does not have the lobby's map yet.
    void mapDownload(const net::SessionView& view, const GameAssets& assets) {
        const auto& map = view.lobby.map;
        if (!map.custom()) return;
        scanMaps();
        if (hasMap(map)) {
            ImGui::TextColored(kGreen, "Tienes este mapa");
            return;
        }
        const auto status = downloader_.status();
        const bool current = status.map == map;
        ImGui::TextColored(kAmber, "No tienes este mapa");
        if (current && status.state == net::MapDownloader::State::downloading) {
            char text[48];
            std::snprintf(text, sizeof text, "%.1f / %.1f MB", status.received / 1048576.0, map.size / 1048576.0);
            ImGui::ProgressBar(float(status.received) / float(map.size), {-1, 0}, text);
            return;
        }
        if (current && status.state == net::MapDownloader::State::failed) {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(kAmber, "%s", status.error.c_str());
            ImGui::PopTextWrapPos();
        }
        char label[64];
        std::snprintf(label, sizeof label, "Descargar mapa (%.1f MB)", map.size / 1048576.0);
        if (nativeActionButton(label, assets, {-1, 36}, true)) downloader_.start(view.server, map);
    }

    void lobbyMission(const net::SessionView& view, const GameAssets& assets, bool host, int count) {
        groupTitle("MISIÓN", &assets);
        auto mission = view.lobby.levelIndex;
        auto map = view.lobby.map;
        auto difficulty = static_cast<int>(view.lobby.difficulty);
        auto rules = view.lobby.rules;
        ImGui::BeginDisabled(!host || view.lobby.inMatch);
        ImGui::SetNextItemWidth(-1);
        bool changed = missionCombo("##misión", mission, map);
        const auto& icon = assets.difficulty[difficulty];
        if (icon.view) {
            ImGui::Image(textureId(icon), {34, 34 * float(icon.height) / float(icon.width)});
            ImGui::SameLine();
        }
        ImGui::SetNextItemWidth(-1);
        changed |= ImGui::Combo("##dificultad", &difficulty, kDifficulty.data(), static_cast<int>(kDifficulty.size()));
        ImGui::EndDisabled();
        if (!host) mapDownload(view, assets);
        if (nativeActionButton("Ajustes de sala", assets, {-1, 36}, false) || std::exchange(openSettingsPopup_, false)) {
            ImGui::OpenPopup("Ajustes de sala");
        }
        const auto* vp = ImGui::GetMainViewport();
        const float sc = std::clamp(vp->Size.y / 1080.0f, 0.65f, 1.35f);
        const ImVec2 popSize{std::min(vp->Size.x * 0.72f, 650.0f * sc), std::min(vp->Size.y * 0.72f, 470.0f * sc)};
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::SetNextWindowSize(popSize, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, {0, 0, 0, 0});
        if (ImGui::BeginPopup("Ajustes de sala", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar)) {
            const auto pos = ImGui::GetWindowPos();
            const auto sz = ImGui::GetWindowSize();
            auto& draw = *ImGui::GetWindowDrawList();
            if (assets.panel.view) {
                draw.AddImage(textureId(assets.panel), pos, {pos.x + sz.x, pos.y + sz.y});
            } else {
                draw.AddRectFilled(pos, {pos.x + sz.x, pos.y + sz.y}, kNativeGreenBg);
                draw.AddRect(pos, {pos.x + sz.x, pos.y + sz.y}, kNativeGreenBorder, 0, 0, 2);
            }
            ImFont* hdrFont = assets.barFont ? assets.barFont : (assets.heading ? assets.heading : ImGui::GetFont());
            const float hdrSize = std::clamp(hdrFont->FontSize * 0.85f * sc, 16.0f, 24.0f);
            const char* hdrText = "Ajustes de sala";
            const auto hts = hdrFont->CalcTextSizeA(hdrSize, FLT_MAX, 0.0f, hdrText);
            drawShadowText(draw, hdrFont, hdrSize,
                           {pos.x + (sz.x - hts.x) * 0.5f, pos.y + sz.y * 0.060f - hts.y * 0.5f},
                           kNativeWhite, hdrText, 1.5f);

            char footerBuf[96];
            std::snprintf(footerBuf, sizeof(footerBuf), "Puerto de la sala: %u", unsigned(view.gamePort));
            const auto fts = hdrFont->CalcTextSizeA(hdrSize * 0.85f, FLT_MAX, 0.0f, footerBuf);
            drawShadowText(draw, hdrFont, hdrSize * 0.85f,
                           {pos.x + (sz.x - fts.x) * 0.5f, pos.y + sz.y * 0.946f - fts.y * 0.5f},
                           IM_COL32(225, 232, 225, 255), footerBuf, 1.5f);

            const ImVec2 innerPos{pos.x + sz.x * 0.088f, pos.y + sz.y * 0.125f};
            const ImVec2 innerSz{sz.x * 0.806f, sz.y * 0.745f};
            ImGui::SetCursorScreenPos(innerPos);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10, 6});
            if (ImGui::BeginChild("##ajustes_inner", innerSz, ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened)) {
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
                if (host) {
                    ImGui::Spacing();
                    ImGui::SetNextItemWidth(130);
                    if (ImGui::InputInt("Puerto para próxima sala", &hostPort_, 0)) {
                        hostPort_ = std::clamp(hostPort_, 1, 65535);
                        config_.port = static_cast<std::uint16_t>(hostPort_);
                        saved();
                    }
                }
                ImGui::Spacing();
                const float btnW = 165.0f;
                ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - btnW) * 0.5f);
                if (nativeActionButton("Cerrar", assets, {btnW, 38}, true) ||
                    (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        if (changed && host && !view.lobby.inMatch) {
            session_.updateLobbyConfig(rules, mission, static_cast<std::uint8_t>(difficulty), map);
            if (config_.rules != rules) {
                config_.rules = rules;
                saved();
            }
        }
        ImGui::Spacing();
        groupTitle("CHAT DE SALA", &assets);
        lobbyChat(view);
    }

    void lobby(const net::SessionView& view, GameAssets& assets) {
        if (!view.connected() || view.localId >= net::kMaxPlayers) {
            ImGui::TextColored(kMutedGreen, "%s", view.mode == net::SessionMode::joining ? "Conectando…" : "Sala no disponible");
            if (nativeActionButton("Volver", assets, {150, 40}, false)) setScreen(OverlayScreen::MultiplayerHub);
            return;
        }
        const bool host = view.mode == net::SessionMode::hosting;
        const int count = static_cast<int>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
            [](const net::Slot& slot) { return slot.occupied; }));
        const auto& ownSlot = view.lobby.slots[view.localId];
        const float buttonsHeight = view.lobby.inMatch ? 90.0f : 68.0f;
        const auto avail = ImGui::GetContentRegionAvail();
        const float gap = 14.0f;
        const float width = (avail.x - 2 * gap) / 3.0f;
        const float height = std::max(140.0f, avail.y - buttonsHeight);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.000f, 0.088f, 0.000f, 0.85f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16, 14});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10, 8});
        if (ImGui::BeginChild("Jugadores", {width, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyRoster(view, assets, host);
        ImGui::EndChild();
        ImGui::SameLine(0.0f, gap);
        if (ImGui::BeginChild("Perfil", {width, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyProfile(view, assets);
        ImGui::EndChild();
        ImGui::SameLine(0.0f, gap);
        if (ImGui::BeginChild("Misión y chat", {0, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyMission(view, assets, host, count);
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::Dummy({0, 6});
        if (view.lobby.inMatch) {
            ImGui::TextColored(kAmber, "PARTIDA EN CURSO — Misión actual: %s",
                               missionTitle(view.lobby.levelIndex, view.lobby.map).c_str());
            ImGui::BeginDisabled(!hasMap(view.lobby.map));
            if (nativeActionButton(view.matchJoined ? "Continuar partida" : "Unirse a la partida", assets, {245, 42}, true)) {
                if (view.matchJoined) setScreen(OverlayScreen::None);
                else session_.joinMatch();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else if (host) {
            const auto ready = 1 + std::count_if(view.lobby.slots.begin() + 1, view.lobby.slots.end(),
                [](const net::Slot& slot) { return slot.occupied && slot.lobbyReady; });
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ready == count ? kGreen : kAmber, "Listos: %d / %d", static_cast<int>(ready), count);
            ImGui::SameLine();
            ImGui::BeginDisabled(ready == count);
            ImGui::Checkbox("Forzar inicio", &forceStart_);
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 20.0f);
            ImGui::BeginDisabled(ready != count && !forceStart_);
            if (nativeActionButton("Empezar partida", assets, {236, 42}, true)) session_.startMatch(forceStart_);
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else {
            ImGui::BeginDisabled(!ownSlot.lobbyReady && !hasMap(view.lobby.map));
            if (nativeActionButton(ownSlot.lobbyReady ? "Cancelar listo" : "¡Estoy listo!", assets, {214, 42}, true)) {
                session_.setLobbyReady(!ownSlot.lobbyReady);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (nativeActionButton(host ? "Cerrar sala" : "Salir de la sala", assets, {188, 42}, false)) {
            session_.disconnect(host ? "El anfitrión cerró la sala" : "Salió de la sala");
            setScreen(host ? OverlayScreen::MultiplayerHub : OverlayScreen::ServerBrowser);
        }
    }

    void drawBottomLegend(ImDrawList& draw, ImVec2 vpPos, ImVec2 vpSize, float scale, const GameAssets& assets,
                          bool showEnter, bool showEsc) {
        // Exact KEX bottom bar height (40 / 444.444458 = 9.0% of viewport height) & color (0xA0000000).
        const float barH = std::max(44.0f, vpSize.y * kNativeLegendRatio);
        const float barY = vpPos.y + vpSize.y - barH;
        draw.AddRectFilled({vpPos.x, barY}, {vpPos.x + vpSize.x, vpPos.y + vpSize.y}, kNativeLegendBg);

        ImFont* labelFont = assets.legendFont ? assets.legendFont : (assets.button ? assets.button : ImGui::GetFont());
        const float labelSz = std::clamp(27.0f * scale, 15.0f, 36.0f);
        const float keySz = std::clamp(17.0f * scale, 11.0f, 22.0f);
        float x = vpPos.x + 20.0f * scale;
        const float cy = barY + barH * 0.5f;

        auto drawPrompt = [&](const char* key, const char* label) {
            const auto kts = labelFont->CalcTextSizeA(keySz, FLT_MAX, 0.0f, key);
            const float kw = std::max(56.0f * scale, kts.x + 22.0f * scale);
            const float kh = std::clamp(44.0f * scale, 26.0f, 56.0f);
            const ImVec2 kmin{x, cy - kh * 0.5f};
            const ImVec2 kmax{x + kw, cy + kh * 0.5f};
            draw.AddRectFilled(kmin, kmax, IM_COL32(58, 62, 66, 238), 5.0f);
            draw.AddRect(kmin, kmax, IM_COL32(128, 134, 140, 225), 5.0f, 0, 1.8f);
            draw.AddText(labelFont, keySz, {kmin.x + (kw - kts.x) * 0.5f, kmin.y + (kh - kts.y) * 0.5f},
                         IM_COL32(238, 240, 242, 255), key);
            x = kmax.x + 12.0f * scale;
            const auto lts = labelFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, label);
            drawShadowText(draw, labelFont, labelSz, {x, cy - lts.y * 0.5f}, kNativeWhite, label, 2.0f);
            x += lts.x + 30.0f * scale;
        };
        if (showEnter) drawPrompt("Enter", "Seleccionar");
        if (showEsc) drawPrompt("Esc", "Volver");

        const char* copy = "1995-2024 TM and © Lucasfilm Ltd.";
        const float copySz = std::clamp(18.0f * scale, 12.0f, 24.0f);
        const auto cts = labelFont->CalcTextSizeA(copySz, FLT_MAX, 0.0f, copy);
        draw.AddText(labelFont, copySz, {vpPos.x + (vpSize.x - cts.x) * 0.5f, cy - cts.y * 0.5f},
                     IM_COL32(44, 48, 54, 210), copy);

        const char* agentName = name_[0] ? name_ : "Kyle Katarn";
        const auto nts = labelFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, agentName);
        float rx = vpPos.x + vpSize.x - 22.0f * scale;
        if (const auto* crest = rebelIcon(assets, true)) {
            const float isz = std::clamp(38.0f * scale, 22.0f, 48.0f);
            rx -= isz;
            draw.AddImage(textureId(*crest), {rx, cy - isz * 0.5f}, {rx + isz, cy + isz * 0.5f});
            rx -= 12.0f * scale;
        }
        drawShadowText(draw, labelFont, labelSz, {rx - nts.x, cy - nts.y * 0.5f}, kNativeWhite, agentName, 2.0f);
    }

    void fullScreen(OverlayScreen screen, const net::SessionView& view, const game::LocalPlayerSnapshot& local,
                    GameAssets& assets, const TransitionBuffer* tb) {
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        if (std::exchange(screenJustOpened_, false)) {
            ImGui::SetNextWindowFocus();
        }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, {0.0f, 0.0f, 0.0f, 1.0f});
        if (ImGui::Begin("##Multijugador", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            const auto p = viewport->Pos;
            const auto size = viewport->Size;
            const float scale = std::clamp(size.y / 1080.0f, 0.50f, 2.0f);
            auto& draw = *ImGui::GetWindowDrawList();

            // Exact native TitleScreen.png darkening (100/255 = 0xFF646464 from 1400802e0.c).
            if (assets.title.view) {
                const auto& image = assets.title;
                const float cover = std::max(size.x / float(image.width), size.y / float(image.height));
                const ImVec2 uv{size.x / (cover * float(image.width)), size.y / (cover * float(image.height))};
                draw.AddImage(textureId(image), p, {p.x + size.x, p.y + size.y},
                    {(1 - uv.x) * 0.5f, (1 - uv.y) * 0.5f}, {(1 + uv.x) * 0.5f, (1 + uv.y) * 0.5f},
                    kNativeTitleTint);
            }

            const float transFrac = transitionFraction();
            const bool isHub = (screen == OverlayScreen::MultiplayerHub);
            const GameTexture& frameTex = (!isHub && assets.vaultPanel.view) ? assets.vaultPanel : assets.panel;
            const bool isVault = (!isHub && assets.vaultPanel.view != nullptr);
            // Exact native datapad coordinates measured from 10_main_menu_multijugador.png (1920x1080):
            // main_window sits at w=1225, h=782, y=186..968 (15px above the 97px bottom legend bar).
            const float frameW = isHub ? std::min(size.x * 0.88f, 1225.0f * scale)
                                       : std::min(size.x * 0.92f, 1656.0f * scale);
            const float frameH = isHub ? std::min(size.y * 0.725f, 782.0f * scale)
                                       : std::min(size.y * 0.730f, 786.0f * scale);
            const ImVec2 frameMin{p.x + (size.x - frameW) * 0.5f, p.y + (isHub ? 186.0f : 182.0f) * scale};
            const ImVec2 frameMax{frameMin.x + frameW, frameMin.y + frameH};

            // Centered bold white screen title matching native Menú principal (y=84..146 at 1080p)
            // with KEX's cos(2*PI*t) transition dip from 140177a70.c.
            const char* screenTitle = screen == OverlayScreen::Lobby ? "Sala multijugador"
                                    : screen == OverlayScreen::ServerBrowser ? "Unirse a partida"
                                    : "Multijugador";
            ImFont* tFont = assets.titleFont ? assets.titleFont : (assets.heading ? assets.heading : ImGui::GetFont());
            const float tSize = std::clamp(64.0f * scale, 28.0f, 96.0f);
            const auto tts = tFont->CalcTextSizeA(tSize, FLT_MAX, 0.0f, screenTitle);
            float titleOffsetY = 0.0f;
            if (transFrac >= 0.0f) {
                titleOffsetY = -(1.0f - std::cos(transFrac * 2.0f * std::numbers::pi_v<float>)) * 36.0f * scale;
            }
            drawShadowText(draw, tFont, tSize,
                           {p.x + (size.x - tts.x) * 0.5f, p.y + 84.0f * scale + titleOffsetY},
                           kNativeWhite, screenTitle, std::max(2.0f, 3.0f * scale));

            // Metallic datapad frame with authentic phosphor-green screen interior.
            if (frameTex.view) {
                draw.AddImage(textureId(frameTex), frameMin, frameMax);
                // Native disabled scrollbar rail on main_window.png matching native Menú principal.
                if (isHub && assets.arrowUpDisabled.view && assets.arrowDownDisabled.view && assets.sliderMiddle.view) {
                    const float railX0 = frameMin.x + frameW * 0.946f;
                    const float railW = frameW * 0.036f;
                    const float arrowH = railW * 1.15f;
                    const float upY0 = frameMin.y + frameH * 0.145f;
                    const float dnY1 = frameMin.y + frameH * 0.870f;
                    draw.AddImage(textureId(assets.arrowUpDisabled), {railX0, upY0}, {railX0 + railW, upY0 + arrowH});
                    draw.AddImage(textureId(assets.arrowDownDisabled), {railX0, dnY1 - arrowH}, {railX0 + railW, dnY1});
                    const float trackY0 = upY0 + arrowH + 4.0f * scale;
                    const float trackY1 = dnY1 - arrowH - 4.0f * scale;
                    if (trackY1 > trackY0) {
                        const float tileH = std::max(4.0f, 6.0f * scale);
                        const float tx0 = railX0 + railW * 0.08f;
                        const float tx1 = railX0 + railW * 0.92f;
                        for (float ty = trackY0; ty < trackY1; ty += tileH) {
                            draw.AddImage(textureId(assets.sliderMiddle), {tx0, ty},
                                          {tx1, std::min(trackY1, ty + tileH)});
                        }
                    }
                }
            } else {
                draw.AddRectFilled(frameMin, frameMax, kNativeGreenBg);
                draw.AddRect(frameMin, frameMax, IM_COL32(82, 92, 108, 255), 0, 0, 6.0f);
            }

            // Top recessed metallic header hint bar & bottom metallic footer status bar.
            const char* topHint = isHub ? hubHint(view)
                                : screen == OverlayScreen::ServerBrowser
                                    ? "Selecciona una sala en red local o conéctate mediante IP directa"
                                : view.lobby.inMatch
                                    ? "¡Partida en curso! Únete ahora o espera a la siguiente misión"
                                    : "Configura tu personaje, misión y reglas antes de iniciar la partida";
            char footerBuf[160];
            const char* agentName = name_[0] ? name_ : "Kyle Katarn";
            if (screen == OverlayScreen::Lobby && view.connected()) {
                const int occupied = static_cast<int>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
                    [](const net::Slot& s) { return s.occupied; }));
                std::snprintf(footerBuf, sizeof(footerBuf), "Agente: %s   ·   Jugadores: %d/%u   ·   Puerto LAN: %u",
                              agentName, occupied, unsigned(view.lobby.rules.maxPlayers), unsigned(view.gamePort));
            } else if (screen == OverlayScreen::ServerBrowser) {
                std::snprintf(footerBuf, sizeof(footerBuf), "Agente: %s   ·   Salas LAN detectadas: %u",
                              agentName, static_cast<unsigned>(view.games.size()));
            } else {
                std::snprintf(footerBuf, sizeof(footerBuf), "Agente: %s", agentName);
            }

            ImFont* bFont = assets.barFont ? assets.barFont : (assets.button ? assets.button : ImGui::GetFont());
            const float topFontSz = std::clamp((isVault ? 30.0f : 38.0f) * scale, 16.0f, 54.0f);
            const float botFontSz = std::clamp((isVault ? 28.0f : 37.0f) * scale, 16.0f, 52.0f);
            const auto hts = bFont->CalcTextSizeA(topFontSz, FLT_MAX, 0.0f, topHint);
            const auto fts = bFont->CalcTextSizeA(botFontSz, FLT_MAX, 0.0f, footerBuf);
            const float topBarY = frameMin.y + frameH * (isVault ? 0.036f : 0.053f) - hts.y * 0.5f;
            const float botBarY = frameMin.y + frameH * (isVault ? 0.962f : 0.969f) - fts.y * 0.5f;
            drawShadowText(draw, bFont, topFontSz, {frameMin.x + (frameW - hts.x) * 0.5f, topBarY},
                           kNativeWhite, topHint, std::max(1.5f, 2.0f * scale));
            drawShadowText(draw, bFont, botFontSz, {frameMin.x + (frameW - fts.x) * 0.5f, botBarY},
                           IM_COL32(236, 240, 236, 255), footerBuf, std::max(1.5f, 2.0f * scale));

            // Pixel-accurate green terminal interior coordinates measured from DarkEX.kpf PNGs.
            const float x0Ratio = isVault ? 0.044f : 0.070f;
            const float x1Ratio = isVault ? 0.945f : 0.912f;
            const float y0Ratio = isVault ? 0.078f : 0.108f;
            const float y1Ratio = isVault ? 0.918f : 0.886f;
            const ImVec2 innerMin{frameMin.x + frameW * x0Ratio, frameMin.y + frameH * y0Ratio};
            const ImVec2 innerMax{frameMin.x + frameW * x1Ratio, frameMin.y + frameH * y1Ratio};
            const ImVec2 innerSz{innerMax.x - innerMin.x, innerMax.y - innerMin.y};
            const float pad = isHub ? 0.0f : 18.0f * scale;

            ImGui::SetCursorScreenPos({innerMin.x + pad, innerMin.y + pad});
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            if (ImGui::BeginChild("##datapad_screen", {innerSz.x - 2 * pad, innerSz.y - 2 * pad},
                                  ImGuiChildFlags_None,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                  ImGuiWindowFlags_NavFlattened)) {
                if (screen == OverlayScreen::MultiplayerHub) hub(view, local, assets, scale);
                else if (screen == OverlayScreen::ServerBrowser) browser(view, assets, false);
                else lobby(view, assets);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();

            // Render KEX Menu_Transition sinusoidal scanline distortion over the inner green terminal!
            if (transFrac >= 0.0f) {
                drawTransitionDistortion(*ImGui::GetForegroundDrawList(), tb, p, size, innerMin, innerMax, transFrac);
            }

            drawBottomLegend(draw, p, size, scale, assets, true, true);

            // Keyboard Esc navigation when no text field or modal popup is active.
            if (!ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
                ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                if (screen == OverlayScreen::MultiplayerHub) setScreen(OverlayScreen::None);
                else if (screen == OverlayScreen::ServerBrowser) {
                    if (view.mode == net::SessionMode::joining) session_.stop();
                    setScreen(OverlayScreen::MultiplayerHub);
                } else if (screen == OverlayScreen::Lobby && view.lobby.inMatch && view.matchJoined) {
                    setScreen(OverlayScreen::None);
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
    }

    static void chatLine(const net::SessionChatLine& line) {
        ImGui::TextColored(color(line.color), "%s:", line.name.c_str());
        ImGui::SameLine(0, 6);
        ImGui::TextWrapped("%s", line.text.c_str());
    }

    static void chatLineOverlay(const net::SessionChatLine& line, float maxWidth) {
        auto& draw = *ImGui::GetWindowDrawList();
        auto* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        const auto pos = ImGui::GetCursorScreenPos();
        const std::string prefix = line.name + ": ";
        const auto prefixSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, prefix.c_str());
        const float wrapW = std::max(80.0f, maxWidth - prefixSz.x);
        const auto textSz = font->CalcTextSizeA(fontSize, FLT_MAX, wrapW, line.text.c_str());
        const float lineH = std::max(prefixSz.y, textSz.y);

        const ImU32 nameCol = ImGui::ColorConvertFloat4ToU32(color(line.color));
        draw.AddText(font, fontSize, {pos.x + 1.5f, pos.y + 1.5f}, IM_COL32(0, 0, 0, 235), prefix.c_str());
        draw.AddText(font, fontSize, pos, nameCol, prefix.c_str());
        const ImVec2 msgPos{pos.x + prefixSz.x, pos.y};
        draw.AddText(font, fontSize, {msgPos.x + 1.5f, msgPos.y + 1.5f}, IM_COL32(0, 0, 0, 235),
                     line.text.c_str(), nullptr, wrapW);
        draw.AddText(font, fontSize, msgPos, IM_COL32(242, 248, 242, 255),
                     line.text.c_str(), nullptr, wrapW);
        ImGui::Dummy({std::min(maxWidth, prefixSz.x + textSz.x), lineH + 2.0f});
    }

    void missionCompleteBanner(const net::SessionView& view, const GameAssets& assets) {
        const auto* vp = ImGui::GetMainViewport();
        const float scale = std::clamp(vp->Size.y / 1080.0f, 0.65f, 1.5f);
        const float bannerW = std::min(vp->Size.x * 0.62f, 560.0f * scale);
        ImGui::SetNextWindowPos({vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + 26.0f * scale},
                                ImGuiCond_Always, {0.5f, 0.0f});
        ImGui::SetNextWindowSize({bannerW, 0.0f}, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {18.0f * scale, 12.0f * scale});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.0f * scale, 5.0f * scale});
        ImGui::PushStyleColor(ImGuiCol_WindowBg, {0.000f, 0.115f, 0.000f, 0.90f});
        ImGui::PushStyleColor(ImGuiCol_Border, {0.10f, 0.68f, 0.14f, 0.95f});
        const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##mission_complete_vote", nullptr, flags)) {
            int total = 0, readyCount = 0;
            for (const auto& s : view.lobby.slots) {
                if (!s.occupied) continue;
                ++total;
                if (s.lobbyReady) ++readyCount;
            }
            const bool ownReady = view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].lobbyReady;
            const bool hasNextCampaign = !view.lobby.map.custom() &&
                static_cast<std::size_t>(view.lobby.levelIndex) + 1 < net::kCampaignLevelCount;
            const std::string destText = hasNextCampaign
                ? std::string("Siguiente misión: ") + kMissions[view.lobby.levelIndex + 1]
                : (!view.lobby.map.custom() && view.lobby.levelIndex == net::kCampaignLevelCount - 1
                       ? std::string("¡Campaña completada! Volver a la sala")
                       : std::string("Misión finalizada · Volver a la sala"));

            auto& draw = *ImGui::GetWindowDrawList();
            ImFont* hFont = assets.heading ? assets.heading : ImGui::GetFont();
            const float hSize = std::clamp(26.0f * scale, 18.0f, 34.0f);
            const char* title = "MISIÓN COMPLETADA";
            const auto tts = hFont->CalcTextSizeA(hSize, FLT_MAX, 0.0f, title);
            const float iconSz = std::clamp(22.0f * scale, 16.0f, 28.0f);
            const float rowW = tts.x + iconSz + 10.0f * scale;
            const float availW = ImGui::GetContentRegionAvail().x;
            const auto headerPos = ImGui::GetCursorScreenPos();
            const float startX = headerPos.x + std::max(0.0f, (availW - rowW) * 0.5f);
            if (const auto* crest = rebelIcon(assets, true)) {
                draw.AddImage(textureId(*crest), {startX, headerPos.y + (tts.y - iconSz) * 0.5f},
                              {startX + iconSz, headerPos.y + (tts.y + iconSz) * 0.5f});
            }
            drawShadowText(draw, hFont, hSize, {startX + iconSz + 10.0f * scale, headerPos.y},
                           IM_COL32(255, 214, 72, 255), title, 2.0f);
            ImGui::Dummy({availW, tts.y});

            const auto dts = ImGui::CalcTextSize(destText.c_str());
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (availW - dts.x) * 0.5f));
            ImGui::TextColored(kCyan, "%s", destText.c_str());

            const auto lineP = ImGui::GetCursorScreenPos();
            draw.AddLine(lineP, {lineP.x + availW, lineP.y}, kNativeGreenBar, 1.5f);
            ImGui::Dummy({0.0f, 3.0f * scale});

            // Per-player ready pills + summary count.
            char countBuf[48];
            std::snprintf(countBuf, sizeof(countBuf), "Jugadores listos: %d / %d", readyCount, total);
            const auto cts = ImGui::CalcTextSize(countBuf);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (availW - cts.x) * 0.5f));
            ImGui::TextColored(readyCount * 2 >= std::max(1, total) ? kGreen : ImVec4{0.92f, 0.96f, 0.92f, 1.0f},
                               "%s", countBuf);

            // Show compact inline list of players with ready indicators.
            bool firstChip = true;
            for (const auto& s : view.lobby.slots) {
                if (!s.occupied) continue;
                if (!firstChip) ImGui::SameLine(0.0f, 12.0f * scale);
                firstChip = false;
                const auto p = ImGui::GetCursorScreenPos();
                const auto col = color(s.identity.color);
                draw.AddCircleFilled({p.x + 5.0f, p.y + ImGui::GetTextLineHeight() * 0.5f}, 4.0f,
                                     ImGui::ColorConvertFloat4ToU32(col));
                ImGui::Dummy({12.0f, 0.0f});
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextColored(s.lobbyReady ? kGreen : ImVec4{0.62f, 0.68f, 0.62f, 1.0f},
                                   "%s%s", s.identity.name.c_str(), s.lobbyReady ? " [OK]" : "");
            }

            if (view.lobby.advanceCountdownSec > 0) {
                const float frac = std::clamp(static_cast<float>(view.lobby.advanceCountdownSec) / 30.0f, 0.0f, 1.0f);
                char timerBuf[64];
                std::snprintf(timerBuf, sizeof(timerBuf), "%s en %u s",
                              hasNextCampaign ? "Siguiente nivel" : "Volviendo a la sala",
                              unsigned(view.lobby.advanceCountdownSec));
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, {0.00f, 0.58f, 0.08f, 1.0f});
                ImGui::ProgressBar(frac, {-1.0f, 22.0f * scale}, timerBuf);
                ImGui::PopStyleColor();
            }

            const char* prompt = ownReady
                ? "LISTO · Pulsa [Enter] para cancelar"
                : "Pulsa [Enter] cuando estés listo para continuar";
            const auto pts = ImGui::CalcTextSize(prompt);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (availW - pts.x) * 0.5f));
            ImGui::TextColored(ownReady ? kGreen : kAmber, "%s", prompt);
        }
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
    }

    void cornerChat(const net::SessionView& view) {
        const auto now = net::monotonicMilliseconds();
        const bool typing = chatOpen_.load();
        const auto age = view.chat.empty() ? std::uint64_t{10000} : now - std::min(now, view.chat.back().receivedAt);
        const float fade = typing ? 1.0f : 1.0f - std::clamp((float(age) - 8500.0f) / 1500.0f, 0.0f, 1.0f);
        if (fade <= 0) return;
        const auto* viewport = ImGui::GetMainViewport();
        const float scale = std::clamp(viewport->Size.y / 1080.0f, 0.65f, 1.5f);
        // Keep chat well above the bottom-left health/shield HUD dial.
        const float bottomOffset = std::clamp(272.0f * scale, 185.0f, 340.0f);
        const float chatWidth = std::min(580.0f, viewport->WorkSize.x * 0.56f);
        ImGui::SetNextWindowPos({viewport->WorkPos.x + 22.0f * scale,
                                 viewport->WorkPos.y + viewport->WorkSize.y - bottomOffset},
                               ImGuiCond_Always, {0, 1});
        ImGui::SetNextWindowSize({chatWidth, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fade);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, typing ? ImVec2{12, 10} : ImVec2{6, 4});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, typing ? 1.0f : 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg,
            typing ? ImVec4{0.000f, 0.122f, 0.000f, 0.84f} : ImVec4{0, 0, 0, 0});
        const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize | (typing ? ImGuiWindowFlags_None :
                (ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs |
                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav));
        if (ImGui::Begin("##chat en partida", nullptr, flags)) {
            const auto skip = view.chat.size() > 6 ? view.chat.size() - 6 : 0;
            const float availW = ImGui::GetContentRegionAvail().x;
            for (std::size_t i = skip; i < view.chat.size(); ++i) {
                if (typing) chatLine(view.chat[i]);
                else chatLineOverlay(view.chat[i], availW);
            }
            if (typing) {
                if (!wasChatOpen_) {
                    ImGui::SetWindowFocus();
                    ImGui::SetKeyboardFocusHere();
                }
                ImGui::Dummy({0, 4});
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
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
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
        const auto* vp = ImGui::GetMainViewport();
        const float sc = std::clamp(vp->Size.y / 1080.0f, 0.65f, 1.35f);
        const ImVec2 winSz{std::min(vp->Size.x * 0.84f, 1020.0f * sc), std::min(vp->Size.y * 0.80f, 670.0f * sc)};
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::SetNextWindowSize(winSz, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, {0, 0, 0, 0});
        bool closeRequested = false;
        if (ImGui::Begin("##MultijugadorMenuRapido", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar)) {
            const auto pos = ImGui::GetWindowPos();
            const auto sz = ImGui::GetWindowSize();
            auto& draw = *ImGui::GetWindowDrawList();
            const GameTexture& frame = assets.vaultPanel.view ? assets.vaultPanel : assets.panel;
            const bool isVault = assets.vaultPanel.view != nullptr;
            if (frame.view) {
                draw.AddImage(textureId(frame), pos, {pos.x + sz.x, pos.y + sz.y});
            } else {
                draw.AddRectFilled(pos, {pos.x + sz.x, pos.y + sz.y}, kNativeGreenBg);
                draw.AddRect(pos, {pos.x + sz.x, pos.y + sz.y}, kNativeGreenBorder, 0, 0, 3);
            }

            ImFont* bFont = assets.barFont ? assets.barFont : (assets.heading ? assets.heading : ImGui::GetFont());
            const float hdrSz = std::clamp(bFont->FontSize * 0.86f * sc, 16.0f, 24.0f);
            const char* hdrText = "Multijugador · Menú rápido";
            const auto hts = bFont->CalcTextSizeA(hdrSz, FLT_MAX, 0.0f, hdrText);
            drawShadowText(draw, bFont, hdrSz,
                           {pos.x + (sz.x - hts.x) * 0.5f, pos.y + sz.y * (isVault ? 0.036f : 0.061f) - hts.y * 0.5f},
                           kNativeWhite, hdrText, 1.5f);

            const char* footText = "Pulsa F9 o Esc para volver a la partida";
            const auto fts = bFont->CalcTextSizeA(hdrSz * 0.85f, FLT_MAX, 0.0f, footText);
            drawShadowText(draw, bFont, hdrSz * 0.85f,
                           {pos.x + (sz.x - fts.x) * 0.5f, pos.y + sz.y * (isVault ? 0.962f : 0.946f) - fts.y * 0.5f},
                           IM_COL32(224, 232, 224, 255), footText, 1.5f);

            const float x0 = isVault ? 0.048f : 0.076f;
            const float x1 = isVault ? 0.940f : 0.908f;
            const float y0 = isVault ? 0.084f : 0.114f;
            const float y1 = isVault ? 0.914f : 0.880f;
            ImGui::SetCursorScreenPos({pos.x + sz.x * x0, pos.y + sz.y * y0});
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {8, 6});
            if (ImGui::BeginChild("##quick_inner", {sz.x * (x1 - x0), sz.y * (y1 - y0)},
                                  ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened)) {
                if (!view.status.empty()) ImGui::TextColored(kCyan, "%s", view.status.c_str());
                const bool host = view.mode == net::SessionMode::hosting;
                if (view.connected()) {
                    if (host && view.lobby.inMatch && nativeActionButton("Volver todos a la sala", assets, {220, 34}, true)) {
                        session_.returnToLobby();
                    }
                    if (host && view.lobby.inMatch) ImGui::SameLine();
                    if (nativeActionButton("Abrir sala", assets, {136, 34}, false)) setScreen(OverlayScreen::Lobby);
                } else if (nativeActionButton("Multijugador LAN", assets, {195, 34}, true)) {
                    setScreen(OverlayScreen::MultiplayerHub);
                }
                ImGui::SameLine();
                if (nativeActionButton("Cerrar", assets, {110, 34}, false)) closeRequested = true;
                ImGui::Spacing();
                if (ImGui::BeginTabBar("coop")) {
                    auto tabFlag = [&](int idx) -> ImGuiTabItemFlags {
                        return requestedTab_ == idx ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
                    };
                    if (ImGui::BeginTabItem("Ajustes", nullptr, tabFlag(0))) { hostTab(view, local); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem("Red LAN", nullptr, tabFlag(1))) { browser(view, assets, true); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem("Jugadores y chat", nullptr, tabFlag(2))) { sessionTab(view, local); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem("Debug / Hooks", nullptr, tabFlag(3))) { debugTab(view, local); ImGui::EndTabItem(); }
                    requestedTab_ = -1;
                    ImGui::EndTabBar();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape)) closeRequested = true;
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        if (closeRequested) setScreen(previousScreen_.exchange(OverlayScreen::None));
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
    MapLibrary& maps_;
    net::MapDownloader downloader_;
    std::uint64_t nextMapScan_{};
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
    TransitionBuffer nativeTransition_;
    ImFont* buttonFont_{};
    std::atomic<OverlayScreen> screen_{OverlayScreen::None}, previousScreen_{OverlayScreen::None};
    OverlayScreen transitionFrom_{OverlayScreen::None}, transitionTo_{OverlayScreen::None};
    std::uint64_t transitionStartMs_{};
    float transitionTestFrac_{-1.0f};
    bool transitionActive_{}, screenJustOpened_{}, preCapturedBackbuffer_{};
    std::atomic_bool transitionCaptureFromBackbuffer_{}, transitionPromoteLast_{};
    std::atomic_bool rendering_{}, captureMouse_{}, nativePresentSeen_{}, f11Capture_{}, customCursorReady_{};
    std::atomic_bool chatOpen_{}, chatEligible_{}, ignoreChatTriggerChar_{};
    std::atomic_bool missionVoteEligible_{}, missionVoteTogglePending_{};
    std::atomic_bool openMultiplayerRequested_{}, nativeMultiplayerAvailable_{};
    int hubSelected_{0};
    int hoveredRosterSlot_{-1}, selectedRosterSlot_{-1}, inspectSlot_{-1}, openPlayerPopupSlot_{-1};
    bool openPlayerPopupNow_{}, focusLobbyChat_{};
    ImVec2 playerPopupPos_{};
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
    int requestedTab_{-1};
    std::uint32_t selectedEpoch_{};
    std::uint8_t selectedLevel_{};
    net::MapRef selectedCustom_;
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
                 MapLibrary& maps, std::filesystem::path configPath)
    : impl_(std::make_unique<Impl>(session, manager, engine, maps, std::move(configPath))) {}

Overlay::~Overlay() = default;
bool Overlay::install() { return impl_->install(); }
void Overlay::openMultiplayer() { impl_->openMultiplayer(); }
void Overlay::setNativeMultiplayerAvailable(bool available) { impl_->setNativeMultiplayerAvailable(available); }
void Overlay::shutdown() { impl_->shutdown(); }
} // namespace df::ui
