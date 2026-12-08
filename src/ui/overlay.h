#pragma once

#include <filesystem>
#include <memory>

namespace df { class MapLibrary; }
namespace df::game { class CoopManager; class IEngineBridge; }
namespace df::net { class CoopSession; }

namespace df::ui {
enum class OverlayScreen { None, MultiplayerHub, ServerBrowser, Lobby, QuickMenu };
class Overlay {
public:
    Overlay(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
            MapLibrary& maps, std::filesystem::path configPath);
    ~Overlay();
    bool install();
    void shutdown();
    void openMultiplayer();
    void setNativeMultiplayerAvailable(bool available);
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace df::ui
