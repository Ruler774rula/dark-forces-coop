#include "net/session.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iostream>
#include <numbers>
#include <thread>

namespace {
using namespace df::net;
enum class Pattern { orbit, patrol, follow };
struct Options {
    bool host{};
    std::string address{"127.0.0.1"};
    std::string name;
    std::uint16_t port{kGamePort};
    unsigned count{1}, level{}, duration{};
    Pattern pattern{Pattern::orbit};
};
std::atomic_bool exiting{};

BOOL WINAPI ctrlHandler(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT) return FALSE;
    exiting = true;
    return TRUE;
}

std::string utf8(std::wstring_view value) {
    const auto length = static_cast<int>(value.size());
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), length, nullptr, 0,
        nullptr, nullptr);
    if (!bytes) return {};
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), length, result.data(), bytes, nullptr, nullptr);
    return result;
}

std::optional<unsigned> number(std::wstring_view text) {
    if (text.empty() || text.size() > 5) return std::nullopt;
    unsigned result{};
    for (const auto digit : text) {
        if (digit < L'0' || digit > L'9') return std::nullopt;
        result = result * 10 + unsigned(digit - L'0');
    }
    return result;
}

std::optional<Options> arguments(int argc, wchar_t** argv) {
    Options opts;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc) return std::nullopt;
        const std::wstring_view flag = argv[i], value = argv[i + 1];
        if (flag == L"--mode") {
            if (value != L"host" && value != L"client") return std::nullopt;
            opts.host = value == L"host";
        } else if (flag == L"--host") {
            opts.address = utf8(value);
        } else if (flag == L"--name") {
            opts.name = utf8(value);
            if (opts.name.empty() || !validUtf8(opts.name)) return std::nullopt;
        } else if (flag == L"--pattern") {
            if (value == L"orbit") opts.pattern = Pattern::orbit;
            else if (value == L"patrol") opts.pattern = Pattern::patrol;
            else if (value == L"follow") opts.pattern = Pattern::follow;
            else return std::nullopt;
        } else {
            const auto v = number(value);
            if (!v) return std::nullopt;
            if (flag == L"--port" && *v > 0 && *v <= 65535) opts.port = static_cast<std::uint16_t>(*v);
            else if (flag == L"--count" && *v >= 1 && *v < kMaxPlayers) opts.count = *v;
            else if (flag == L"--level" && *v < kLevelNames.size()) opts.level = *v;
            else if (flag == L"--duration" && *v > 0) opts.duration = *v;
            else return std::nullopt;
        }
    }
    if (opts.name.empty()) opts.name = opts.host ? "DedicatedTestHost" : "Bot";
    const auto suffixBytes = opts.count > 1 ? 2u : 0u;
    if (opts.address.empty() || opts.name.size() + suffixBytes > kMaxName ||
        (opts.host && opts.count != 1)) return std::nullopt;
    return opts;
}

struct Motion { double x{}, z{}, dx{}, dz{}; };
Motion motion(Pattern pattern, double t, unsigned index, const std::optional<PlayerState>& leader) {
    const double phase = t * 0.9 + double(index) * 0.7;
    const double radius = 4 + double(index);
    if (pattern == Pattern::patrol) {
        return {radius * std::sin(phase), 3 * std::sin(phase * 0.5 + index),
                0.9 * radius * std::cos(phase), 1.35 * std::cos(phase * 0.5 + index)};
    }
    if (pattern == Pattern::follow && leader) {
        // Jedi Engine forward is (sin(yaw), cos(yaw)), right is (cos(yaw), -sin(yaw)).
        const double yaw = double(leader->yaw) * 2 * std::numbers::pi / 16384;
        const double fwdX = std::sin(yaw), fwdZ = std::cos(yaw);
        const double rightX = std::cos(yaw), rightZ = -std::sin(yaw);
        const double forwardDist = 9.0 + (index / 4) * 5.0 + 0.6 * std::sin(t * 1.4 + index);
        const double lateral = (double(int(index % 4) - 1.5)) * 4.2 + 0.5 * std::cos(t * 1.1 + index);
        return {leader->pos.x / 65536.0 + fwdX * forwardDist + rightX * lateral,
                leader->pos.z / 65536.0 + fwdZ * forwardDist + rightZ * lateral,
                0.5 * std::cos(t + index), 0.5 * std::sin(t + index)};
    }
    return {radius * std::cos(phase), radius * std::sin(phase),
            -0.9 * radius * std::sin(phase), 0.9 * radius * std::cos(phase)};
}

Fixed fixed(double value) {
    return static_cast<Fixed>(std::llround(std::clamp(value * 65536.0, -2147483648.0, 2147483647.0)));
}

std::size_t occupied(const SessionView& view) {
    return static_cast<std::size_t>(std::count_if(view.lobby.slots.begin(), view.lobby.slots.end(),
        [](const Slot& slot) { return slot.occupied; }));
}

struct Bot {
    CoopSession session;
    std::string name, previousStatus;
    std::optional<PlayerState> leader;
    std::size_t lastRoster{}, peakRoster{};
    std::uint32_t seq{}, generation{};
    std::uint64_t nextMove{}, nextShot{}, nextChat{}, snapshots{}, chats{}, projectiles{};
    std::array<std::uint64_t, kMaxPlayers> snapshotsFrom{};

