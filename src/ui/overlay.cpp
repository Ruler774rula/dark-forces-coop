#include "ui/overlay.h"

#include "common/config.h"
#include "common/logger.h"
#include "common/thread_queue.h"
#include "game/coop_manager.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <MinHook.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <map>
#include <utility>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace df::ui {
namespace {
using Microsoft::WRL::ComPtr;
using Present = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Resize = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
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
        return true;
    }

    void shutdown() {
        rendering_.store(false, std::memory_order_release);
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
    static HRESULT STDMETHODCALLTYPE onPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
        auto* self = active_.load(std::memory_order_acquire);
        if (self && self->rendering_.load(std::memory_order_acquire) && !(flags & DXGI_PRESENT_TEST)) {
            self->draw(chain);
        }
        const auto result = realPresent_(chain, sync, flags);
        if (self && (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET)) {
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
            const bool keyboard = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_IME_COMPOSITION;
            const bool mouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
                               msg == WM_MOUSELEAVE || msg == WM_NCMOUSELEAVE;
            if (keyboard || mouse || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
                msg == WM_INPUTLANGCHANGE || msg == WM_DEVICECHANGE || msg == WM_CAPTURECHANGED) {
                self->messages_.push({window, msg, w, l});
            }
            if (self->visible_.load() && ((keyboard && self->captureKeyboard_.load()) ||
                (mouse && self->captureMouse_.load()))) {
                return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP || msg == WM_XBUTTONDBLCLK ? TRUE : 0;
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
        const auto visible = visible_.load();
        for (const auto& event : messages_.drain()) {
            if (event.window == desc.OutputWindow) {
                ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.wParam, event.lParam);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        const auto view = session_.view();
        const auto local = manager_.local();
        if (view.connected() && local.loaded && view.level.levelIndex == local.levelIndex &&
            std::any_of(view.lobby.slots.begin(), view.lobby.slots.end(), [&](const net::Slot& slot) {
                return slot.occupied && slot.incarnation != view.lobby.slots[view.localId].incarnation;
            })) hud(view);
        if (visible) menu(view, local);
        auto& io = ImGui::GetIO();
        captureMouse_ = visible && io.WantCaptureMouse;
        captureKeyboard_ = visible && io.WantCaptureKeyboard;
        ImGui::Render();

        const auto* drawData = ImGui::GetDrawData();
        if (drawData->TotalVtxCount == 0) return;

        ID3D11RenderTargetView* saved[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ComPtr<ID3D11DepthStencilView> depth;
        context_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, depth.GetAddressOf());
        auto* target = target_.Get();
        context_->OMSetRenderTargets(1, &target, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        context_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, depth.Get());
        for (auto* viewTarget : saved) if (viewTarget) viewTarget->Release();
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

    void sessionTab(const net::SessionView& view) {
        const bool host = view.mode == net::SessionMode::hosting;
        if (!view.connected()) {
            ImGui::TextDisabled("Join or host a lobby to see the roster and chat.");
            return;
        }
        ImGui::TextColored(kAmber, "%s", view.level.levelName.c_str());
        if (host) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Sync level")) session_.changeLevel(view.level.levelIndex, view.level.difficulty);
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
                if (ImGui::BeginTabItem("Host")) { hostTab(view, local); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Join LAN")) { joinTab(view); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Session & Chat")) { sessionTab(view); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Debug")) { debugTab(view, local); ImGui::EndTabItem(); }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
        if (!show) visible_ = false;
    }

    void hud(const net::SessionView& view) {
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({viewport->WorkPos.x + viewport->WorkSize.x - 16, viewport->WorkPos.y + 16},
                                ImGuiCond_Always, {1, 0});
        ImGui::SetNextWindowBgAlpha(0.75f);
        constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##coop-hud", nullptr, flags)) {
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
    std::atomic_bool rendering_{}, visible_{}, captureMouse_{}, captureKeyboard_{};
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
