#include "common/config.h"

#include "common/character_library.h"

#include <windows.h>

#include <charconv>
#include <fstream>
#include <map>

namespace df {
namespace {
std::string_view trim(std::string_view value) {
    const auto start = value.find_first_not_of(" \t\r");
    if (start == std::string_view::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t\r") - start + 1);
}
} // namespace

Config Config::load(const std::filesystem::path& path) {
    Config config;
    std::ifstream input(path);
    std::map<std::string, std::string, std::less<>> values;
    for (std::string line; std::getline(input, line);) {
        const auto split = line.find('=');
        if (split != std::string::npos && !line.empty() && line[0] != ';' && line[0] != '#') {
            values.insert_or_assign(std::string(trim(std::string_view(line).substr(0, split))),
                                    std::string(trim(std::string_view(line).substr(split + 1))));
        }
    }
    auto readString = [&](std::string_view key, std::string& value, std::size_t limit) {
        const auto entry = values.find(key);
        if (entry != values.end() && !entry->second.empty() && entry->second.size() <= limit &&
            net::validUtf8(entry->second)) value = entry->second;
    };
    auto readInt = [&](std::string_view key, auto& value, unsigned min, unsigned max) {
        const auto entry = values.find(key);
        if (entry == values.end()) return;
        const auto& text = entry->second;
        unsigned number{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
        if (error == std::errc{} && end == text.data() + text.size() && number >= min && number <= max) {
            value = static_cast<std::remove_reference_t<decltype(value)>>(number);
        }
    };
    readString("name", config.identity.name, net::kMaxName);
    readString("lastIp", config.lastIp, 253);
    readInt("sprite", config.identity.sprite, 0, static_cast<unsigned>(net::kSprites.size() - 1));
    if (const auto entry = values.find("character"); entry != values.end()) {
        if (const auto id = parseCharacterId(entry->second)) config.identity.character = *id;
    }
    readInt("red", config.identity.color[0], 0, 255);
    readInt("green", config.identity.color[1], 0, 255);
    readInt("blue", config.identity.color[2], 0, 255);
    readInt("port", config.port, 1, 65535);
    readInt("maxPlayers", config.rules.maxPlayers, 2, static_cast<unsigned>(net::kMaxPlayers));
    readInt("friendlyFire", config.rules.friendlyFire, 0, 1);
    readInt("doomRespawn", config.rules.doomRespawn, 0, 1);
    readInt("weaponStay", config.rules.weaponStay, 0, 1);
    readInt("sharedKeys", config.rules.sharedKeys, 0, 1);
    readInt("cutscenes", config.rules.cutscenes, 0, 1);
    readInt("respawnDelaySec", config.rules.respawnDelaySec, 0, 60);
    return config;
}

bool Config::save(const std::filesystem::path& path) const {
    if (identity.name.empty() || identity.name.size() > net::kMaxName || !net::validUtf8(identity.name) ||
        lastIp.empty() || lastIp.size() > 253 || !net::validUtf8(lastIp)) return false;
    auto temp = path;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::ofstream out(temp, std::ios::trunc);
    out << "[Coop]\nname=" << identity.name
        << "\nsprite=" << unsigned(identity.sprite)
        << "\ncharacter=" << (identity.character ? characterIdText(identity.character) : std::string{})
        << "\nred=" << unsigned(identity.color[0]) << "\ngreen=" << unsigned(identity.color[1])
        << "\nblue=" << unsigned(identity.color[2]) << "\nlastIp=" << lastIp << "\nport=" << port
        << "\nmaxPlayers=" << unsigned(rules.maxPlayers) << "\nfriendlyFire=" << rules.friendlyFire
        << "\ndoomRespawn=" << rules.doomRespawn << "\nweaponStay=" << rules.weaponStay
        << "\nsharedKeys=" << rules.sharedKeys << "\nrespawnDelaySec=" << unsigned(rules.respawnDelaySec)
        << "\ncutscenes=" << rules.cutscenes << '\n';
    out.close();
    if (out && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    std::error_code error;
    std::filesystem::remove(temp, error);
    return false;
}
} // namespace df