    void update(std::uint64_t now, std::uint64_t started, Pattern pattern, unsigned index) {
        session.tick(now);
        const auto view = session.view();
        if (view.status != previousStatus) {
            previousStatus = view.status;
            std::cout << name << " | " << previousStatus << '\n';
        }
        const auto count = occupied(view);
        peakRoster = std::max(peakRoster, count);
        if (view.connected() && count != lastRoster) {
            lastRoster = count;
            std::cout << name << " | roster " << count << "/" << unsigned(view.lobby.rules.maxPlayers) << '\n';
        }
        for (const auto& event : session.drainEvents()) {
            if (const auto* snapshot = std::get_if<PlayerState>(&event.message)) {
                ++snapshots;
                ++snapshotsFrom[snapshot->playerId];
                if (snapshot->playerId == kHostId) leader = *snapshot;
            } else if (const auto* chat = std::get_if<ChatMessage>(&event.message)) {
                ++chats;
                std::cout << name << " | chat [" << unsigned(chat->senderId) << "] " << chat->text << '\n';
            } else if (std::holds_alternative<ProjectileSpawnEvent>(event.message)) {
                ++projectiles;
            }
        }
        if (!view.connected() || view.level.sessionGeneration == 0) return;
        if (generation != view.level.sessionGeneration) {
            generation = view.level.sessionGeneration;
            session.send(ReadyState{true});
            nextChat = now + 250 + index * 75;
        }
        if (now >= nextChat) {
            nextChat = now + 5000 + index * 180;
            session.send(ChatMessage{view.localId, "Co-op telemetry from " + name});
        }
        if (now < nextMove) return;
        nextMove = nextMove ? now + 36 - (now - nextMove) % 36 : now + 36;
        const auto point = motion(pattern, double(now - started) / 1000, index, leader);
        const double radians = std::atan2(point.dx, point.dz);
        const auto yaw = static_cast<Angle>(static_cast<int>(std::lround(radians * 16384 /
            (2 * std::numbers::pi))) & 16383);
        const Fixed posY = (leader && pattern == Pattern::follow) ? leader->pos.y : 0;
        PlayerState snapshot;
        snapshot.playerId = view.localId;
        snapshot.seq = ++seq;
        snapshot.timestampMs = static_cast<std::uint32_t>(now);
        snapshot.flags = Alive | InLevel;
        snapshot.pos = {fixed(point.x), posY, fixed(point.z)};
        snapshot.vel = {fixed(point.dx), 0, fixed(point.dz)};
        snapshot.yaw = yaw;
        snapshot.sectorId = leader && pattern == Pattern::follow ? leader->sectorId : 0;
        snapshot.weaponId = 1;
        if (now >= nextShot) {
            nextShot = now + 1000 + index * 75;
            snapshot.flags |= Firing;
            snapshot.animState = 2;
            const auto shotPos = Vec3{snapshot.pos.x, snapshot.pos.y - fixed(3.5), snapshot.pos.z};
            session.send(ProjectileSpawnEvent{view.localId, 1, shotPos,
                {fixed(std::sin(radians)), 0, fixed(std::cos(radians))}, fixed(25), 6});
        } else {
            snapshot.animState = 1;
        }
        session.send(snapshot);
    }
};
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        std::cout << "coop_bot --mode client --host 127.0.0.1 --port 27015 --count 1..7 "
                     "--pattern orbit|patrol|follow --name Bot [--duration seconds]\n"
                     "coop_bot --mode host --port 27015 --level 0 --name DedicatedTestHost [--duration seconds]\n";
        return 0;
    }
    const auto opts = arguments(argc, argv);
    if (!opts) {
        std::cerr << "Invalid arguments. Run coop_bot --help.\n";
        return 2;
    }
    SetConsoleCtrlHandler(ctrlHandler, TRUE);
    const auto destination = opts->host ? std::optional<Endpoint>{} : resolveEndpoint(opts->address, opts->port);
    if (!opts->host && !destination) {
        std::cerr << "Invalid host address\n";
        return 2;
    }
    std::vector<std::unique_ptr<Bot>> bots;
    for (unsigned i = 0; i < opts->count; ++i) {
        auto bot = std::make_unique<Bot>();
        bot->name = opts->name;
        if (opts->count > 1) bot->name += "-" + std::to_string(i + 1);
        Identity identity{bot->name, static_cast<std::uint8_t>(i % kSprites.size()),
            {static_cast<std::uint8_t>(79 + i * 22), static_cast<std::uint8_t>(212 - i * 12), 226}};
        const bool ok = opts->host ?
            bot->session.host(opts->port, identity, {}, static_cast<std::uint8_t>(opts->level)) :
            bot->session.join(*destination, identity);
        if (!ok) {
            std::cerr << bot->name << " | " << bot->session.view().status << '\n';
            return 1;
        }
        bots.push_back(std::move(bot));
    }
    const auto started = monotonicMilliseconds();
    while (!exiting) {
        const auto now = monotonicMilliseconds();
        if (opts->duration && now - started >= std::uint64_t(opts->duration) * 1000) break;
        unsigned index{};
        bool running{};
        for (auto& bot : bots) {
            bot->update(now, started, opts->pattern, index++);
            const auto mode = bot->session.view().mode;
            running |= mode == SessionMode::joining || mode == SessionMode::client || mode == SessionMode::hosting;
        }
        if (!running) break;
        std::cout.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    bool joined = true;
    for (auto& bot : bots) {
        joined &= bot->peakRoster > 0;
        bot->session.disconnect();
        std::cout << bot->name << " | summary peak_roster=" << bot->peakRoster
                  << " snapshots=" << bot->snapshots << " chat=" << bot->chats
                  << " projectiles=" << bot->projectiles << " snapshot_peers="
                  << std::count_if(bot->snapshotsFrom.begin(), bot->snapshotsFrom.end(), [](auto n) { return n > 0; })
                  << '\n';
    }
    const auto until = monotonicMilliseconds() + 200;
    while (monotonicMilliseconds() < until) {
        for (auto& bot : bots) bot->session.tick(monotonicMilliseconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return joined ? 0 : 1;
}
