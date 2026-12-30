#include "ui/overlay.h"
#include "ui/game_assets.h"

#include "common/character_library.h"
#include "common/config.h"
#include "common/logger.h"
#include "common/localization.h"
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
#include <optional>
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
using SdlGetControllerAxis = std::int16_t (*)(void*, int);
// SDL_CONTROLLER* events, buttons and axes.
constexpr std::uint32_t kPadAxis = 0x650u, kPadDown = 0x651u, kPadUp = 0x652u;
constexpr int kPadA = 0, kPadB = 1, kPadLeftStick = 7, kPadRightStick = 8, kPadLeftShoulder = 9,
    kPadRightShoulder = 10, kPadDpadUp = 11, kPadDpadDown = 12, kPadDpadLeft = 13, kPadDpadRight = 14;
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
constexpr ImU32 kNativeLegendBg = IM_COL32(0, 0, 0, 160);
constexpr float kNativeLegendRatio = 40.0f / 444.444458f;        // exact bar height ratio in 1402343c0
constexpr double kMenuTransitionSec = 0.250;                     // exact menu_transitionTime = 250ms
constexpr std::array kCharacterLabels{
    Text::Commando, Text::Stormtrooper, Text::ImperialOfficer, Text::Bossk
};
constexpr std::array kMissionLabels{
    Text::SecretBase, Text::Talay, Text::Anoat, Text::ResearchFacility,
    Text::Gromas, Text::DetentionCenter, Text::RamseesHed, Text::RoboticsFacility,
    Text::NarShaddaa, Text::JabbasShip, Text::ImperialCity, Text::FuelStation,
    Text::Executor, Text::ArcHammer, Text::Avenger
};
static_assert(kMissionLabels.size() == net::kLevelNames.size());
static_assert(kCharacterLabels.size() == net::kSprites.size());
constexpr std::array kDifficultyLabels{Text::Easy, Text::Medium, Text::Hard};

