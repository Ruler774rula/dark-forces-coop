#include "game/engine_interface.h"

#include "common/logger.h"
#include "common/pattern_scanner.h"

#include <MinHook.h>

#if __has_include("../sdk/df_offsets.h")
#include "../sdk/df_offsets.h"
#define DF_HAS_OFFSET_SDK 1
#else
#define DF_HAS_OFFSET_SDK 0
#endif
#if __has_include("../sdk/df_types.h")
#include "../sdk/df_types.h"
#endif

namespace df::game {
namespace {
struct HookBinding {
    std::string_view name, pattern;
    void* detour{};
    void** original{};
};

class EngineBridge final : public IEngineBridge {
public:
    EngineBridge(GameTick onTick, void* context) : onTick_(onTick), context_(context) {}

    bool installHooks() override {
        // A signature can be resolved before its detour and data conversions are
        // implemented. Hook only after the wrapper's ABI and call thread are known.
#if DF_HAS_OFFSET_SDK
        constexpr HookBinding bindings[] = {
            {"Jedi main tick", sdk::pat::PlayerUpdateMovement.ida},
            {"Local player and level lifecycle", sdk::pat::LevelLoad.ida},
            {"Remote SecObject lifecycle", sdk::pat::ObjectAllocate.ida},
            {"INF and elevator synchronization", sdk::pat::SectorSendMessage.ida},
            {"Item, key, and goal events", sdk::pat::MissionGoalComplete.ida},
            {"Enemy AI, snapshots, and damage", sdk::pat::ActorDamageFunc.ida},
            {"Projectile and explosion events", sdk::pat::ProjectileCreate.ida},
            {"Friendly fire and respawn", sdk::pat::PlayerApplyDamage.ida},
        };
#else
        constexpr HookBinding bindings[] = {
            {"Jedi main tick", {}},
            {"Local player and level lifecycle", {}},
            {"Remote SecObject lifecycle", {}},
            {"INF and elevator synchronization", {}},
            {"Item, key, and goal events", {}},
            {"Enemy AI, snapshots, and damage", {}},
            {"Projectile and explosion events", {}},
            {"Friendly fire and respawn", {}},
        };
#endif
        const auto scanner = PatternScanner::mainText();
        for (const auto& binding : bindings) {
            HookStatus status{std::string(binding.name), false, "Verified SDK offsets pending"};
            if (!binding.pattern.empty()) {
                const auto* target = scanner.findUnique(binding.pattern);
                status.detail = target ? "Signature resolved, detour pending" : "Signature missing or ambiguous";
                if (target && binding.detour && binding.original) {
                    status.detail = "MinHook install failed";
                    auto* address = const_cast<std::byte*>(target);
                    if (MH_CreateHook(address, binding.detour, binding.original) == MH_OK) {
                        if (MH_EnableHook(address) == MH_OK) {
                            installed_.push_back(address);
                            status.resolved = true;
                            status.detail = "Installed";
                        } else {
                            MH_RemoveHook(address);
                        }
                    }
                }
            }
            status_.push_back(std::move(status));
        }
        if (installed_.empty()) Logger::instance().write(LogLevel::info, "Jedi engine bindings are stubbed");
        return !installed_.empty();
    }

    void uninstallHooks() override {
        for (auto* address : installed_) {
            MH_DisableHook(address);
        }
        // A disabled detour can still be returning through its trampoline.
        installed_.clear();
    }

    std::vector<HookStatus> hookStatus() const override { return status_; }
    LocalPlayerSnapshot localPlayer() const override { return {}; }
    std::vector<EngineEvent> drainLocalEvents() override { return {}; }
    bool loadLevel(std::uint8_t, std::uint8_t) override { return false; }
    EntityHandle spawnRemote(const RemotePlayerVisual&) override { return 0; }
    void updateRemote(EntityHandle, const RemotePlayerVisual&) override {}
    void despawnRemote(EntityHandle) override {}
    void setCoopRules(const std::optional<net::Rules>&) override {}
    void setLocalAiEnabled(bool) override {}
    void applyInf(const InfEvent&) override {}
    std::vector<net::ElevatorState> sampleElevators() const override { return {}; }
    void applyElevators(std::span<const net::ElevatorState>) override {}
    void applyItem(const net::ItemKeyGoalEvent&, bool, bool) override {}
    std::vector<EnemyState> sampleEnemies() const override { return {}; }
    void applyEnemySnapshot(std::span<const EnemyState>) override {}
    void redirectEnemyTargets(std::span<const EnemyTargetAssignment>) override {}
    std::optional<net::EnemyDamageEvent> damageEnemy(const net::EnemyDamageEvent&) override { return std::nullopt; }
    void applyEnemyDamageResult(const net::EnemyDamageEvent&) override {}
    void spawnProjectile(const ProjectileDesc&) override {}
    void spawnExplosion(const net::ExplosionEvent&) override {}
    void applyPlayerCombat(const net::PlayerCombatEvent&) override {}
    std::optional<RespawnLocation> chooseRespawn(std::uint8_t) const override { return std::nullopt; }
    void respawnLocal(const RespawnLocation&) override {}

private:
    // The verified main-tick detour calls this after the engine updates player state.
    void mainTick() { if (onTick_) onTick_(context_); }
    GameTick onTick_{};
    void* context_{};
    std::vector<void*> installed_;
    std::vector<HookStatus> status_;
};
} // namespace

std::unique_ptr<IEngineBridge> makeEngineBridge(GameTick onTick, void* context) {
    return std::make_unique<EngineBridge>(onTick, context);
}
} // namespace df::game
