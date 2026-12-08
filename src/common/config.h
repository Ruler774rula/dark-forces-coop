#pragma once
#include "net/protocol.h"
#include <filesystem>

namespace df {
struct Config {
    net::Identity identity;
    net::Rules rules;
    std::string lastIp{"127.0.0.1"};
    std::uint16_t port{net::kGamePort};
    static Config load(const std::filesystem::path& path);
    bool save(const std::filesystem::path& path) const;
};
} // namespace df
