#pragma once

#include <filesystem>
#include <memory>

namespace df::game { class CoopManager; class IEngineBridge; }
namespace df::net { class CoopSession; }

namespace df::ui {
class Overlay {
public:
    Overlay(net::CoopSession& session, game::CoopManager& manager, const game::IEngineBridge& engine,
            std::filesystem::path configPath);
    ~Overlay();
    bool install();
    void shutdown();
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace df::ui