template<std::size_t N>
std::array<const char*, N> translatedLabels(const std::array<Text, N>& labels) {
    std::array<const char*, N> translated{};
    const auto language = gameLanguage();
    std::transform(labels.begin(), labels.end(), translated.begin(),
                   [language](Text label) { return text(label, language); });
    return translated;
}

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
// The common head of SDL_ControllerButtonEvent and SDL_ControllerAxisEvent.
struct SdlPadEvent {
    std::uint32_t type{}, timestamp{};
    std::int32_t which{};
    std::uint8_t control{}, state{}, padding1{}, padding2{};
    std::int16_t value{}, padding3{};
};
static_assert(sizeof(SdlPadEvent) == 20 && offsetof(SdlPadEvent, value) == 16);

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
         MapLibrary& maps, CharacterLibrary& characters, std::filesystem::path configPath)
        : maps_(maps), characters_(characters), downloader_(maps), session_(session), manager_(manager), engine_(engine),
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
        // Runtime refreshes the library after constructing the overlay.
        characterList_ = characters_.list();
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
    // QA "fps" command: frames presented and the longest gap since the previous call.
    static inline std::atomic<std::uint64_t> presentCount_{};
    static inline std::atomic<std::int64_t> lastPresentUs_{}, worstGapUs_{}, lastReturnUs_{}, workUs_{};
    std::uint64_t fpsMarkCount_{};
    std::chrono::steady_clock::time_point fpsMarkTime_{};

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
        hookSdl("SDL_GameControllerGetAxis", reinterpret_cast<void*>(&onSdlGetControllerAxis), realSdlGetAxis_);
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
        if (self->padReplay_) {
            std::memcpy(event, &*self->padReplay_, sizeof(SdlEvent));
            self->padReplay_.reset();
            return 1;
        }
        // The same for controller buttons the game saw go down.
        if (self->menuVisible()) {
            for (std::size_t button = 0; button < self->padHeld_.size(); ++button) {
                auto& held = self->padHeld_[button];
                if (!held.key.type) continue;
                SdlPadEvent up;
                std::memcpy(&up, static_cast<const void*>(&held), sizeof(up));
                up.type = kPadUp;
                up.state = 0;
                std::memcpy(event, &held, sizeof(held));
                std::memcpy(event, &up, sizeof(up));
                held = {};
                self->padEaten_ |= 1u << button;
                return 1;
            }
        }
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
            if (type >= kPadAxis && type <= kPadUp) {
                if (self->takePadEvent(event, type)) continue;
                return 1;
            }
            // Plugging and unplugging always reaches the game, which owns the controllers.
            if (type == 0x605u || type == 0x606u || (type >= 0x653u && type <= 0x655u)) return 1;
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

    // Controller input, on the SDL main thread. True when the game must not see the event.
    bool takePadEvent(void* event, std::uint32_t type) {
        SdlPadEvent pad;
        std::memcpy(&pad, event, sizeof(pad));
        const bool visible = menuVisible();
        if (type == kPadAxis) {
            if (visible) pad_.push(pad);
            return visible;
        }
        if (pad.control >= padHeld_.size()) return visible;
        const std::uint32_t bit = 1u << pad.control;
        constexpr std::uint32_t leftStick = 1u << kPadLeftStick;
        constexpr std::uint32_t sticks = leftStick | (1u << kPadRightStick);
        if (type == kPadUp) {
            padDown_ &= ~bit;
            if (pad.control == kPadLeftStick && padPendingStick_) {
                // A lone left stick click: the game gets the press now and the release on its next poll.
                SdlEvent release{};
                std::memcpy(&release, event, sizeof(release));
                padReplay_ = release;
                std::memcpy(event, &*padPendingStick_, sizeof(SdlEvent));
                padPendingStick_.reset();
                return false;
            }
            if (!(padEaten_ & bit)) {
                padHeld_[pad.control] = {};
                return false;
            }
            padEaten_ &= ~bit;
            pad_.push(pad);
            return true;
        }
        padDown_ |= bit;
        padActive_.store(true, std::memory_order_release);
        // Both sticks clicked together open and close the quick menu (F9 on a keyboard).
        if ((bit & sticks) && (padDown_ & sticks) == sticks) {
            if (padPendingStick_) padEaten_ |= leftStick;
            padPendingStick_.reset();
            padEaten_ |= bit;
            toggleQuickMenu();
            return true;
        }
        if (visible) {
            padEaten_ |= bit;
            pad_.push(pad);
            return true;
        }
        if (pad.control == kPadA && padVoteEligible_.load(std::memory_order_acquire)) {
            padEaten_ |= bit;
            missionVoteTogglePending_.store(true, std::memory_order_release);
            return true;
        }
        SdlEvent copy{};
        std::memcpy(&copy, event, sizeof(copy));
        // The left stick click toggles auto-run, so it waits to see whether it is half of the combination.
        if (pad.control == kPadLeftStick) {
            padPendingStick_ = copy;
            return true;
        }
        padHeld_[pad.control] = copy;
        return false;
    }

    // The game reads the sticks and triggers by polling: keep them still while a menu is up.
    static std::int16_t onSdlGetControllerAxis(void* controller, int axis) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && self->menuVisible()) return 0;
        return realSdlGetAxis_(controller, axis);
    }

    // Hands the controller to ImGui's own gamepad navigation. Runs before ImGui::NewFrame.
    void feedGamepad() {
        auto& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        const auto apply = [&] {
            const auto held = [&](int button) { return (padButtons_ & (1u << button)) != 0; };
            // The left stick steps like the d-pad; it lets go a little lower than it engages.
            const auto tilted = [&](int axis, int sign, std::size_t direction) {
                const bool on = padAxis_[axis] * sign > (padStick_[direction] ? 12000 : 18000);
                if (on) padActive_.store(true, std::memory_order_release);
                return padStick_[direction] = on;
            };
            const bool left = tilted(0, -1, 0), right = tilted(0, 1, 1), up = tilted(1, -1, 2), down = tilted(1, 1, 3);
            io.AddKeyEvent(ImGuiKey_GamepadFaceDown, held(kPadA));
            io.AddKeyEvent(ImGuiKey_GamepadFaceRight, held(kPadB));
            io.AddKeyEvent(ImGuiKey_GamepadL1, held(kPadLeftShoulder));
            io.AddKeyEvent(ImGuiKey_GamepadR1, held(kPadRightShoulder));
            io.AddKeyEvent(ImGuiKey_GamepadDpadUp, held(kPadDpadUp) || up);
            io.AddKeyEvent(ImGuiKey_GamepadDpadDown, held(kPadDpadDown) || down);
            io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, held(kPadDpadLeft) || left);
            io.AddKeyEvent(ImGuiKey_GamepadDpadRight, held(kPadDpadRight) || right);
            // The right stick scrolls (ImGui scrolls with what it calls the left one).
            const auto scroll = [&](ImGuiKey key, float value) {
                const float amount = std::clamp((value - 0.25f) / 0.75f, 0.0f, 1.0f);
                io.AddKeyAnalogEvent(key, amount > 0.0f, amount);
            };
            scroll(ImGuiKey_GamepadLStickLeft, -padAxis_[2] / 32767.0f);
            scroll(ImGuiKey_GamepadLStickRight, padAxis_[2] / 32767.0f);
            scroll(ImGuiKey_GamepadLStickUp, -padAxis_[3] / 32767.0f);
            scroll(ImGuiKey_GamepadLStickDown, padAxis_[3] / 32767.0f);
        };
        // One event at a time, so that a tap shorter than a frame still counts.
        for (const auto& pad : pad_.drain()) {
            if (pad.type == kPadAxis) {
                if (pad.control < padAxis_.size()) padAxis_[pad.control] = pad.value;
            } else if (pad.type == kPadDown) {
                padButtons_ |= 1u << pad.control;
            } else {
                padButtons_ &= ~(1u << pad.control);
            }
            apply();
        }
        if (!menuVisible()) {
            padButtons_ = 0;
            padAxis_ = {};
            apply();
        }
    }

    // Esc, or B on a controller, leaving a whole screen: not while it is still closing a popup or a text field.
    bool backPressed() const {
        return !backBlocked_ && (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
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
        const auto callUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto result = realPresent_(chain, sync, flags);
        if (!inCompanionPresent_ && !(flags & DXGI_PRESENT_TEST)) {
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            // the frame's own work: from the previous Present's return to this call
            if (const auto back = lastReturnUs_.exchange(now); back) workUs_.fetch_add(callUs - back);
            const auto last = lastPresentUs_.exchange(now);
            if (last && now - last > worstGapUs_.load()) worstGapUs_.store(now - last);
            presentCount_.fetch_add(1);
        }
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
                if (choice == "hub") openMultiplayer();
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
            } else if (verb == "map" || verb == "playlist") {
                // "map NAME[:level]" selects; "playlist A:0 campaign:3 ..." sets the list.
                maps_.refresh();
                std::vector<net::Mission> picked;
                std::string token;
                while (ss >> token) {
                    const auto colon = token.find(':');
                    const auto name = token.substr(0, colon);
                    const int level = colon == std::string::npos ? -1 : std::atoi(token.c_str() + colon + 1);
                    if (name == "campaign") picked.push_back({static_cast<std::uint8_t>(std::max(0, level)), {}});
                    for (const auto& entry : maps_.list()) {
                        if (entry.ref.name != name) continue;
                        picked.push_back({static_cast<std::uint8_t>(level < 0 ? std::countr_zero(entry.ref.levels) : level),
                                          entry.ref});
                    }
                }
                const auto view = session_.view();
                if (verb == "playlist") {
                    setPlaylist(view, picked);
                } else if (!picked.empty()) {
                    session_.updateLobbyConfig(view.lobby.rules, picked[0].level, view.lobby.difficulty, picked[0].map);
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
            } else if (verb == "charlist") {
                openCharacterList_ = true;
            } else if (verb == "download") {
                const auto view = session_.view();
                if (const auto missing = missingMap(view.lobby)) downloader_.start(view.server, *missing);
            } else if (verb == "ready") {
                session_.setLobbyReady(true);
            } else if (verb == "startmatch") {
                session_.startMatch(true);
            } else if (verb == "retlobby") {
                session_.returnToLobby();
            } else if (verb == "openmain") {
                const_cast<game::IEngineBridge&>(engine_).openMainMenu();
            } else if (verb == "abortmission") {
                const_cast<game::IEngineBridge&>(engine_).returnToMainMenu();
            } else if (verb == "automap") {
                int open = 1;
                std::int32_t zoom = 0;
                ss >> open >> zoom;
                const_cast<game::IEngineBridge&>(engine_).setAutomapForTest(open != 0, zoom);
            } else if (verb == "settings") {
                int open = 1;
                ss >> open;
                openSettingsPopup_ = (open != 0);
            } else if (verb == "listpopup") {
                openListPopup_ = true;
            } else if (verb == "complete") {
                const_cast<game::IEngineBridge&>(engine_).completeMissionForTest();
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
            } else if (verb == "vpad") {
                // "vpad attach", "vpad button N 0|1", "vpad axis N VALUE". Needs SDL 2.0.14.
                auto* sdl = GetModuleHandleW(L"SDL2.dll");
                if (!sdl) continue;
                const auto proc = [sdl](const char* name) { return reinterpret_cast<void*>(GetProcAddress(sdl, name)); };
                std::string action;
                ss >> action;
                if (action == "attach" && !virtualPad_) {
                    const auto attach = reinterpret_cast<int (*)(int, int, int, int)>(proc("SDL_JoystickAttachVirtual"));
                    // Opened as a game controller too, so that SDL reports its buttons as controller events.
                    const auto openPad = reinterpret_cast<void* (*)(int)>(proc("SDL_GameControllerOpen"));
                    const auto open = reinterpret_cast<void* (*)(int)>(proc("SDL_JoystickOpen"));
                    if (attach && openPad && open) {
                        const int device = attach(1 /* game controller */, 6, 21, 0);
                        const bool opened = device >= 0 && openPad(device);
                        if (opened) virtualPad_ = open(device);
                        Logger::instance().write(LogLevel::info, "QA vpad device " + std::to_string(device) +
                                                 (opened ? " open" : " not a controller"));
                    }
                } else if (virtualPad_ && (action == "button" || action == "axis")) {
                    int index{}, value{};
                    ss >> index >> value;
                    if (action == "button") {
                        if (const auto set = reinterpret_cast<int (*)(void*, int, std::uint8_t)>(proc("SDL_JoystickSetVirtualButton"))) {
                            set(virtualPad_, index, static_cast<std::uint8_t>(value));
                        }
                    } else if (const auto set = reinterpret_cast<int (*)(void*, int, std::int16_t)>(proc("SDL_JoystickSetVirtualAxis"))) {
                        set(virtualPad_, index, static_cast<std::int16_t>(value));
                    }
                }
            } else if (verb == "yaw") {
                double degrees{};
                if (ss >> degrees) const_cast<game::IEngineBridge&>(engine_).setYawForTest(degrees);
            } else if (verb == "pitch") {
                int degrees{};
                if (ss >> degrees) const_cast<game::IEngineBridge&>(engine_).setPitchForTest(degrees);
            } else if (verb == "god") {
                int on = 1;
                ss >> on;
                const_cast<game::IEngineBridge&>(engine_).setGodForTest(on != 0);
            } else if (verb == "kill") {
                const_cast<game::IEngineBridge&>(engine_).applyPlayerCombat(
                    net::PlayerCombatEvent{0, net::kNoPlayer, 1000, false, {}, -1});
            } else if (verb == "walk") {
                int forward{}, jump{}, run{};
                ss >> forward >> jump >> run;
                const_cast<game::IEngineBridge&>(engine_).setWalkForTest(forward != 0, jump != 0, run != 0);
            } else if (verb == "fps") {
                const auto now = std::chrono::steady_clock::now();
                const auto count = presentCount_.load();
                const double ms = std::chrono::duration<double, std::milli>(now - fpsMarkTime_).count();
                if (fpsMarkCount_ && ms > 0) {
                    Logger::instance().write(LogLevel::info, "QA fps " + std::to_string((count - fpsMarkCount_) * 1000.0 / ms) +
                        " frames " + std::to_string(count - fpsMarkCount_) + " worst_ms " +
                        std::to_string(worstGapUs_.load() / 1000.0) + " work_ms " +
                        std::to_string(workUs_.load() / 1000.0 / std::max<std::uint64_t>(1, count - fpsMarkCount_)));
                }
                fpsMarkCount_ = count ? count : 1;
                fpsMarkTime_ = now;
                worstGapUs_.store(0);
                workUs_.store(0);
            } else if (verb == "position") {
                const auto p = manager_.local().player;
                Logger::instance().write(LogLevel::info, "QA position " + std::to_string(p.sectorId) + " " +
                    std::to_string(p.pos.x / 65536.0) + " " + std::to_string(p.pos.y / 65536.0) + " " +
                    std::to_string(p.pos.z / 65536.0) + " yaw " + std::to_string(p.yaw));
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

    // The main menu's datapad (gfx/menu/main_window.png), positioned as the game draws it at 1080p.
    // Other sizes only stretch its plain middle, so the bars, screws and light strips never change.
    struct PanelFrame {
        static constexpr float kTexW = 557.0f, kTexH = 304.0f, kUnitX = 2.229f, kUnitY = 2.642f;
        ImVec2 min, max, unit; // unit: screen pixels per texel

        [[nodiscard]] ImVec2 innerMin() const { return {min.x + 37.0f * unit.x, min.y + 31.0f * unit.y}; }
        [[nodiscard]] ImVec2 innerMax() const { return {max.x - 46.0f * unit.x, max.y - 32.0f * unit.y}; }
        [[nodiscard]] float headerBaseline() const { return min.y + 23.65f * unit.y; }
        [[nodiscard]] float footerBaseline() const { return max.y - 9.75f * unit.y; }
        [[nodiscard]] float textScale() const { return unit.y / kUnitY; }
    };

    static PanelFrame screenPanel(const ImGuiViewport& vp, bool hub) {
        const float scale = vp.Size.y / 1080.0f;
        const float width = std::min(vp.Size.x * (hub ? 0.88f : 0.92f), (hub ? PanelFrame::kTexW * PanelFrame::kUnitX : 1656.0f) * scale);
        const float x = vp.Pos.x + (vp.Size.x - width) * 0.5f, y = vp.Pos.y + 176.0f * scale;
        const float unitX = hub ? width / PanelFrame::kTexW : PanelFrame::kUnitX * scale;
        return {{x, y}, {x + width, y + PanelFrame::kTexH * PanelFrame::kUnitY * scale}, {unitX, PanelFrame::kUnitY * scale}};
    }

    // Popups use the same datapad at a smaller scale.
    static PanelFrame popupPanel(ImVec2 pos, ImVec2 size, float scale) {
        constexpr float kSize = 0.62f;
        return {pos, {pos.x + size.x, pos.y + size.y}, {PanelFrame::kUnitX * kSize * scale, PanelFrame::kUnitY * kSize * scale}};
    }

    static void drawPanelFrame(ImDrawList& draw, const GameAssets& assets, const PanelFrame& frame) {
        if (!assets.panel.view) {
            draw.AddRectFilled(frame.min, frame.max, kNativeGreenBg);
            draw.AddRect(frame.min, frame.max, IM_COL32(82, 92, 108, 255), 0, 0, 6.0f);
            return;
        }
        assets.beginPixelArt(draw);
        // Texel columns 80-500 and rows 140-275 hold nothing but straight lines and soft gradients.
        const std::array<float, 4> u{0.0f, 80.0f, 500.0f, PanelFrame::kTexW}, v{0.0f, 140.0f, 275.0f, PanelFrame::kTexH};
        const std::array<float, 4> x{frame.min.x, frame.min.x + u[1] * frame.unit.x,
                                     frame.max.x - (u[3] - u[2]) * frame.unit.x, frame.max.x};
        const std::array<float, 4> y{frame.min.y, frame.min.y + v[1] * frame.unit.y,
                                     frame.max.y - (v[3] - v[2]) * frame.unit.y, frame.max.y};
        for (int row = 0; row < 3; ++row) {
            for (int column = 0; column < 3; ++column) {
                draw.AddImage(textureId(assets.panel), {x[column], y[row]}, {x[column + 1], y[row + 1]},
                              {u[column] / u[3], v[row] / v[3]}, {u[column + 1] / u[3], v[row + 1] / v[3]});
            }
        }
        // The idle scrollbar on the right edge of the main menu.
        if (assets.arrowUpDisabled.view && assets.arrowDownDisabled.view && assets.railTop.view &&
            assets.railMiddle.view && assets.railBottom.view) {
            const float left = frame.max.x - 30.4f * frame.unit.x, right = left + 22.0f * frame.unit.x;
            const auto piece = [&](const GameTexture& image, float top, float rows, float part = 1.0f) {
                draw.AddImage(textureId(image), {left, top}, {right, top + rows * frame.unit.y}, {0, 0}, {1, part});
            };
            const float down = frame.max.y - 52.0f * frame.unit.y;
            const float railTop = frame.min.y + 69.5f * frame.unit.y;
            const float railBottom = down - 2.8f * frame.unit.y;
            piece(assets.arrowUpDisabled, frame.min.y + 45.0f * frame.unit.y, 22.0f);
            piece(assets.arrowDownDisabled, down, 22.0f);
            const float end = railBottom - 13.0f * frame.unit.y;
            for (float at = railTop + 13.0f * frame.unit.y; at < end; at += 16.0f * frame.unit.y) {
                const float rows = std::min(16.0f, (end - at) / frame.unit.y);
                piece(assets.railMiddle, at, rows, rows / 16.0f);
            }
            piece(assets.railTop, railTop, 13.0f);
            piece(assets.railBottom, railBottom - 13.0f * frame.unit.y, 13.0f);
        }
        assets.endPixelArt(draw);
    }

    // One line of text placed by its baseline, like the game's own menu text.
    static void drawMenuText(ImDrawList& draw, ImFont* font, float size, float x, float baseline, ImU32 col,
                             const char* text, ImVec2 shadow = {0.0f, 0.0f}) {
        if (!text || !*text) return;
        const ImVec2 pos{std::round(x), std::round(baseline - font->Ascent * size / font->FontSize)};
        if (shadow.x > 0.0f) draw.AddText(font, size, {pos.x + std::round(shadow.x), pos.y + std::round(shadow.y)}, kNativeShadow, text);
        draw.AddText(font, size, pos, col, text);
    }

    // Text centred on the metal bars above and below the green screen.
    static void drawPanelBars(ImDrawList& draw, const GameAssets& assets, const PanelFrame& frame,
                              const char* header, const char* footer) {
        ImFont* font = assets.barFont ? assets.barFont : ImGui::GetFont();
        const float natural = (assets.barFont ? font->FontSize : 44.0f) * frame.textScale();
        const float width = frame.max.x - frame.min.x;
        const auto line = [&](const char* label, float baseline, float room) {
            const float full = font->CalcTextSizeA(natural, FLT_MAX, 0.0f, label).x;
            const float fit = std::min(1.0f, room / std::max(1.0f, full));
            drawMenuText(draw, font, natural * fit, frame.min.x + (width - full * fit) * 0.5f, baseline, kNativeWhite, label);
        };
        line(header, frame.headerBaseline(), width - 74.0f * frame.unit.x);
        line(footer, frame.footerBaseline(), width - 140.0f * frame.unit.x); // clear of the corner screws
    }

    void drawClosingTransition(const TransitionBuffer* tb) {
        const float frac = transitionFraction();
        if (frac < 0.0f || transitionTo_ != OverlayScreen::None || transitionFrom_ == OverlayScreen::None) return;
        const auto* vp = ImGui::GetMainViewport();
        const auto panel = screenPanel(*vp, transitionFrom_ == OverlayScreen::MultiplayerHub);
        drawTransitionDistortion(*ImGui::GetForegroundDrawList(), tb, vp->Pos, vp->Size, panel.innerMin(), panel.innerMax(), frac);
    }

    void drawUiFrame(GameAssets& assets, const TransitionBuffer* tb = nullptr) {
        auto view = session_.view();
        const auto local = manager_.local();
        buttonFont_ = assets.button;
        const bool playing = view.connected() && view.matchJoined && view.lobby.inMatch &&
            local.loaded && !local.loading && local.levelIndex == view.level.levelIndex;
        chatEligible_ = playing;
        const auto cutscene = engine_.cutscene();
        const bool voteActive = playing && view.lobby.missionComplete &&
            view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].occupied;
        const bool cutsceneVote = view.connected() && cutscene.id != 0;
        // Enter belongs to the overlay while there is something to vote on.
        missionVoteEligible_.store((voteActive || cutsceneVote) && screen_.load() == OverlayScreen::None &&
                                   !chatOpen_.load() && (cutsceneVote || !local.pauseMenuOpen),
                                   std::memory_order_release);
        // A on a controller votes too. Cutscenes are skipped by the game's own button.
        padVoteEligible_.store(voteActive && !cutsceneVote && screen_.load() == OverlayScreen::None &&
                               !chatOpen_.load() && !local.pauseMenuOpen, std::memory_order_release);
        // Both the native and companion windows feed ImGui keyboard events.
        const auto& io = ImGui::GetIO();
        if (std::abs(io.MouseDelta.x) + std::abs(io.MouseDelta.y) > 1.0f || ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            padActive_.store(false, std::memory_order_release);
        } else if (padActive_.load()) {
            for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_GamepadStart; ++key) {
                if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false)) {
                    padActive_.store(false, std::memory_order_release);
                    break;
                }
            }
        }
        const bool enter = missionVoteTogglePending_.exchange(false, std::memory_order_acq_rel);
        updateCutsceneVote(view, cutscene, enter && cutsceneVote);
        if (enter && !cutsceneVote &&
            voteActive && screen_.load() == OverlayScreen::None && !chatOpen_.load() && !local.pauseMenuOpen) {
            const bool currentlyReady = view.lobby.slots[view.localId].lobbyReady;
            session_.setLobbyReady(!currentlyReady);
        }
        auto screen = screen_.load();
        if (view.epoch != uiEpoch_) {
            uiEpoch_ = view.epoch;
            wasInMatch_ = wasMatchJoined_ = wasConnected_ = lobbyPending_ = false;
            profilePending_ = false;
        }
        if (view.connected() && view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].occupied) {
            if (screen == OverlayScreen::ServerBrowser) screen = OverlayScreen::Lobby;
            if (wasInMatch_ && !view.lobby.inMatch) {
                screen = OverlayScreen::None;
                lobbyPending_ = true;
                endingExpected_ = view.lobby.campaignEnded && wasMatchJoined_;
                forceStart_ = false;
            } else if (view.matchJoined && view.lobby.inMatch && !wasMatchJoined_ && wasConnected_ &&
                       (screen == OverlayScreen::Lobby || screen == OverlayScreen::MultiplayerHub) &&
                       hasMap(view.level.map)) {
                screen = OverlayScreen::None;
            }
            wasConnected_ = true;
            wasInMatch_ = view.lobby.inMatch;
            wasMatchJoined_ = view.matchJoined;
            if (view.lobby.inMatch) lobbyPending_ = false;
            // The lobby waits until the campaign's ending cutscenes are over.
            const bool ending = endingExpected_ && view.lobby.rules.cutscenes && (engine_.endingPlaying() ||
                (local.loaded && local.levelIndex == net::kCampaignLevelCount - 1));
            if (lobbyPending_ && !ending) {
                screen = OverlayScreen::Lobby;
                lobbyPending_ = false;
            }
        } else if (wasConnected_) {
            lobbyPending_ = false;
            if (screen == OverlayScreen::Lobby) screen = OverlayScreen::ServerBrowser;
            wasConnected_ = wasInMatch_ = wasMatchJoined_ = false;
        }
        // A fresh selection in the native menu takes priority over an old lobby
        // notification. Only an explicit team return or campaign ending reopens it.
        const bool fromMainMenu = openMultiplayerRequested_.exchange(false);
        if (fromMainMenu) {
            hubSelected_ = 0;
            lobbyPending_ = false;
            screen = OverlayScreen::MultiplayerHub;
        }
        // Stop on the session owner thread, including when F9 restores a hidden
        // screen. A joined mission can run without UI, a waiting room cannot.
        const bool outsideLobby = screen == OverlayScreen::MultiplayerHub ||
                                  (screen == OverlayScreen::None && !lobbyPending_);
        const bool inMatch = view.lobby.inMatch && view.matchJoined;
        if (outsideLobby && (view.mode == net::SessionMode::joining ||
            (view.connected() && (!inMatch || (fromMainMenu && local.inMainMenu))))) {
            session_.stop();
            view = session_.view();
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
            if (cutsceneVote) cutsceneSkipCounter(view, cutscene.id, assets);
            if (voteActive && !local.pauseMenuOpen) missionCompleteBanner(view, assets);
            if (playing || forceChat_) cornerChat(view);
            if (showMenuFallback_) menuFallback();
        }
        networkNotice(view, local, assets);
        if (screen != OverlayScreen::None && assets.cursor.view && !padActive_.load()) {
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
        backBlocked_ = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) || ImGui::IsAnyItemActive();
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
        if (ImGui::Begin("##multiplayer_entry", nullptr, flags)) {
            if (ImGui::Button(tr(Text::MultiplayerLanUpper), {185, 42})) openMultiplayer();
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

        // The companion window takes the focus from the game's, and SDL then drops controller input.
        using SetHintFn = int (*)(const char*, const char*);
        SetHintFn setHint{};
        if (auto* sdl = GetModuleHandleW(L"SDL2.dll")) {
            setHint = reinterpret_cast<SetHintFn>(reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_SetHint")));
        }
        bool backgroundPad = false;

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

            if (const bool wanted = focus && gameFocused; wanted != backgroundPad && setHint) {
                setHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", wanted ? "1" : "0");
                backgroundPad = wanted;
            }

            if (IsIconic(gameHwnd) || !IsWindowVisible(gameHwnd) || (!gameFocused && !focus)) {
                ShowWindow(overlayHwnd, SW_HIDE);
                // Hidden, but the team's skip vote still has to reach this game.
                updateCutsceneVote(session_.view(), engine_.cutscene(), false);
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
            ImGui::GetIO().MouseDrawCursor = show && !hasJediCursor && !padActive_.load();
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            feedGamepad();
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
        ImGui::GetIO().MouseDrawCursor = visible && !hasJediCursor && !padActive_.load();
        for (const auto& event : messages_.drain()) {
            if (event.window == desc.OutputWindow) {
                ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.wParam, event.lParam);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        feedGamepad();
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
        if (config_.identity.character && !findCharacter(config_.identity.character)) {
            characterList_ = characters_.list();
            if (!findCharacter(config_.identity.character)) config_.identity.character = 0; // the file is gone
        }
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
        ImGui::InputText(tr(Text::Name), name_, sizeof(name_));
        ImGui::InputInt(tr(Text::Port), &hostPort_);
        int maxPlayers = config_.rules.maxPlayers;
        if (ImGui::SliderInt(tr(Text::MaxPlayers), &maxPlayers, 2, static_cast<int>(net::kMaxPlayers))) {
            config_.rules.maxPlayers = static_cast<std::uint8_t>(maxPlayers);
        }
        {
            const auto choices = characterChoices();
            int picked = static_cast<int>(currentCharacter(choices));
            std::vector<const char*> names;
            for (const auto& choice : choices) names.push_back(choice.label.c_str());
            if (ImGui::Combo(tr(Text::Character), &picked, names.data(), static_cast<int>(names.size()))) {
                chooseCharacter(choices[static_cast<std::size_t>(picked)]);
            }
        }
        ImGui::ColorEdit3(tr(Text::CustomColor), &tint_.x, ImGuiColorEditFlags_NoInputs);
        ImGui::SeparatorText(tr(Text::RoomSettings));
        ImGui::Checkbox(tr(Text::FriendlyFire), &config_.rules.friendlyFire);
        ImGui::Checkbox(tr(Text::DoomRespawn), &config_.rules.doomRespawn);
        ImGui::Checkbox(tr(Text::WeaponStay), &config_.rules.weaponStay);
        ImGui::Checkbox(tr(Text::SharedKeys), &config_.rules.sharedKeys);
        int delay = config_.rules.respawnDelaySec;
        if (ImGui::SliderInt(tr(Text::RespawnDelay), &delay, 0, 60, tr(Text::Seconds))) {
            config_.rules.respawnDelaySec = static_cast<std::uint8_t>(delay);
        }
        if (!hosting && ImGui::Button(tr(Text::HostGame))) hostLobby(local);
        ImGui::EndDisabled();
        if (hosting && ImGui::Button(tr(Text::CloseLobby))) session_.disconnect(english(Text::HostClosedLobby));
    }

    void join(net::Endpoint endpoint, std::string address) {
        readProfile();
        config_.lastIp = std::move(address);
        config_.port = endpoint.port;
        connectError_ = Text::None;
        if (session_.join(endpoint, config_.identity)) {
            setScreen(OverlayScreen::ServerBrowser);
            session_.startWorker();
            saved();
        }
    }

    void sessionTab(const net::SessionView& view, const game::LocalPlayerSnapshot& local) {
        const bool host = view.mode == net::SessionMode::hosting;
        if (!view.connected()) {
            ImGui::TextDisabled(tr(Text::LobbyEmptyHelp));
            return;
        }
        ImGui::TextColored(kAmber, "%s", missionTitle(view.level.levelIndex, view.level.map).c_str());
        if (local.loaded && local.missionComplete) {
            ImGui::SameLine();
            ImGui::TextColored(kCyan, tr(Text::ObjectivesComplete));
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
            if (ImGui::SmallButton(tr(Text::ChangeMap))) {
                session_.changeLevel(selectedLevel_, view.level.difficulty, selectedCustom_);
            }
            ImGui::SameLine();
            const bool hasNext = net::nextMission(view.lobby).has_value();
            ImGui::BeginDisabled(!hasNext);
            if (local.loaded && local.missionComplete) {
                ImGui::PushStyleColor(ImGuiCol_Button, {0.55f, 0.36f, 0.08f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.72f, 0.48f, 0.11f, 1.0f});
            }
            if (ImGui::SmallButton(tr(Text::NextMissionButton)) && hasNext) session_.advanceMission();
            if (local.loaded && local.missionComplete) ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton(tr(Text::SyncMission))) {
                session_.changeLevel(view.level.levelIndex, view.level.difficulty, view.level.map);
            }
        } else {
            ImGui::SameLine();
            if (ImGui::SmallButton(tr(Text::LeaveLobby))) session_.disconnect();
        }
        if (ImGui::BeginTable("roster", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto* label : {"ID", tr(Text::Name), tr(Text::Character), tr(Text::HealthShields), "Ping", tr(Text::Status), tr(Text::Loaded), ""}) {
                ImGui::TableSetupColumn(label);
            }
            ImGui::TableHeadersRow();
            for (std::size_t id = 0; id < net::kMaxPlayers; ++id) {
                const auto& slot = view.lobby.slots[id];
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%u", static_cast<unsigned>(id));
                ImGui::TableNextColumn();
                if (!slot.occupied) {
                    ImGui::TextDisabled(tr(Text::OpenSlot));
                    continue;
                }
                ImGui::TextColored(color(slot.identity.color), "%s", slot.identity.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(characterLabel(slot.identity).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%u / %u", unsigned(slot.health), unsigned(slot.shields));
                ImGui::TableNextColumn(); ImGui::Text("%u ms", unsigned(slot.pingMs));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.alive ? tr(Text::Alive) : tr(Text::Dead));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.ready ? tr(Text::Yes) : tr(Text::No));
                ImGui::TableNextColumn();
                if (host && id != 0) {
                    ImGui::PushID(static_cast<int>(id));
                    if (ImGui::SmallButton(tr(Text::Kick))) session_.kick(static_cast<std::uint8_t>(id));
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        if (ImGui::BeginChild("chat", {0, 136}, ImGuiChildFlags_Borders)) {
            const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 3;
            for (const auto& line : view.chat) {
                ImGui::TextColored(color(line.color), "%s", chatName(line).c_str());
                ImGui::SameLine();
                ImGui::TextWrapped("%s", line.text.c_str());
            }
            if (atBottom) ImGui::SetScrollHereY(1);
        }
        ImGui::EndChild();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##session_chat", tr(Text::ChatHint), chat_, sizeof(chat_),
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

    static const GameTexture* rebelIcon(const GameAssets& assets, bool useSmall) {
        const auto& frames = useSmall ? assets.smallRebelCursor : assets.rebelCursor;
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
        bool pressed = ImGui::InvisibleButton(label, {w, h}, ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool ring = focused && ImGui::GetIO().NavVisible; // not after a mouse click
        const bool highlighted = hovered || ring;
        auto& draw = *ImGui::GetWindowDrawList();
        const ImVec2 end{pos.x + w, pos.y + h};
        const ImU32 fill = active ? IM_COL32(130, 18, 18, 255)
                         : highlighted ? IM_COL32(172, 24, 24, 255)
                         : IM_COL32(78, 14, 14, 245);
        draw.AddRectFilled(pos, end, fill, 2.0f);
        draw.AddRect(pos, end, highlighted ? IM_COL32(255, 92, 92, 255) : IM_COL32(175, 42, 42, 230),
                     2.0f, 0, ring ? 2.5f : 1.8f);
        if (ring) {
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
        bool pressed = ImGui::InvisibleButton(label, {w, h}, ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool ring = focused && ImGui::GetIO().NavVisible; // not after a mouse click
        const bool highlighted = hovered || ring;
        const float alpha = ImGui::GetStyle().Alpha;
        auto& draw = *ImGui::GetWindowDrawList();
        const ImVec2 end{pos.x + w, pos.y + h};
        const auto alphaByte = static_cast<ImU32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f);

        const GameTexture* tex = nullptr;
        if (active && assets.confirmBtnPressed.view) tex = &assets.confirmBtnPressed;
        else if (highlighted && assets.confirmBtnHover.view) tex = &assets.confirmBtnHover;
        else if (assets.confirmBtn.view) tex = &assets.confirmBtn;

        if (tex) {
            assets.beginPixelArt(draw);
            draw.AddImage(textureId(*tex), pos, end, {0, 0}, {1, 1}, IM_COL32(255, 255, 255, alphaByte));
            assets.endPixelArt(draw);
            if (highlight && !active) {
                const ImU32 tint = highlighted ? IM_COL32(0, 152, 0, static_cast<int>(150 * alpha))
                                               : IM_COL32(0, 125, 0, static_cast<int>(90 * alpha));
                draw.AddRectFilled({pos.x + 5, pos.y + 4}, {end.x - 5, end.y - 4}, tint);
            } else if (ring && !active) {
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
        if (ring) {
            draw.AddRect({pos.x - 1.0f, pos.y - 1.0f}, {end.x + 1.0f, end.y + 1.0f},
                         IM_COL32(58, 232, 66, alphaByte), 2.0f, 0, 2.2f);
            if (const auto* crest = rebelIcon(assets, true)) {
                const float isz = std::min(18.0f, h - 10.0f);
                draw.AddImage(textureId(*crest), {pos.x + 9.0f, pos.y + (h - isz) * 0.5f},
                              {pos.x + 9.0f + isz, pos.y + (h + isz) * 0.5f});
            }
        }

        ImFont* font = assets.button ? assets.button : ImGui::GetFont();
        const char* hash = std::strstr(label, "##");
        const std::string visible = hash ? std::string(label, hash) : std::string(label);
        const auto natural = font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.0f, visible.c_str());
        const float inset = focused ? 28.0f : 8.0f;
        const float fontSize = font->FontSize * std::min(1.0f, std::max(16.0f, w - inset * 2) / std::max(1.0f, natural.x));
        const auto ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, visible.c_str());
        const ImVec2 textPos{pos.x + (w - ts.x) * 0.5f, pos.y + (h - ts.y) * 0.5f};
        const ImU32 textCol = IM_COL32(255, 255, 255, alphaByte);
        drawShadowText(draw, font, fontSize, textPos, textCol, visible.c_str(), 1.5f);
        return pressed;
    }

    bool nativeArrowButton(const char* id, const GameAssets& assets, bool left, float sz = 28.0f) {
        const auto pos = ImGui::GetCursorScreenPos();
        bool pressed = ImGui::InvisibleButton(id, {sz, sz}, ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        const bool active = ImGui::IsItemActive();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool ring = focused && ImGui::GetIO().NavVisible; // not after a mouse click
        const bool highlighted = hovered || ring;
        const auto alphaByte = static_cast<ImU32>(std::clamp(ImGui::GetStyle().Alpha, 0.0f, 1.0f) * 255.0f);
        auto& draw = *ImGui::GetWindowDrawList();
        const GameTexture& tex = left
            ? ((highlighted || active) && assets.arrowLeftActive.view ? assets.arrowLeftActive : assets.arrowLeft)
            : ((highlighted || active) && assets.arrowRightActive.view ? assets.arrowRightActive : assets.arrowRight);
        if (tex.view) {
            assets.beginPixelArt(draw);
            draw.AddImage(textureId(tex), pos, {pos.x + sz, pos.y + sz}, {0, 0}, {1, 1},
                          IM_COL32(255, 255, 255, alphaByte));
            assets.endPixelArt(draw);
        } else {
            draw.AddRectFilled(pos, {pos.x + sz, pos.y + sz},
                               highlighted ? kNativeGreenBar : IM_COL32(0, 56, 0, alphaByte), 2.0f);
            drawShadowText(draw, ImGui::GetFont(), ImGui::GetFontSize(),
                           {pos.x + sz * 0.3f, pos.y + sz * 0.15f}, kNativeWhite, left ? "<" : ">", 1.0f);
        }
        if (ring) {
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
            return hubSelected_ == 0 ? tr(Text::ResumeLobbyHelp)
                                     : tr(Text::MainMenuHelp);
        }
        if (hubSelected_ == 0) return tr(Text::HostHelp);
        if (hubSelected_ == 1) return tr(Text::JoinHelp);
        return tr(Text::MainMenuHelp);
    }

    void hub(const net::SessionView& view, const game::LocalPlayerSnapshot& local, const GameAssets& assets, float scale) {
        struct Entry { const char* label; int action; };
        std::vector<Entry> items;
        if (view.connected()) {
            items.push_back({tr(Text::OpenLobby), 0});
            items.push_back({tr(Text::BackToMenu), 3});
        } else {
            items.push_back({tr(Text::HostGame), 1});
            items.push_back({tr(Text::JoinGame), 2});
            items.push_back({tr(Text::BackToMenu), 3});
        }
        const int count = static_cast<int>(items.size());
        hubSelected_ = std::clamp(hubSelected_, 0, count - 1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_S) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown)) hubSelected_ = (hubSelected_ + 1) % count;
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_W) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp)) hubSelected_ = (hubSelected_ + count - 1) % count;

        // The highlight nearly reaches the right rim of the green screen.
        const auto area = ImGui::GetContentRegionAvail();
        const float rowH = 62.0f * scale;
        const float leftMargin = 112.0f * scale;
        const float barWidth = std::max(1.0f, area.x - leftMargin - 5.0f * scale);
        const float topStart = 134.6f * scale;
        const float iconW = 53.0f * scale;
        const float iconH = iconW * PanelFrame::kUnitY / PanelFrame::kUnitX;
        ImFont* itemFont = assets.menuItemFont ? assets.menuItemFont : (assets.heading ? assets.heading : ImGui::GetFont());
        const float fontSize = (assets.menuItemFont ? assets.menuItemFont->FontSize : 61.0f) * scale;
        auto& draw = *ImGui::GetWindowDrawList();

        int triggered = -1;
        // Do not reuse the press that opened Multiplayer to host a new room.
        const bool confirmPressed = !ImGui::IsWindowAppearing() &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
             ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false));
        // A mouse left resting on a row must not take the selection back from the keys or the d-pad.
        const bool mouseMoved = ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + topStart);

        for (int i = 0; i < count; ++i) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + leftMargin);
            const auto rowPos = ImGui::GetCursorScreenPos();
            ImGui::PushID(i);
            const bool clicked = ImGui::InvisibleButton("##hubrow", {barWidth, rowH});
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            if (hovered && mouseMoved) hubSelected_ = i;
            const bool selected = (hubSelected_ == i);

            if (selected) {
                draw.AddRectFilled(rowPos, {rowPos.x + barWidth, rowPos.y + rowH}, kNativeGreenBar);
                if (const auto* crest = rebelIcon(assets, false)) {
                    const float ix = rowPos.x - iconW - 11.5f * scale;
                    const float iy = rowPos.y + (rowH - iconH) * 0.5f;
                    assets.beginPixelArt(draw);
                    draw.AddImage(textureId(*crest), {ix, iy}, {ix + iconW, iy + iconH});
                    assets.endPixelArt(draw);
                }
            }
            drawMenuText(draw, itemFont, fontSize, rowPos.x + 3.0f * scale, rowPos.y + 47.5f * scale,
                         selected ? kNativeWhite : kNativeMutedText, items[i].label, {3.75f * scale, 4.5f * scale});
            if (clicked || (selected && confirmPressed)) triggered = items[i].action;
        }
        ImGui::PopStyleVar();

        if (!view.status.empty() && view.mode == net::SessionMode::idle) {
            ImGui::SetCursorPosX(leftMargin);
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + barWidth);
            ImGui::TextColored(kAmber, "%s", view.localizedStatus().c_str());
            ImGui::PopTextWrapPos();
        }

        if (triggered == 0) setScreen(OverlayScreen::Lobby);
        else if (triggered == 1) hostLobby(local);
        else if (triggered == 2) openBrowser();
        else if (triggered == 3) setScreen(OverlayScreen::None);
    }

    void browser(const net::SessionView& view, const GameAssets& assets, bool embedded = false) {
        groupTitle(tr(Text::LanGamesUpper), &assets);
        const auto avail = ImGui::GetContentRegionAvail();
        const float tableH = std::max(115.0f, avail.y - (embedded ? 172.0f : 186.0f));
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        const bool listShown = ImGui::BeginChild("##lan_list", {0, tableH}, ImGuiChildFlags_NavFlattened);
        if (listShown && ImGui::BeginTable(tr(Text::LanGames), 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
            ImGuiTableFlags_BordersOuter | ImGuiTableFlags_SizingStretchSame,
            {0, tableH - 1.0f})) {
            ImGui::TableSetupColumn(tr(Text::LobbyHost), ImGuiTableColumnFlags_WidthStretch, 1.55f);
            ImGui::TableSetupColumn(tr(Text::Mission), ImGuiTableColumnFlags_WidthStretch, 1.45f);
            ImGui::TableSetupColumn(tr(Text::Players), ImGuiTableColumnFlags_WidthStretch, 0.85f);
            ImGui::TableSetupColumn(tr(Text::Status), ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthStretch, 0.65f);
            ImGui::TableSetupColumn("##join", ImGuiTableColumnFlags_WidthFixed, 175.0f);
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
                    ImGui::TextUnformatted(tr(kMissionLabels[game.info.levelIndex]));
                } else {
                    ImGui::Text(tr(Text::MapTitle), game.info.levelName.c_str());
                }
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%u / %u", unsigned(game.info.playerCount), unsigned(game.info.maxPlayers));
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(game.info.inMatch ? kAmber : kGreen, "%s",
                    game.info.inMatch ? tr(Text::InGame) : tr(Text::InLobby));
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                if (assets.mono) ImGui::PushFont(assets.mono);
                ImGui::Text("%u ms", unsigned(game.pingMs));
                if (assets.mono) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(game.info.playerCount >= game.info.maxPlayers);
                if (nativeActionButton(game.info.inMatch ? tr(Text::JoinInProgress) : tr(Text::Join), assets, {158, 32}, true)) {
                    join(game.endpoint, endpoint.substr(0, endpoint.find(':')));
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            if (view.games.empty()) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled(tr(Text::SearchingLan));
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        ImGui::Spacing();
        groupTitle(tr(Text::DirectIp), &assets);
        ImGui::SetNextItemWidth(220);
        if (assets.mono) ImGui::PushFont(assets.mono);
        ImGui::InputText("IPv4", address_, sizeof(address_));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130);
        ImGui::InputInt(tr(Text::Port), &joinPort_, 0);
        if (assets.mono) ImGui::PopFont();
        ImGui::SameLine();
        if (nativeActionButton(tr(Text::Connect), assets, {146, ImGui::GetFrameHeight() + 4.0f}, true)) connectDirect();
        ImGui::EndDisabled();
        if (connectError_ != Text::None) ImGui::TextColored(kAmber, "%s", tr(connectError_));
        if (view.mode == net::SessionMode::joining || !view.status.empty()) {
            ImGui::TextColored(kMutedGreen, "%s", view.mode == net::SessionMode::joining ? tr(Text::Connecting) : view.localizedStatus().c_str());
        }
        ImGui::Spacing();
        ImGui::BeginDisabled(view.mode == net::SessionMode::joining || view.connected());
        if (nativeActionButton(tr(Text::Refresh), assets, {154, 40}, false) && session_.discover()) session_.startWorker();
        ImGui::EndDisabled();
        if (!embedded) {
            ImGui::SameLine();
            if (nativeActionButton(tr(Text::Back), assets, {140, 40}, false)) {
                if (view.mode == net::SessionMode::joining) session_.stop();
                setScreen(OverlayScreen::MultiplayerHub);
            }
        }
    }

    void connectDirect() {
        IN_ADDR ip{};
        if (InetPtonA(AF_INET, address_, &ip) != 1 || joinPort_ < 1 || joinPort_ > 65535) {
            connectError_ = Text::InvalidAddress;
            return;
        }
        connectError_ = Text::None;
        join({ntohl(ip.s_addr), static_cast<std::uint16_t>(joinPort_)}, address_);
    }

    void lobbyRoster(const net::SessionView& view, const GameAssets& assets, bool host) {
        groupTitle(tr(Text::PlayersUpper), &assets);
        const float spacingY = 6.0f;
        // Never shorter than a card's two text lines plus its padding.
        const float minRowHeight = ImGui::GetTextLineHeight() * 2.0f + spacingY + 15.0f;
        const float listHeight = ImGui::GetContentRegionAvail().y - spacingY * 7.0f;
        const float cardHeight = std::clamp(listHeight / 8.0f, minRowHeight, std::max(minRowHeight, 64.0f));
        // Free slots have a single line, so they give up height first to keep all eight in view.
        const auto occupied = std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
            [](const net::Slot& slot) { return slot.occupied; });
        const float freeSlots = std::max(1.0f, static_cast<float>(view.lobby.slots.size()) - static_cast<float>(occupied));
        const float freeHeight = std::clamp(std::floor((listHeight - cardHeight * static_cast<float>(occupied)) / freeSlots),
                                            ImGui::GetTextLineHeight() + 14.0f, cardHeight);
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
            const bool isSelected = (selectedRosterSlot_ == slotId && ImGui::IsPopupOpen("##player_options"));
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
            const float rowHeight = slot.occupied ? cardHeight : freeHeight;
            if (ImGui::BeginChild("player_card", {0, rowHeight}, ImGuiChildFlags_Borders,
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
                    const auto* badge = id == net::kHostId ? tr(Text::HostUpper) : slot.lobbyReady ? tr(Text::ReadyUpper) : tr(Text::WaitingUpper);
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
                    ImGui::TextColored(kMutedGreen, "%s", characterLabel(slot.identity).c_str());
                    ImGui::SameLine(std::max(120.0f, ImGui::GetWindowContentRegionMax().x - pingW - 2.0f));
                    if (assets.mono) ImGui::PushFont(assets.mono);
                    ImGui::TextDisabled("%s", pingBuf);
                    if (assets.mono) ImGui::PopFont();

                    // Full-card interactive button so both mouse and keyboard arrows/Enter open player options.
                    ImGui::SetCursorScreenPos(cardPos);
                    bool activated = ImGui::InvisibleButton("##slot_action", {ImGui::GetWindowWidth(), rowHeight},
                                                            ImGuiButtonFlags_EnableNav);
                    const bool cardHovered = ImGui::IsItemHovered();
                    const bool cardFocused = ImGui::IsItemFocused();
                    if (!activated && cardFocused && !ImGui::GetIO().WantTextInput &&
                        (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
                        activated = true;
                    }
                    if (cardHovered || activated || (cardFocused && ImGui::GetIO().NavVisible)) {
                        hoveredRosterSlot_ = slotId;
                        if (cardHovered) {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            ImGui::SetTooltip(tr(Text::PlayerOptionsHint), slot.identity.name.c_str());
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
                    ImGui::TextDisabled(tr(Text::OpenSlot));
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor(2);
            ImGui::PopID();
        }
        ImGui::PopStyleVar(2);

        if (std::exchange(openPlayerPopupNow_, false)) {
            ImGui::OpenPopup("##player_options");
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
            if (ImGui::BeginPopup("##player_options")) {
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
                        characterLabel(target.identity).c_str(), unsigned(target.pingMs),
                        isHostSlot ? tr(Text::HostUpper) : target.lobbyReady ? tr(Text::ReadyUpper) : tr(Text::WaitingUpper));
                    const auto lineMin = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddLine(lineMin,
                        {lineMin.x + ImGui::GetContentRegionAvail().x, lineMin.y}, kNativeGreenBar, 1.5f);
                    ImGui::Dummy({0, 4});

                    if (!isSelf) {
                        const bool inspecting = (inspectSlot_ == selectedRosterSlot_);
                        if (nativeActionButton(inspecting ? tr(Text::BackToMyCharacter) : tr(Text::ViewCharacter), assets, {-1, 34}, true)) {
                            inspectSlot_ = inspecting ? -1 : selectedRosterSlot_;
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    if (nativeActionButton(tr(Text::Mention), assets, {-1, 34}, false)) {
                        std::snprintf(chat_, sizeof(chat_), "@%s ", target.identity.name.c_str());
                        focusLobbyChat_ = true;
                        ImGui::CloseCurrentPopup();
                    }
                    if (nativeActionButton(tr(Text::CopyName), assets, {-1, 34}, false)) {
                        ImGui::SetClipboardText(target.identity.name.c_str());
                        ImGui::CloseCurrentPopup();
                    }
                    if (host && !isHostSlot) {
                        if (nativeDangerButton(tr(Text::KickFromLobby), assets, {-1, 36})) {
                            session_.kick(static_cast<std::uint8_t>(selectedRosterSlot_));
                            if (inspectSlot_ == selectedRosterSlot_) inspectSlot_ = -1;
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    if (nativeActionButton(tr(Text::Close), assets, {-1, 32}, false) ||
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

    enum class Glyph { none, left, right };

    // A small flat button drawn at an exact spot: the turntable controls on the preview and the arrows of the
    // character selector.
    bool chipButton(const char* id, ImVec2 min, ImVec2 size, Glyph glyph, const char* text = nullptr, bool selected = false) {
        ImGui::SetCursorScreenPos(min);
        bool pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        if (!pressed && focused && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            pressed = true;
        }
        const bool ring = focused && ImGui::GetIO().NavVisible;
        auto& draw = *ImGui::GetWindowDrawList();
        const ImVec2 max{min.x + size.x, min.y + size.y};
        draw.AddRectFilled(min, max, selected ? IM_COL32(0, 112, 0, 240) : hovered ? IM_COL32(0, 70, 0, 235) : IM_COL32(0, 30, 0, 215), 3.0f);
        draw.AddRect(min, max, ring ? IM_COL32(58, 232, 66, 255) : (hovered || selected) ? kNativeGreenBar : kNativeGreenBorder,
                     3.0f, 0, ring ? 2.0f : 1.0f);
        const ImU32 ink = (hovered || selected) ? kNativeWhite : IM_COL32(165, 210, 165, 255);
        const ImVec2 c{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
        const float r = std::min(size.x, size.y) * 0.22f;
        if (glyph == Glyph::left) draw.AddTriangleFilled({c.x + r * 0.6f, c.y - r}, {c.x + r * 0.6f, c.y + r}, {c.x - r * 0.8f, c.y}, ink);
        if (glyph == Glyph::right) draw.AddTriangleFilled({c.x - r * 0.6f, c.y - r}, {c.x + r * 0.8f, c.y}, {c.x - r * 0.6f, c.y + r}, ink);
        if (text) {
            const auto ts = ImGui::CalcTextSize(text);
            draw.PushClipRect({min.x + 3.0f, min.y}, {max.x - 3.0f, max.y}, true);
            draw.AddText({std::max(min.x + 4.0f, c.x - ts.x * 0.5f), c.y - ts.y * 0.5f}, ink, text);
            draw.PopClipRect();
        }
        return pressed;
    }

    // The preview is a small turntable: arrows on both sides turn it, and so does dragging across the sprite.
    void characterPreview(const net::SessionView& view, GameAssets& assets, float height) {
        const bool inspecting = inspectSlot_ >= 0 && inspectSlot_ < static_cast<int>(view.lobby.slots.size()) &&
                                view.lobby.slots[inspectSlot_].occupied;
        const net::Identity& shown = inspecting ? view.lobby.slots[inspectSlot_].identity : config_.identity;
        const CharacterEntry* custom = findCharacter(shown.character);
        const ImVec4 displayTint = inspecting ? color(view.lobby.slots[inspectSlot_].identity.color) : tint_;

        const auto p = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const ImVec2 end{p.x + width, p.y + height};
        const float stageBottom = end.y;
        const float stageHeight = height;

        ImGui::SetNextItemAllowOverlap();
        ImGui::InvisibleButton("##turntable", {width, stageHeight});
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (ImGui::IsItemActive()) {
            // WAX views advance with the character turning to the viewer's left.
            previewDrag_ += ImGui::GetIO().MouseDelta.x;
            for (; previewDrag_ <= -22.0f; previewDrag_ += 22.0f) previewDirection_ = (previewDirection_ + 1) % 8;
            for (; previewDrag_ >= 22.0f; previewDrag_ -= 22.0f) previewDirection_ = (previewDirection_ + 7) % 8;
        } else {
            previewDrag_ = 0.0f;
        }

        auto& draw = *ImGui::GetWindowDrawList();
        draw.AddRectFilled(p, end, IM_COL32(0, 18, 0, 255), 2);
        draw.PushClipRect(p, {end.x, stageBottom}, true);
        constexpr auto grid = IM_COL32(24, 148, 32, 42);
        const float groundY = stageBottom - stageHeight * 0.10f;
        const float centerX = p.x + width * 0.5f;
        for (float x = centerX - 20; x > p.x; x -= 20) draw.AddLine({x, p.y}, {x, stageBottom}, grid);
        for (float x = centerX; x < end.x; x += 20) draw.AddLine({x, p.y}, {x, stageBottom}, grid);
        for (float y = p.y + 10; y < stageBottom; y += 20) draw.AddLine({p.x, y}, {end.x, y}, grid);
        draw.AddEllipse({centerX, groundY}, {width * 0.25f, std::max(4.0f, stageHeight * 0.06f)}, IM_COL32(36, 200, 44, 120), 0, 2.0f);
        const auto* frame = custom ? assets.character(*custom, previewPose_, previewDirection_, ImGui::GetTime() - previewStarted_)
                                   : assets.character(shown.sprite, previewPose_, previewDirection_, ImGui::GetTime() - previewStarted_);
        if (frame) {
            const float resolution = frame->pointSampled ? 1.0f : 2.0f;
            const float w = frame->texture.width / resolution;
            const float h = frame->texture.height / resolution;
            const float canvasW = static_cast<float>(frame->canvasRight - frame->canvasLeft);
            const float canvasH = static_cast<float>(frame->canvasBottom - frame->canvasTop);
            const float scale = std::min(stageHeight * 0.82f / canvasH, width * 0.80f / canvasW);
            const ImVec2 min{centerX + (frame->offsetX - frame->canvasLeft - canvasW * 0.5f) * scale,
                groundY + (frame->offsetY - frame->canvasBottom) * scale};
            const ImVec4 tint{0.29f + displayTint.x * 0.71f, 0.29f + displayTint.y * 0.71f,
                              0.29f + displayTint.z * 0.71f, 1};
            assets.drawCharacter(draw, *frame, min, {min.x + w * scale, min.y + h * scale},
                                 ImGui::ColorConvertFloat4ToU32(tint));
        } else {
            draw.AddText({p.x + 14, p.y + stageHeight * 0.45f}, IM_COL32(150, 185, 150, 255), tr(Text::PreviewUnavailable));
        }
        draw.PopClipRect();

        constexpr float chip = 22.0f;
        const float chipY = p.y + (height - chip) * 0.5f;
        if (chipButton("##rotL", {p.x + 5.0f, chipY}, {chip, chip}, Glyph::left)) previewDirection_ = (previewDirection_ + 1) % 8;
        ImGui::SetItemTooltip("%s", tr(Text::Rotate));
        if (chipButton("##rotR", {end.x - 5.0f - chip, chipY}, {chip, chip}, Glyph::right)) previewDirection_ = (previewDirection_ + 7) % 8;
        ImGui::SetItemTooltip("%s", tr(Text::Rotate));
        draw.AddRect(p, end, kNativeGreenBorder, 2, 0, 1.5f);
        ImGui::SetCursorScreenPos(p);
        ImGui::Dummy({width, height});
        if (inspecting) {
            ImGui::TextColored(kAmber, tr(Text::Inspecting), view.lobby.slots[inspectSlot_].identity.name.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton(tr(Text::MyCharacter))) inspectSlot_ = -1;
        }
    }

    // Character, then the extra pack's state, then the name and color the other players see.
    void lobbyProfile(const net::SessionView& view, GameAssets& assets) {
        scanMaps();
        groupTitle(tr(Text::CharacterUpper), &assets);
        const auto& style = ImGui::GetStyle();
        const bool inspecting = inspectSlot_ >= 0 && inspectSlot_ < static_cast<int>(view.lobby.slots.size()) &&
                                view.lobby.slots[inspectSlot_].occupied;
        constexpr float selectorHeight = 28.0f, packHeight = 24.0f, swatchHeight = 24.0f;
        const float below = selectorHeight + packHeight + 5.0f + ImGui::GetFrameHeight() +
                            std::max(swatchHeight, ImGui::GetFrameHeight()) + 5 * style.ItemSpacing.y +
                            (inspecting ? ImGui::GetFrameHeight() + style.ItemSpacing.y : 0.0f) + 1.0f;
        characterPreview(view, assets, std::clamp(ImGui::GetContentRegionAvail().y - below, 64.0f, 300.0f));
        ImGui::BeginDisabled(view.lobby.inMatch);
        bool changed{};

        // Character: the arrows step through the list, the name opens all of it.
        const auto choices = characterChoices();
        const auto picked = currentCharacter(choices);
        std::size_t next = picked;
        const bool extra = picked >= kCharacterLabels.size();
        const auto boxMin = ImGui::GetCursorScreenPos();
        const float boxWidth = ImGui::GetContentRegionAvail().x;
        const ImVec2 boxMax{boxMin.x + boxWidth, boxMin.y + selectorHeight};
        constexpr float chip = 22.0f;
        const float side = chip + 6.0f;
        ImGui::SetCursorScreenPos({boxMin.x + side, boxMin.y});
        bool open = ImGui::InvisibleButton("##charPick", {std::max(1.0f, boxWidth - 2 * side), selectorHeight},
                                           ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
        if (!open && ImGui::IsItemFocused() && !ImGui::GetIO().WantTextInput &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
            open = true;
        }
        if (open || std::exchange(openCharacterList_, false)) {
            characterFilter_[0] = 0;
            ImGui::OpenPopup("##charList");
        }
        {
            auto& draw = *ImGui::GetWindowDrawList();
            draw.AddRectFilled(boxMin, boxMax, hovered ? IM_COL32(0, 52, 0, 235) : kNativeGreenInset, 3.0f);
            draw.AddRect(boxMin, boxMax, hovered ? kNativeGreenBar : kNativeGreenBorder, 3.0f, 0, 1.5f);
            // Dot (extra pack), name and the drop-down caret, centered together and clipped between the arrows.
            const auto& label = choices[picked].label;
            const float dotRoom = extra ? 11.0f : 0.0f;
            const float textRoom = boxWidth - 2 * side - dotRoom - 18.0f;
            const float textWidth = std::min(ImGui::CalcTextSize(label.c_str()).x, std::max(0.0f, textRoom));
            const float groupX = boxMin.x + (boxWidth - (dotRoom + textWidth + 14.0f)) * 0.5f;
            const float middle = boxMin.y + selectorHeight * 0.5f;
            if (extra) draw.AddCircleFilled({groupX + 3.5f, middle}, 3.5f, IM_COL32(255, 204, 71, 255));
            draw.PushClipRect({groupX + dotRoom, boxMin.y}, {groupX + dotRoom + textWidth, boxMax.y}, true);
            drawShadowText(draw, ImGui::GetFont(), ImGui::GetFontSize(), {groupX + dotRoom, middle - ImGui::GetFontSize() * 0.5f},
                           kNativeWhite, label.c_str(), 1.0f);
            draw.PopClipRect();
            const ImVec2 tip{groupX + dotRoom + textWidth + 9.0f, middle};
            draw.AddTriangleFilled({tip.x - 4.0f, tip.y - 2.0f}, {tip.x + 4.0f, tip.y - 2.0f}, {tip.x, tip.y + 3.0f},
                                   hovered ? kNativeWhite : IM_COL32(160, 200, 160, 255));
        }
        const float chipY = boxMin.y + (selectorHeight - chip) * 0.5f;
        if (chipButton("##charL", {boxMin.x + 3.0f, chipY}, {chip, chip}, Glyph::left)) next = (picked + choices.size() - 1) % choices.size();
        if (chipButton("##charR", {boxMax.x - 3.0f - chip, chipY}, {chip, chip}, Glyph::right)) next = (picked + 1) % choices.size();
        ImGui::SetCursorScreenPos(boxMin);
        ImGui::Dummy({boxWidth, selectorHeight});
        // Opens upwards, over the preview, where there is room for the whole list.
        ImGui::SetNextWindowPos({boxMin.x, boxMin.y - 3.0f}, ImGuiCond_Always, {0.0f, 1.0f});
        ImGui::SetNextWindowSize({boxWidth, 0.0f}, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {6.0f, 6.0f});
        const bool listOpen = ImGui::BeginPopup("##charList");
        ImGui::PopStyleVar();
        if (listOpen) {
            charactersListPopup(choices, picked, next);
            ImGui::EndPopup();
        }
        if (next != picked) {
            chooseCharacter(choices[next]);
            inspectSlot_ = -1;
            changed = true;
        }
        // Name.
        sectionRule();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kMutedGreen, "%s", tr(Text::Name));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
        changed |= ImGui::InputText("##player_name", name_, sizeof(name_));

        // Color.
        struct Preset { const char* name; net::Color rgb; };
        const std::array<Preset, 8> presets{{
            {tr(Text::RebelBlue), {70, 145, 242}}, {tr(Text::JediAmber), {246, 184, 82}},
            {tr(Text::EndorGreen), {107, 200, 104}}, {tr(Text::SithRed), {232, 69, 75}},
            {tr(Text::MacePurple), {181, 108, 225}}, {tr(Text::HothCyan), {79, 212, 226}},
            {tr(Text::PilotOrange), {240, 129, 59}}, {tr(Text::StormWhite), {239, 242, 247}}
        }};
        // Nine equal squares across the panel: eight presets and, last, any color.
        constexpr float spacing = 6.0f;
        const float swatch = std::clamp((ImGui::GetContentRegionAvail().x - 8 * spacing) / 9, 12.0f, 30.0f);
        const auto same = [](const ImVec4& a, const ImVec4& b) {
            return std::abs(a.x - b.x) < 0.01f && std::abs(a.y - b.y) < 0.01f && std::abs(a.z - b.z) < 0.01f;
        };
        bool preset{};
        auto& draw = *ImGui::GetWindowDrawList();
        for (std::size_t i = 0; i < presets.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const auto swatchColor = color(presets[i].rgb);
            if (ImGui::ColorButton("##swatch", swatchColor, ImGuiColorEditFlags_NoTooltip, {swatch, swatchHeight})) {
                tint_ = swatchColor;
                inspectSlot_ = -1;
                changed = true;
            }
            if (same(tint_, swatchColor)) {
                preset = true;
                draw.AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), kNativeWhite, 0.0f, 0, 2.0f);
            }
            ImGui::SetItemTooltip("%s", presets[i].name);
            ImGui::PopID();
            ImGui::SameLine(0.0f, spacing);
        }
        if (ImGui::ColorButton("##custom_color", tint_, ImGuiColorEditFlags_NoTooltip, {swatch, swatchHeight})) {
            ImGui::OpenPopup("##custom_color_picker");
        }
        {
            const auto min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
            if (!preset) draw.AddRect(min, max, kNativeWhite, 0.0f, 0, 2.0f);
            // A plus sign over it says it opens a picker.
            const ImVec2 c{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
            const float r = std::min(swatch, swatchHeight) * 0.24f;
            const ImU32 ink = (tint_.x * 0.3f + tint_.y * 0.59f + tint_.z * 0.11f) > 0.55f ? IM_COL32(0, 0, 0, 220) : kNativeWhite;
            draw.AddLine({c.x - r, c.y}, {c.x + r, c.y}, ink, 2.0f);
            draw.AddLine({c.x, c.y - r}, {c.x, c.y + r}, ink, 2.0f);
        }
        ImGui::SetItemTooltip("%s", tr(Text::CustomColor));
        if (ImGui::BeginPopup("##custom_color_picker")) {
            if (ImGui::ColorPicker3("##custom_color_edit", &tint_.x,
                                    ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoLabel |
                                    (padActive_.load() ? 0 : ImGuiColorEditFlags_NoInputs))) {
                inspectSlot_ = -1;
                changed = true;
            }
            ImGui::EndPopup();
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
        if (ImGui::InputTextWithHint("##lobby_message", tr(Text::ChatHint), chat_, sizeof(chat_),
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
        characters_.refresh();
        characterList_ = characters_.list();
    }

    // ---- characters: the game's own, then the WAX files the player installed ----
    struct CharacterChoice {
        std::string label;
        std::uint8_t sprite{};     // the stock character (for a custom one: what others without the file see)
        net::CharacterId id{};
    };

    const CharacterEntry* findCharacter(net::CharacterId id) const {
        if (!id) return nullptr;
        for (const auto& entry : characterList_) {
            if (entry.id == id) return &entry;
        }
        return nullptr;
    }

    std::string characterLabel(const net::Identity& identity) const {
        if (const auto* entry = findCharacter(identity.character)) return entry->name;
        const std::string stock = tr(kCharacterLabels[identity.sprite % kCharacterLabels.size()]);
        return identity.character ? formatText(Text::CustomCharacterMissing, stock.c_str()) : stock;
    }

    std::vector<CharacterChoice> characterChoices() const {
        std::vector<CharacterChoice> choices;
        for (std::size_t i = 0; i < kCharacterLabels.size(); ++i) {
            choices.push_back({tr(kCharacterLabels[i]), static_cast<std::uint8_t>(i), 0});
        }
        for (const auto& entry : characterList_) choices.push_back({entry.name, config_.identity.sprite, entry.id});
        return choices;
    }

    std::size_t currentCharacter(const std::vector<CharacterChoice>& choices) const {
        for (std::size_t i = kCharacterLabels.size(); i < choices.size(); ++i) {
            if (choices[i].id == config_.identity.character) return i;
        }
        return std::min<std::size_t>(config_.identity.sprite, kCharacterLabels.size() - 1);
    }

    void chooseCharacter(const CharacterChoice& choice) {
        config_.identity.character = choice.id;
        config_.identity.sprite = choice.sprite;
    }

    // The mission's name; custom campaigns add the title their JEDI.LVL gives each level.
    std::string missionName(std::uint8_t level, const net::MapRef& map) const {
        if (!map.custom()) return tr(kMissionLabels[level]);
        if (std::popcount(map.levels) <= 1) return map.name;
        for (const auto& entry : maps_.list()) {
            if (entry.ref.hash == map.hash && level < entry.titles.size() && !entry.titles[level].empty()) {
                return map.name + " - " + entry.titles[level];
            }
        }
        return map.name + " - " + std::to_string(level + 1);
    }
    std::string missionTitle(std::uint8_t level, const net::MapRef& map) const {
        return map.custom() ? formatText(Text::MapTitle, missionName(level, map).c_str()) : missionName(level, map);
    }

    // The custom maps on this PC, the Vault and the campaign. Returns what was clicked;
    // with wholeMaps, a custom campaign also offers all of its missions at once.
    std::vector<net::Mission> missionChoices(const net::Mission* current, bool wholeMaps) {
        std::vector<net::Mission> picked;
        const auto option = [&](const std::string& label, std::uint8_t level, const net::MapRef& map) {
            const bool selected = current && current->level == level && current->map.custom() == map.custom() &&
                                  (!map.custom() || current->map.hash == map.hash);
            ImGui::PushID(level);
            if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_None)) picked = {{level, map}};
            ImGui::PopID();
        };
        const auto custom = maps_.list();
        if (!custom.empty()) {
            ImGui::TextColored(kAmber, "%s", tr(Text::CustomMaps));
            for (std::size_t i = 0; i < custom.size(); ++i) {
                const auto& map = custom[i].ref;
                const int levels = std::popcount(map.levels);
                ImGui::PushID(static_cast<int>(i));
                if (levels <= 1) {
                    option(map.name, static_cast<std::uint8_t>(std::countr_zero(map.levels)), map);
                } else {
                    if (wholeMaps) {
                        const auto label = formatText(Text::AddAllMissions, map.name.c_str(), unsigned(levels));
                        if (ImGui::Selectable(label.c_str())) {
                            for (std::uint8_t level = 0; level < net::kCampaignLevelCount; ++level) {
                                if (map.has(level)) picked.push_back({level, map});
                            }
                        }
                    } else {
                        ImGui::TextDisabled("%s", map.name.c_str());
                    }
                    ImGui::Indent();
                    for (std::uint8_t level = 0; level < net::kCampaignLevelCount; ++level) {
                        if (!map.has(level)) continue;
                        const auto& titles = custom[i].titles;
                        const auto title = level < titles.size() && !titles[level].empty()
                            ? titles[level] : std::to_string(level + 1);
                        option(std::to_string(level + 1) + ". " + title, level, map);
                    }
                    ImGui::Unindent();
                }
                ImGui::PopID();
            }
            ImGui::Separator();
        }
        ImGui::TextColored(kAmber, "%s", tr(Text::Vault));
        option(tr(Text::AvengerPrototype), net::kAvengerLevelIndex, {});
        ImGui::Separator();
        ImGui::TextColored(kAmber, "%s", tr(Text::Campaign));
        for (std::uint8_t level = 0; level < net::kCampaignLevelCount; ++level) {
            option(tr(kMissionLabels[level]), level, {});
        }
        return picked;
    }

    bool missionCombo(const char* id, std::uint8_t& level, net::MapRef& map) {
        scanMaps();
        if (!ImGui::BeginCombo(id, missionTitle(level, map).c_str(), ImGuiComboFlags_HeightLarge)) return false;
        const net::Mission current{level, map};
        const auto picked = missionChoices(&current, false);
        ImGui::EndCombo();
        if (picked.empty()) return false;
        level = picked[0].level;
        map = picked[0].map;
        return true;
    }

    // Replaces the host's mission list; whatever does not fit is left out.
    void setPlaylist(const net::SessionView& view, const std::vector<net::Mission>& missions) {
        net::Playlist playlist;
        for (const auto& mission : missions) playlist.add(mission);
        session_.updateLobbyConfig(view.lobby.rules, view.lobby.levelIndex, view.lobby.difficulty,
                                   view.lobby.map, std::move(playlist));
    }

    std::optional<net::MapRef> missingMap(const net::LobbyState& lobby) const {
        for (const auto& map : net::requiredMaps(lobby)) {
            if (!hasMap(map)) return map;
        }
        return std::nullopt;
    }

    // Shown to a player who does not have the lobby's maps yet.
    void mapDownload(const net::SessionView& view, const GameAssets& assets) {
        if (net::requiredMaps(view.lobby).empty()) return;
        scanMaps();
        const auto missing = missingMap(view.lobby);
        if (!missing) {
            ImGui::TextColored(kGreen, "%s", tr(Text::MapInstalled));
            return;
        }
        const auto& map = *missing;
        const auto status = downloader_.status();
        const bool current = status.map == map;
        ImGui::TextColored(kAmber, "%s", tr(Text::MapMissing));
        ImGui::TextUnformatted(map.name.c_str());
        if (current && status.state == net::MapDownloader::State::downloading) {
            char text[48];
            std::snprintf(text, sizeof text, tr(Text::DownloadProgress), status.received / 1048576.0, map.size / 1048576.0);
            ImGui::ProgressBar(float(status.received) / float(map.size), {-1, 0}, text);
            return;
        }
        if (current && status.state == net::MapDownloader::State::failed) {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(kAmber, "%s", tr(status.error));
            ImGui::PopTextWrapPos();
        }
        char label[64];
        std::snprintf(label, sizeof label, tr(Text::DownloadMap), map.size / 1048576.0);
        if (nativeActionButton(label, assets, {-1, 36}, true)) downloader_.start(view.server, map);
    }

    // A popup on the game's panel art. Pair a true result with endPanelPopup().
    bool beginPanelPopup(const char* id, const char* title, const char* footer, const GameAssets& assets, float width, float height) {
        const auto* vp = ImGui::GetMainViewport();
        const float sc = std::clamp(vp->Size.y / 1080.0f, 0.65f, 1.35f);
        const ImVec2 popSize{std::min(vp->Size.x * 0.72f, width * sc), std::min(vp->Size.y * 0.72f, height * sc)};
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::SetNextWindowSize(popSize, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, {0, 0, 0, 0});
        if (!ImGui::BeginPopup(id, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
            return false;
        }
        {
            const auto pos = ImGui::GetWindowPos();
            const auto sz = ImGui::GetWindowSize();
            auto& draw = *ImGui::GetWindowDrawList();
            const auto frame = popupPanel(pos, sz, sc);
            drawPanelFrame(draw, assets, frame);
            drawPanelBars(draw, assets, frame, title, footer);
            const ImVec2 innerPos = frame.innerMin(), innerEnd = frame.innerMax();
            const ImVec2 innerSz{innerEnd.x - innerPos.x, innerEnd.y - innerPos.y};
            ImGui::SetCursorScreenPos(innerPos);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10, 6});
            if (ImGui::BeginChild("##panel_inner", innerSz, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened)) return true;
        }
        endPanelPopup();
        return false;
    }

    void endPanelPopup() {
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::EndPopup();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

    // A thin rule between groups of profile controls.
    void sectionRule() {
        const auto at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({0, 5});
        ImGui::GetWindowDrawList()->AddLine({at.x, at.y + 2.0f}, {at.x + ImGui::GetContentRegionAvail().x, at.y + 2.0f},
                                            IM_COL32(22, 122, 28, 140), 1.0f);
    }

    // The list behind the character name: the game's own first, then any custom WAX files in df_characters.
    void charactersListPopup(const std::vector<CharacterChoice>& choices, std::size_t picked, std::size_t& next) {
        const std::size_t stock = kCharacterLabels.size();
        if (choices.size() > stock + 1) {
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##charFilter", tr(Text::CharacterSearch), characterFilter_, sizeof(characterFilter_));
        }
        std::string needle = characterFilter_;
        std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) { return std::tolower(c); });
        const float rows = static_cast<float>(choices.size() + 2);
        if (ImGui::BeginChild("##charScroll", {-FLT_MIN, std::min(248.0f, 24.0f * rows + 8.0f)}, ImGuiChildFlags_NavFlattened)) {
            const auto show = [&](std::size_t from, std::size_t to, const char* heading) {
                bool headed{};
                for (std::size_t i = from; i < to; ++i) {
                    std::string haystack = choices[i].label;
                    std::transform(haystack.begin(), haystack.end(), haystack.begin(), [](unsigned char c) { return std::tolower(c); });
                    if (!needle.empty() && haystack.find(needle) == std::string::npos) continue;
                    if (!std::exchange(headed, true)) ImGui::TextColored(kMutedGreen, "%s", heading);
                    if (ImGui::Selectable(choices[i].label.c_str(), i == picked)) {
                        next = i;
                        ImGui::CloseCurrentPopup();
                    }
                    if (i == picked && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
                }
            };
            show(0, stock, tr(Text::CharactersOriginal));
            show(stock, choices.size(), formatText(Text::CharactersExtra, int(choices.size() - stock)).c_str());
            if (choices.size() == stock) ImGui::TextDisabled("%s", tr(Text::CharacterFolderHint));
        }
        ImGui::EndChild();
    }

    void missionListPopup(const net::SessionView& view, const GameAssets& assets, bool host) {
        char footer[64];
        std::snprintf(footer, sizeof footer, "%u / %u", unsigned(view.lobby.playlist.size()), unsigned(net::kMaxPlaylist));
        if (!beginPanelPopup("##mission_list", tr(Text::MissionList), footer, assets, 1050.0f, 760.0f)) return;
        scanMaps();
        const bool editable = host && !view.lobby.inMatch;
        auto missions = view.lobby.playlist.missions();
        bool changed = false;
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled("%s", tr(Text::ListHint));
        ImGui::PopTextWrapPos();
        const float buttons = 46.0f;
        const float height = std::max(60.0f, ImGui::GetContentRegionAvail().y - buttons);
        if (editable) {
            const float half = ImGui::GetContentRegionAvail().x * 0.46f;
            if (ImGui::BeginChild("##available", {half, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) {
                ImGui::TextUnformatted(tr(Text::AvailableMissions));
                ImGui::Separator();
                for (auto& picked : missionChoices(nullptr, true)) {
                    missions.push_back(std::move(picked));
                    changed = true;
                }
            }
            ImGui::EndChild();
            ImGui::SameLine();
        }
        if (ImGui::BeginChild("##order", {0, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) {
            ImGui::TextUnformatted(tr(Text::PlayOrder));
            ImGui::Separator();
            const auto shown = view.lobby.playlist.missions();
            for (std::size_t i = 0; i < shown.size() && !changed; ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (editable) {
                    ImGui::BeginDisabled(i == 0);
                    if (ImGui::ArrowButton("##up", ImGuiDir_Up)) {
                        std::swap(missions[i], missions[i - 1]);
                        changed = true;
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine(0, 3);
                    ImGui::BeginDisabled(i + 1 == shown.size());
                    if (ImGui::ArrowButton("##down", ImGuiDir_Down)) {
                        std::swap(missions[i], missions[i + 1]);
                        changed = true;
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine(0, 3);
                    if (ImGui::Button("X", {ImGui::GetFrameHeight(), 0})) {
                        missions.erase(missions.begin() + static_cast<std::ptrdiff_t>(i));
                        changed = true;
                    }
                    ImGui::SameLine();
                }
                ImGui::AlignTextToFramePadding();
                const bool current = view.lobby.inMatch && i == view.lobby.playlistIndex;
                const auto row = std::to_string(i + 1) + ". " + missionName(shown[i].level, shown[i].map);
                ImGui::TextColored(current ? kAmber : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", row.c_str());
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        if (editable) {
            ImGui::BeginDisabled(view.lobby.playlist.empty());
            if (nativeActionButton(tr(Text::ClearList), assets, {180, 38}, false)) {
                missions.clear();
                changed = true;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (nativeActionButton(tr(Text::Close), assets, {165, 38}, true) ||
            (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
            ImGui::CloseCurrentPopup();
        }
        if (changed && editable) setPlaylist(view, missions);
        endPanelPopup();
    }

    void lobbyMission(const net::SessionView& view, const GameAssets& assets, bool host, int count) {
        groupTitle(tr(Text::MissionUpper), &assets);
        auto mission = view.lobby.levelIndex;
        auto map = view.lobby.map;
        auto difficulty = static_cast<int>(view.lobby.difficulty);
        auto rules = view.lobby.rules;
        const auto& playlist = view.lobby.playlist;
        bool changed = false;
        if (!playlist.empty()) {
            scanMaps();
            ImGui::TextColored(kAmber, tr(Text::ListProgress), unsigned(view.lobby.playlistIndex + 1),
                               unsigned(playlist.size()));
            ImGui::PushTextWrapPos();
            ImGui::TextUnformatted(missionTitle(mission, map).c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::BeginDisabled(!host || view.lobby.inMatch);
        if (playlist.empty()) {
            ImGui::SetNextItemWidth(-1);
            changed = missionCombo("##mission", mission, map);
        }
        const auto& icon = assets.difficulty[difficulty];
        if (icon.view) {
            auto& draw = *ImGui::GetWindowDrawList();
            assets.beginPixelArt(draw);
            ImGui::Image(textureId(icon), {34, 34 * float(icon.height) / float(icon.width)});
            assets.endPixelArt(draw);
            ImGui::SameLine();
        }
        ImGui::SetNextItemWidth(-1);
        changed |= ImGui::Combo("##difficulty", &difficulty, translatedLabels(kDifficultyLabels).data(), static_cast<int>(kDifficultyLabels.size()));
        ImGui::EndDisabled();
        if (!host) mapDownload(view, assets);
        const auto listLabel = playlist.empty() ? std::string(tr(Text::MissionList))
            : formatText(Text::MissionListCount, unsigned(playlist.size()));
        if (nativeActionButton(listLabel.c_str(), assets, {-1, 36}, false) || std::exchange(openListPopup_, false)) {
            ImGui::OpenPopup("##mission_list");
        }
        missionListPopup(view, assets, host);
        // Its button sits in the bottom row, to leave this column room for the chat.
        if (std::exchange(openSettingsPopup_, false)) {
            ImGui::OpenPopup("##room_settings");
        }
        char footer[96];
        std::snprintf(footer, sizeof footer, tr(Text::RoomPort), unsigned(view.gamePort));
        if (beginPanelPopup("##room_settings", tr(Text::RoomSettings), footer, assets, 700.0f, 720.0f)) {
                ImGui::BeginDisabled(!host || view.lobby.inMatch);
                // The sliders give way to their labels: some languages need the room.
                const float labels = std::max(ImGui::CalcTextSize(tr(Text::MaxPlayers)).x,
                                              ImGui::CalcTextSize(tr(Text::RespawnDelay)).x);
                ImGui::PushItemWidth(-(labels + ImGui::GetStyle().ItemInnerSpacing.x));
                int seats = rules.maxPlayers;
                const auto minimum = std::max(2, count);
                if (ImGui::SliderInt(tr(Text::MaxPlayers), &seats, minimum, 8, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                    rules.maxPlayers = static_cast<std::uint8_t>(seats);
                    changed = true;
                }
                changed |= ImGui::Checkbox(tr(Text::FriendlyFire), &rules.friendlyFire);
                changed |= ImGui::Checkbox(tr(Text::DoomRespawn), &rules.doomRespawn);
                int delay = rules.respawnDelaySec;
                if (ImGui::SliderInt(tr(Text::RespawnDelay), &delay, 0, 60, tr(Text::Seconds), ImGuiSliderFlags_AlwaysClamp)) {
                    rules.respawnDelaySec = static_cast<std::uint8_t>(delay);
                    changed = true;
                }
                changed |= ImGui::Checkbox(tr(Text::WeaponStayHint), &rules.weaponStay);
                if (view.lobby.map.hoth) {
                    bool shared = true;
                    ImGui::BeginDisabled();
                    ImGui::Checkbox(tr(Text::SharedKeys), &shared);
                    ImGui::EndDisabled();
                } else {
                    changed |= ImGui::Checkbox(tr(Text::SharedKeys), &rules.sharedKeys);
                }
                changed |= ImGui::Checkbox(tr(Text::ShowCutscenes), &rules.cutscenes);
                ImGui::PopItemWidth();
                ImGui::EndDisabled();
                if (host) {
                    ImGui::Spacing();
                    ImGui::SetNextItemWidth(130);
                    if (ImGui::InputInt(tr(Text::NextRoomPort), &hostPort_, 0)) {
                        hostPort_ = std::clamp(hostPort_, 1, 65535);
                        config_.port = static_cast<std::uint16_t>(hostPort_);
                        saved();
                    }
                }
                ImGui::Spacing();
                const float btnW = 165.0f;
                ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - btnW) * 0.5f);
                if (nativeActionButton(tr(Text::Close), assets, {btnW, 38}, true) ||
                    (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
                    ImGui::CloseCurrentPopup();
                }
            endPanelPopup();
        }
        if (changed && host && !view.lobby.inMatch) {
            session_.updateLobbyConfig(rules, mission, static_cast<std::uint8_t>(difficulty), map, view.lobby.playlist);
            if (config_.rules != rules) {
                config_.rules = rules;
                saved();
            }
        }
        ImGui::Spacing();
        groupTitle(tr(Text::LobbyChat), &assets);
        lobbyChat(view);
    }

    void lobby(const net::SessionView& view, GameAssets& assets) {
        if (!view.connected() || view.localId >= net::kMaxPlayers) {
            ImGui::TextColored(kMutedGreen, "%s", view.mode == net::SessionMode::joining ? tr(Text::Connecting) : tr(Text::LobbyUnavailable));
            if (nativeActionButton(tr(Text::Back), assets, {150, 40}, false)) setScreen(OverlayScreen::MultiplayerHub);
            return;
        }
        const bool host = view.mode == net::SessionMode::hosting;
        const int count = static_cast<int>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
            [](const net::Slot& slot) { return slot.occupied; }));
        const auto& ownSlot = view.lobby.slots[view.localId];
        const auto avail = ImGui::GetContentRegionAvail();
        // The bottom row: the host's ready count and "force start" on the left, then three buttons sharing what is
        // left. Narrow windows shrink the buttons, and when they would get too small the host's status takes a line
        // of its own.
        const auto& style = ImGui::GetStyle();
        const bool hostStatus = host && !view.lobby.inMatch;
        const float statusWidth = !hostStatus ? 0.0f
            : ImGui::CalcTextSize(formatText(Text::ReadyCount, count, count).c_str()).x + style.ItemSpacing.x +
              ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(tr(Text::ForceStart)).x + 20.0f;
        const float primaryWidth = view.lobby.inMatch ? 245.0f : host ? 236.0f : 214.0f;
        const float buttonsNatural = primaryWidth + 2 * 188.0f;
        float buttonScale = std::min(1.0f, (avail.x - statusWidth - 2 * style.ItemSpacing.x) / buttonsNatural);
        const bool statusOwnLine = hostStatus && buttonScale < 0.62f;
        if (statusOwnLine) buttonScale = std::min(1.0f, (avail.x - 2 * style.ItemSpacing.x) / buttonsNatural);
        buttonScale = std::max(buttonScale, 0.3f);
        const float buttonsHeight = (view.lobby.inMatch ? 90.0f : 68.0f) +
                                    (statusOwnLine ? ImGui::GetFrameHeightWithSpacing() : 0.0f);
        const float gap = 14.0f;
        const float width = (avail.x - 2 * gap) / 3.0f;
        const float height = std::max(140.0f, avail.y - buttonsHeight);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.000f, 0.088f, 0.000f, 0.85f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16, 14});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10, 8});
        if (ImGui::BeginChild(tr(Text::Players), {width, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyRoster(view, assets, host);
        ImGui::EndChild();
        ImGui::SameLine(0.0f, gap);
        if (ImGui::BeginChild(tr(Text::Profile), {width, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyProfile(view, assets);
        ImGui::EndChild();
        ImGui::SameLine(0.0f, gap);
        if (ImGui::BeginChild(tr(Text::MissionAndChat), {0, height}, ImGuiChildFlags_Borders, ImGuiWindowFlags_NavFlattened)) lobbyMission(view, assets, host, count);
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::Dummy({0, 6});
        if (view.lobby.inMatch) {
            ImGui::TextColored(kAmber, tr(Text::GameInProgress),
                               missionTitle(view.lobby.levelIndex, view.lobby.map).c_str());
            ImGui::BeginDisabled(missingMap(view.lobby).has_value());
            if (nativeActionButton(view.matchJoined ? tr(Text::ResumeGame) : tr(Text::JoinMatch), assets, {primaryWidth * buttonScale, 42}, true)) {
                if (view.matchJoined) setScreen(OverlayScreen::None);
                else session_.joinMatch();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else if (host) {
            const auto ready = 1 + std::count_if(view.lobby.slots.begin() + 1, view.lobby.slots.end(),
                [](const net::Slot& slot) { return slot.occupied && slot.lobbyReady; });
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ready == count ? kGreen : kAmber, tr(Text::ReadyCount), static_cast<int>(ready), count);
            ImGui::SameLine();
            ImGui::BeginDisabled(ready == count);
            ImGui::Checkbox(tr(Text::ForceStart), &forceStart_);
            ImGui::EndDisabled();
            if (!statusOwnLine) ImGui::SameLine(0.0f, 20.0f);
            ImGui::BeginDisabled(ready != count && !forceStart_);
            if (nativeActionButton(tr(Text::StartGame), assets, {primaryWidth * buttonScale, 42}, true)) session_.startMatch(forceStart_);
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else {
            ImGui::BeginDisabled(!ownSlot.lobbyReady && missingMap(view.lobby).has_value());
            if (nativeActionButton(ownSlot.lobbyReady ? tr(Text::Unready) : tr(Text::Ready), assets, {primaryWidth * buttonScale, 42}, true)) {
                session_.setLobbyReady(!ownSlot.lobbyReady);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (nativeActionButton(host ? tr(Text::CloseLobby) : tr(Text::LeaveLobby), assets, {188 * buttonScale, 42}, false)) {
            session_.disconnect(host ? english(Text::HostClosedLobby) : english(Text::LeftSession));
            setScreen(host ? OverlayScreen::MultiplayerHub : OverlayScreen::ServerBrowser);
        }
        ImGui::SameLine();
        if (nativeActionButton(tr(Text::RoomSettings), assets, {188 * buttonScale, 42}, false)) openSettingsPopup_ = true;
    }

    void drawBottomLegend(ImDrawList& draw, ImVec2 vpPos, ImVec2 vpSize, float scale, const GameAssets& assets) {
        // Exact KEX bottom bar height (40 / 444.444458 = 9.0% of viewport height) & color (0xA0000000).
        const float barH = vpSize.y * kNativeLegendRatio;
        const float barY = vpPos.y + vpSize.y - barH;
        draw.AddRectFilled({vpPos.x, barY}, {vpPos.x + vpSize.x, vpPos.y + vpSize.y}, kNativeLegendBg);

        ImFont* labelFont = assets.legendFont ? assets.legendFont : (assets.button ? assets.button : ImGui::GetFont());
        const float labelSz = (assets.legendFont ? assets.legendFont->FontSize : 30.0f) * scale;
        const float cy = barY + barH * 0.5f;
        const bool pad = padActive_.load();
        const float iconSize = (pad ? 64.0f : 80.0f) * scale;
        float x = vpPos.x + 8.0f * scale;

        auto drawPrompt = [&](const GameTexture& icon, const char* fallback, const char* label) {
            if (icon.view) {
                draw.AddImage(textureId(icon), {x, cy - iconSize * 0.5f}, {x + iconSize, cy + iconSize * 0.5f});
                x += iconSize + (pad ? 8.0f : 0.0f) * scale;
            } else {
                const auto ts = labelFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, fallback);
                drawShadowText(draw, labelFont, labelSz, {x, cy - ts.y * 0.5f}, kNativeWhite, fallback);
                x += ts.x + 10.0f * scale;
            }
            const auto lts = labelFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, label);
            drawShadowText(draw, labelFont, labelSz, {x, cy - lts.y * 0.5f}, kNativeWhite, label, 2.0f * scale);
            x += lts.x + 24.0f * scale;
        };
        drawPrompt(pad ? assets.padA : assets.keyEnter, pad ? "A" : tr(Text::Enter), tr(Text::Select));
        drawPrompt(pad ? assets.padB : assets.keyEscape, pad ? "B" : tr(Text::Escape), tr(Text::Back));

        // The title image already contains the copyright line in the middle.
        const char* agentName = name_[0] ? name_ : "Kyle Katarn";
        float rx = vpPos.x + vpSize.x - 20.0f * scale;
        if (const auto& crest = assets.rebelCursor.front(); crest.view) {
            const float isz = 64.0f * scale;
            rx -= isz;
            draw.AddImage(textureId(crest), {rx, cy - isz * 0.5f}, {rx + isz, cy + isz * 0.5f});
            rx -= 12.0f * scale;
        }
        const float nameWidth = labelFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, agentName).x;
        const float available = rx - std::max(x, vpPos.x + vpSize.x * 0.5f + 165.0f * scale);
        if (available > 0) {
            const float fit = std::min(1.0f, available / std::max(1.0f, nameWidth));
            drawShadowText(draw, labelFont, labelSz * fit, {rx - nameWidth * fit, cy - labelSz * fit * 0.5f},
                           kNativeWhite, agentName, 2.0f * scale);
        }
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
        if (ImGui::Begin("##multiplayer", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            const auto p = viewport->Pos;
            const auto size = viewport->Size;
            const float scale = size.y / 1080.0f;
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
            const auto frame = screenPanel(*viewport, isHub);
            const ImVec2 innerMin = frame.innerMin(), innerMax = frame.innerMax();

            // Centered bold white screen title matching the native main menu (y=84..146 at 1080p)
            // with KEX's cos(2*PI*t) transition dip from 140177a70.c.
            const char* screenTitle = screen == OverlayScreen::Lobby ? tr(Text::MultiplayerLobby)
                                    : screen == OverlayScreen::ServerBrowser ? tr(Text::JoinGame)
                                    : tr(Text::Multiplayer);
            ImFont* tFont = assets.titleFont ? assets.titleFont : (assets.heading ? assets.heading : ImGui::GetFont());
            const float tSize = (assets.titleFont ? assets.titleFont->FontSize : 70.0f) * scale;
            const auto tts = tFont->CalcTextSizeA(tSize, FLT_MAX, 0.0f, screenTitle);
            float titleOffsetY = 0.0f;
            if (transFrac >= 0.0f) {
                titleOffsetY = -(1.0f - std::cos(transFrac * 2.0f * std::numbers::pi_v<float>)) * 36.0f * scale;
            }
            drawMenuText(draw, tFont, tSize, p.x + (size.x - tts.x) * 0.5f, p.y + 135.4f * scale + titleOffsetY,
                         kNativeWhite, screenTitle, {3.0f * scale, 3.6f * scale});

            // Metallic datapad frame with authentic phosphor-green screen interior.
            drawPanelFrame(draw, assets, frame);

            // Top recessed metallic header hint bar & bottom metallic footer status bar.
            const char* topHint = isHub ? hubHint(view)
                                : screen == OverlayScreen::ServerBrowser
                                    ? tr(Text::BrowseHelp)
                                : view.lobby.inMatch
                                    ? tr(Text::DropInHelp)
                                    : tr(Text::LobbyHelp);
            char footerBuf[160];
            const char* agentName = name_[0] ? name_ : "Kyle Katarn";
            if (screen == OverlayScreen::Lobby && view.connected()) {
                const int occupied = static_cast<int>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
                    [](const net::Slot& s) { return s.occupied; }));
                std::snprintf(footerBuf, sizeof(footerBuf), tr(Text::AgentRoomStatus),
                              agentName, occupied, unsigned(view.lobby.rules.maxPlayers), unsigned(view.gamePort));
            } else if (screen == OverlayScreen::ServerBrowser) {
                std::snprintf(footerBuf, sizeof(footerBuf), tr(Text::AgentBrowserStatus),
                              agentName, static_cast<unsigned>(view.games.size()));
            } else {
                std::snprintf(footerBuf, sizeof(footerBuf), tr(Text::AgentStatus), agentName);
            }

            drawPanelBars(draw, assets, frame, topHint, footerBuf);

            const ImVec2 innerSz{innerMax.x - innerMin.x, innerMax.y - innerMin.y};
            const ImVec2 pad = isHub ? ImVec2{0.0f, 0.0f} : ImVec2{18.0f * scale, 12.0f * scale};

            ImGui::SetCursorScreenPos({innerMin.x + pad.x, innerMin.y + pad.y});
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            if (ImGui::BeginChild("##datapad_screen", {innerSz.x - 2 * pad.x, innerSz.y - 2 * pad.y},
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

            drawBottomLegend(draw, p, size, scale, assets);

            // Keyboard Esc navigation when no text field or modal popup is active.
            if (!ImGui::GetIO().WantTextInput && backPressed()) {
                if (screen == OverlayScreen::MultiplayerHub) setScreen(OverlayScreen::None);
                else if (screen == OverlayScreen::ServerBrowser) {
                    if (view.mode == net::SessionMode::joining) session_.stop();
                    setScreen(OverlayScreen::MultiplayerHub);
                } else if (screen == OverlayScreen::Lobby) {
                    // Back resumes a joined mission. Otherwise leave the room before
                    // showing the host/join options, even for a pending drop-in.
                    hubSelected_ = 0;
                    if (view.lobby.inMatch && view.matchJoined) {
                        setScreen(OverlayScreen::None);
                    } else {
                        session_.stop();
                        setScreen(OverlayScreen::MultiplayerHub);
                    }
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
    }

    static std::string chatName(const net::SessionChatLine& line) {
        if (!line.name.empty()) return line.name;
        return formatText(Text::PlayerNumber, std::to_string(line.senderId).c_str());
    }

    static void chatLine(const net::SessionChatLine& line) {
        ImGui::TextColored(color(line.color), "%s:", chatName(line).c_str());
        ImGui::SameLine(0, 6);
        ImGui::TextWrapped("%s", line.text.c_str());
    }

    static void chatLineOverlay(const net::SessionChatLine& line, float maxWidth) {
        auto& draw = *ImGui::GetWindowDrawList();
        auto* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        const auto pos = ImGui::GetCursorScreenPos();
        const std::string prefix = chatName(line) + ": ";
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

    // Drawn like the game's own HUD messages: its orange bitmap font straight over the view, no panel.
    // A cutscene is skipped once everyone watching it has asked to.
    void updateCutsceneVote(const net::SessionView& view, game::IEngineBridge::Cutscene cutscene, bool enter) {
        auto& engine = const_cast<game::IEngineBridge&>(engine_);
        engine.setCutsceneVoting(view.connected());
        if (!view.connected()) {
            cutsceneId_ = 0;
            return;
        }
        const auto now = net::monotonicMilliseconds();
        const bool skip = cutscene.id && (enter || cutscene.skipRequested ||
                                          (cutscene.id == cutsceneId_ && cutsceneSkip_));
        if (cutscene.id != cutsceneId_) cutsceneSince_ = now;
        // Send changes at once, and again while the lobby disagrees: a message that crosses
        // a level change is dropped.
        const bool changed = cutscene.id != cutsceneId_ || skip != cutsceneSkip_;
        const bool stale = view.localId < net::kMaxPlayers &&
            (view.lobby.slots[view.localId].cutscene != cutscene.id ||
             view.lobby.slots[view.localId].skipCutscene != skip);
        if (changed || (stale && now >= cutsceneResend_)) {
            if (session_.setCutscene(cutscene.id, skip)) {
                cutsceneId_ = cutscene.id;
                cutsceneSkip_ = skip;
                cutsceneResend_ = now + 500;
            }
        }
        // Wait a moment so that players still loading the same cutscene are counted.
        if (!skip || now - cutsceneSince_ < 1500 || view.localId >= net::kMaxPlayers) return;
        const auto& own = view.lobby.slots[view.localId];
        const auto tally = net::skipTally(view.lobby, cutscene.id);
        if (own.cutscene == cutscene.id && own.skipCutscene && tally.ready == tally.watching) engine.skipCutscene();
    }

    // Bottom right: the turning Alliance crest and how many want to skip.
    // The host went quiet (the guest waits, frozen) or is gone (back to the menu in a moment).
    // Drawn in the game's own HUD glyphs straight over the frozen view, like its messages:
    // no panel of our own.
    void networkNotice(const net::SessionView& view, const game::LocalPlayerSnapshot& local, const GameAssets& assets) {
        const auto leavingIn = manager_.hostLostMenuInMs();
        const bool stalled = view.hostStalled() && view.matchJoined && local.loaded;
        if (!leavingIn && !stalled) return;
        std::string title, detail;
        if (leavingIn) {
            const bool closed = view.statusKey == Text::SessionClosed || view.statusKey == Text::HostClosedLobby;
            title = closed ? tr(Text::NetHostClosed) : view.statusKey == Text::HostTimeout ? tr(Text::NetHostLost)
                                                                                           : view.localizedStatus();
            detail = tr(Text::NetBackToMenu);
        } else {
            const auto left = (net::kPeerTimeoutMs - std::min<std::uint64_t>(view.hostSilentMs, net::kPeerTimeoutMs) + 999) / 1000;
            title = tr(Text::NetHostLost);
            detail = formatText(Text::NetReconnecting, std::to_string(left).c_str());
        }
        const auto* vp = ImGui::GetMainViewport();
        auto& draw = *ImGui::GetForegroundDrawList();
        const auto& font = assets.hudFont;
        // The HUD is a 320x200 screen stretched to the window; the font has two texels per HUD pixel.
        const float pixelY = vp->Size.y / 200.0f;
        float y = vp->Pos.y + vp->Size.y * 0.38f;
        const auto line = [&](const std::string& text, float size, std::uint32_t tint) {
            if (!font.valid()) {
                ImFont* fallback = assets.body ? assets.body : ImGui::GetFont();
                float pixels = pixelY * 4.5f * size;
                const float fit = vp->Size.x * 0.9f / std::max(1.0f, fallback->CalcTextSizeA(pixels, FLT_MAX, 0.0f, text.c_str()).x);
                if (fit < 1.0f) pixels *= fit;
                const float width = fallback->CalcTextSizeA(pixels, FLT_MAX, 0.0f, text.c_str()).x;
                drawShadowText(draw, fallback, pixels, {vp->Pos.x + (vp->Size.x - width) * 0.5f, y}, tint,
                               text.c_str(), pixelY * 0.5f);
                y += pixels;
                return;
            }
            float sy = pixelY * 0.5f * size, sx = sy / 1.2f;
            const float fit = vp->Size.x * 0.9f / std::max(1.0f, font.width(text) * sx);
            if (fit < 1.0f) { sx *= fit; sy *= fit; }
            const float x = vp->Pos.x + (vp->Size.x - font.width(text) * sx) * 0.5f;
            const float shadow = pixelY * 0.5f * size;
            font.draw(draw, text, x + shadow, y + shadow, sx, sy, IM_COL32(0, 0, 0, tint >> IM_COL32_A_SHIFT));
            font.draw(draw, text, x, y, sx, sy, tint);
            y += HudFont::kHeight * sy * 0.9f;
        };
        line(title, 1.25f, kNativeWhite);
        y += 2.0f * pixelY;
        line(detail, 0.85f, IM_COL32(255, 240, 210, 255));
    }

    void cutsceneSkipCounter(const net::SessionView& view, std::uint16_t cutscene, const GameAssets& assets) {
        const auto tally = net::skipTally(view.lobby, cutscene);
        if (!tally.watching) return;
        const auto* vp = ImGui::GetMainViewport();
        auto& draw = *ImGui::GetForegroundDrawList();
        const float scale = vp->Size.y / 720.0f;
        ImFont* font = assets.heading ? assets.heading : ImGui::GetFont();
        const float size = 30.0f * scale, icon = 42.0f * scale, margin = 24.0f * scale, gap = 10.0f * scale;
        char text[16];
        std::snprintf(text, sizeof text, "%d/%d", tally.ready, tally.watching);
        const auto extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const float right = vp->Pos.x + vp->Size.x - margin, centre = vp->Pos.y + vp->Size.y - margin - icon * 0.5f;
        const float left = right - extent.x - gap - icon;
        if (const auto* crest = rebelIcon(assets, false)) {
            draw.AddImage(textureId(*crest), {left, centre - icon * 0.5f}, {left + icon, centre + icon * 0.5f});
        }
        drawShadowText(draw, font, size, {right - extent.x, centre - extent.y * 0.5f}, kNativeWhite, text, 2.0f * scale);
    }

    void missionCompleteBanner(const net::SessionView& view, const GameAssets& assets) {
        const auto& font = assets.hudFont;
        const auto* vp = ImGui::GetMainViewport();
        auto& draw = *ImGui::GetBackgroundDrawList();
        // The HUD is a 320x200 screen stretched to 4:3; the font has two texels per HUD pixel.
        const float pixelY = vp->Size.y / 200.0f;
        // Keep the native top-left HUD message lane clear on every aspect ratio.
        float y = vp->Pos.y + 17.0f * pixelY;
        const auto line = [&](const std::string& text, float size, std::uint32_t tint) {
            if (!font.valid()) {
                ImFont* fallback = assets.body ? assets.body : ImGui::GetFont();
                float pixels = pixelY * 4.5f * size;
                const float width = fallback->CalcTextSizeA(pixels, FLT_MAX, 0.0f, text.c_str()).x;
                pixels *= std::min(1.0f, vp->Size.x * 0.96f / std::max(1.0f, width));
                const float fitted = fallback->CalcTextSizeA(pixels, FLT_MAX, 0.0f, text.c_str()).x;
                const ImVec2 pos{vp->Pos.x + (vp->Size.x - fitted) * 0.5f, y};
                drawShadowText(draw, fallback, pixels, pos, IM_COL32(235, 171, 0, tint >> IM_COL32_A_SHIFT),
                               text.c_str(), pixelY * 0.5f);
                y += pixels;
                return;
            }
            float sy = pixelY * 0.5f * size, sx = sy / 1.2f;
            const float fit = vp->Size.x * 0.96f / std::max(1.0f, font.width(text) * sx);
            if (fit < 1.0f) { sx *= fit; sy *= fit; }
            const float x = vp->Pos.x + (vp->Size.x - font.width(text) * sx) * 0.5f;
            const float shadow = pixelY * 0.5f * size;
            font.draw(draw, text, x + shadow, y + shadow, sx, sy, IM_COL32(0, 0, 0, tint >> IM_COL32_A_SHIFT));
            font.draw(draw, text, x, y, sx, sy, tint);
            y += HudFont::kHeight * sy * 0.82f;
        };
        constexpr auto kBright = IM_COL32(255, 255, 255, 255);
        constexpr auto kDim = IM_COL32(170, 170, 170, 255);

        int total = 0, readyCount = 0;
        for (const auto& slot : view.lobby.slots) {
            if (!slot.occupied) continue;
            ++total;
            if (slot.lobbyReady) ++readyCount;
        }
        const bool ownReady = view.localId < net::kMaxPlayers && view.lobby.slots[view.localId].lobbyReady;
        const auto next = net::nextMission(view.lobby);

        line(tr(Text::MissionComplete), 2.0f, kBright);
        y += 3.0f * pixelY;
        const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
        line(ownReady ? tr(Text::VoteWaiting) : tr(padActive_.load() ? Text::VotePromptPad : Text::VotePrompt), 1.0f,
             ownReady ? kBright : IM_COL32(255, 255, 255, 150 + static_cast<int>(105.0f * pulse)));
        y += 3.0f * pixelY;
        for (const auto& slot : view.lobby.slots) {
            if (!slot.occupied) continue;
            line(slot.identity.name + " - " + tr(slot.lobbyReady ? Text::ReadyUpper : Text::WaitingUpper), 0.75f,
                 slot.lobbyReady ? kBright : kDim);
        }
        y += 3.0f * pixelY;
        if (view.lobby.advanceCountdownSec > 0) {
            line(formatText(next ? Text::VoteNextCountdown : Text::VoteLobbyCountdown,
                            unsigned(view.lobby.advanceCountdownSec)), 1.0f, kBright);
        } else if (next) {
            line(formatText(Text::VoteNextReady, readyCount, total, missionName(next->level, next->map).c_str()),
                 0.75f, kBright);
        } else {
            line(formatText(Text::VoteLobbyReady, readyCount, total), 0.75f, kBright);
        }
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
        if (ImGui::Begin("##in_game_chat", nullptr, flags)) {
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
                const bool submit = ImGui::InputTextWithHint("##chat", tr(Text::GameChatHint),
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
        ImGui::SeparatorText(tr(Text::EngineHooks));
        for (const auto& hook : engine_.hookStatus()) {
            ImGui::TextColored(hook.resolved ? kCyan : kAmber, "%s",
                               hook.title == Text::None ? hook.name.c_str() : tr(hook.title));
            ImGui::SameLine();
            ImGui::TextDisabled(tr(hook.detail), hook.resolvedCount, hook.totalCount);
        }
        if (local.loaded) {
            const auto& p = local.player.pos;
            ImGui::Text(tr(Text::LevelAndSector), unsigned(local.levelIndex),
                        local.player.sectorId, p.x / 65536.0, p.y / 65536.0, p.z / 65536.0);
        } else {
            ImGui::TextDisabled(tr(Text::NoLocalPlayer));
        }
        ImGui::SeparatorText(tr(Text::Network));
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
        ImGui::Text(tr(Text::Traffic), packetsOut_,
                    static_cast<unsigned long long>(view.traffic.bytesSent), packetsIn_,
                    static_cast<unsigned long long>(view.traffic.bytesReceived));
        ImGui::Text(tr(Text::Retries),
                    static_cast<unsigned long long>(view.traffic.retransmissions), loss_,
                    static_cast<unsigned long long>(view.traffic.dropped));
        ImGui::SeparatorText(tr(Text::Log));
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
        if (ImGui::Begin("##quick_menu", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar)) {
            const auto pos = ImGui::GetWindowPos();
            const auto sz = ImGui::GetWindowSize();
            auto& draw = *ImGui::GetWindowDrawList();
            const auto frame = popupPanel(pos, sz, sc);
            drawPanelFrame(draw, assets, frame);
            drawPanelBars(draw, assets, frame, tr(Text::QuickMenu),
                          tr(padActive_.load() ? Text::QuickMenuHelpPad : Text::QuickMenuHelp));
            const ImVec2 innerPos = frame.innerMin(), innerEnd = frame.innerMax();
            ImGui::SetCursorScreenPos(innerPos);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, {0, 0, 0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {8, 6});
            if (ImGui::BeginChild("##quick_inner", {innerEnd.x - innerPos.x, innerEnd.y - innerPos.y},
                                  ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened)) {
                if (!view.status.empty()) ImGui::TextColored(kCyan, "%s", view.localizedStatus().c_str());
                const bool host = view.mode == net::SessionMode::hosting;
                if (view.connected()) {
                    if (host && view.lobby.inMatch && nativeActionButton(tr(Text::ReturnEveryone), assets, {220, 34}, true)) {
                        session_.returnToLobby();
                    }
                    if (host && view.lobby.inMatch) ImGui::SameLine();
                    if (nativeActionButton(tr(Text::OpenLobby), assets, {136, 34}, false)) setScreen(OverlayScreen::Lobby);
                } else if (nativeActionButton(tr(Text::MultiplayerLan), assets, {195, 34}, true)) {
                    setScreen(OverlayScreen::MultiplayerHub);
                }
                ImGui::SameLine();
                if (nativeActionButton(tr(Text::Close), assets, {110, 34}, false)) closeRequested = true;
                ImGui::Spacing();
                if (ImGui::BeginTabBar("coop")) {
                    auto tabFlag = [&](int idx) -> ImGuiTabItemFlags {
                        return requestedTab_ == idx ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
                    };
                    if (ImGui::BeginTabItem(tr(Text::Settings), nullptr, tabFlag(0))) { hostTab(view, local); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem(tr(Text::LanNetwork), nullptr, tabFlag(1))) { browser(view, assets, true); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem(tr(Text::PlayersAndChat), nullptr, tabFlag(2))) { sessionTab(view, local); ImGui::EndTabItem(); }
                    if (ImGui::BeginTabItem(tr(Text::Diagnostics), nullptr, tabFlag(3))) { debugTab(view, local); ImGui::EndTabItem(); }
                    requestedTab_ = -1;
                    ImGui::EndTabBar();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if (!ImGui::GetIO().WantTextInput && backPressed()) closeRequested = true;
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
    static inline SdlGetControllerAxis realSdlGetAxis_{};
    // Controller. The first group belongs to the SDL thread, the second to the one that draws.
    std::array<SdlEvent, 32> padHeld_{};          // presses the game saw and has not seen released
    std::uint32_t padDown_{}, padEaten_{};        // physically held; kept from the game, so keep the release too
    std::optional<SdlEvent> padPendingStick_, padReplay_;
    ThreadQueue<SdlPadEvent> pad_{256};
    std::uint32_t padButtons_{};
    std::array<std::int16_t, 4> padAxis_{};
    std::array<bool, 4> padStick_{};
    bool backBlocked_{};
    std::atomic_bool padActive_{}, padVoteEligible_{};
    void* virtualPad_{}; // QA only
    std::vector<void*> sdlHooked_;
    std::array<SdlKeyboardEvent, 512> sdlPressedKeys_{};
    void* sdlGrabWindow_{};
    std::atomic<int> sdlWantRelative_{0}, sdlWantGrab_{0}, sdlWantCursor_{1};
    bool sdlLastVisible_{false};
    MapLibrary& maps_;
    CharacterLibrary& characters_;
    bool openCharacterList_{};
    char characterFilter_[48]{};
    std::vector<CharacterEntry> characterList_; // the installed extra characters, refreshed with the maps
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
    bool wasChatOpen_{}, forceChat_{}, wasInMatch_{}, wasMatchJoined_{}, wasConnected_{}, fallbackHovered_{}, showMenuFallback_{}, forceStart_{}, lobbyPending_{}, endingExpected_{};
    std::uint16_t cutsceneId_{};
    bool cutsceneSkip_{};
    std::uint64_t cutsceneSince_{}, cutsceneResend_{};
    bool profilePending_{};
    std::uint64_t nextProfileAt_{};
    std::uint64_t uiEpoch_{};
    unsigned previewDirection_{}, previewPose_{};
    float previewDrag_{};
    double previewStarted_{};
    char chatInput_[net::kMaxChat + 1]{};
    std::thread companionThread_;
    std::filesystem::path controlPath_, pendingCapturePath_;
    unsigned captureCounter_{}, captureFrames_{};
    int requestedTab_{-1};
    std::uint32_t selectedEpoch_{};
    std::uint8_t selectedLevel_{};
    net::MapRef selectedCustom_;
    bool openListPopup_{}, openSettingsPopup_{};
    bool installed_{}, platformReady_{}, rendererReady_{};
    VtableTargets targets_;
    unsigned resizeCount_{};
    char name_[net::kMaxName + 1]{}, address_[254]{}, chat_[net::kMaxChat + 1]{};
    int hostPort_{}, joinPort_{};
    ImVec4 tint_;
    Text connectError_{Text::None};
    std::uint64_t trafficAt_{}, trafficEpoch_{};
    net::TransportStats lastTraffic_;
    double packetsIn_{}, packetsOut_{}, loss_{};
};

Overlay::Overlay(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
                 MapLibrary& maps, CharacterLibrary& characters, std::filesystem::path configPath)
    : impl_(std::make_unique<Impl>(session, manager, engine, maps, characters, std::move(configPath))) {}

Overlay::~Overlay() = default;
bool Overlay::install() { return impl_->install(); }
void Overlay::openMultiplayer() { impl_->openMultiplayer(); }
void Overlay::setNativeMultiplayerAvailable(bool available) { impl_->setNativeMultiplayerAvailable(available); }
void Overlay::shutdown() { impl_->shutdown(); }
} // namespace df::ui
