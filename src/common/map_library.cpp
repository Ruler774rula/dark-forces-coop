#include "common/map_library.h"

#include "common/logger.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>

namespace df {
namespace {
namespace fs = std::filesystem;

std::string lower(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Archives that ship with the game are not missions.
bool shipped(const std::string& stem) {
    constexpr std::array names{"dark", "override", "enhanced", "sounds", "textures", "sprites", "extras"};
    const auto key = lower(stem);
    return std::any_of(names.begin(), names.end(), [&](const char* name) { return key == name; });
}

// SHA-256 (FIPS 180-4). Deliberately not CNG: the first scan runs while the game is still
// starting, and BCryptOpenAlgorithmProvider deadlocks against Steam's own use of it.
class Sha256Hasher {
public:
    void update(const char* data, std::size_t size) {
        total_ += size;
        for (std::size_t i = 0; i < size; ++i) {
            block_[used_++] = static_cast<std::uint8_t>(data[i]);
            if (used_ == block_.size()) compress();
        }
    }
    net::Sha256 finish() {
        const std::uint64_t bits = total_ * 8;
        const char one = static_cast<char>(0x80), zero = 0;
        update(&one, 1);
        while (used_ != 56) update(&zero, 1);
        for (int shift = 56; shift >= 0; shift -= 8) {
            const char byte = static_cast<char>(bits >> shift);
            update(&byte, 1);
        }
        net::Sha256 digest{};
        for (std::size_t i = 0; i < digest.size(); ++i) {
            digest[i] = static_cast<std::uint8_t>(state_[i / 4] >> (24 - 8 * (i % 4)));
        }
        return digest;
    }

private:
    void compress() {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = std::uint32_t(block_[i * 4]) << 24 | std::uint32_t(block_[i * 4 + 1]) << 16 |
                   std::uint32_t(block_[i * 4 + 2]) << 8 | std::uint32_t(block_[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const auto s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const auto s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto v = state_;
        auto& [a, b, c, d, e, f, g, h] = v;
        for (int i = 0; i < 64; ++i) {
            const auto t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
                            ((e & f) ^ (~e & g)) + k[i] + w[i];
            const auto t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        for (std::size_t i = 0; i < state_.size(); ++i) state_[i] += v[i];
        used_ = 0;
    }

    std::array<std::uint32_t, 8> state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<std::uint8_t, 64> block_{};
    std::size_t used_{};
    std::uint64_t total_{};
};
} // namespace

std::optional<net::Sha256> sha256File(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    Sha256Hasher hasher;
    std::vector<char> buffer(64 * 1024);
    while (file) {
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hasher.update(buffer.data(), static_cast<std::size_t>(file.gcount()));
    }
    if (!file.eof()) return std::nullopt;
    return hasher.finish();
}

std::string toHex(const net::Sha256& hash) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (const auto byte : hash) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

std::string mapId(const net::MapRef& map) { return map.custom() ? toHex(map.hash) : std::string{}; }

bool validGob(const fs::path& path) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error || size < 12 || size > kMaxMapSize) return false;
    std::ifstream file(path, std::ios::binary);
    auto word = [&]() {
        std::array<unsigned char, 4> b{};
        file.read(reinterpret_cast<char*>(b.data()), 4);
        return std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24;
    };
    char magic[4]{};
    file.read(magic, 4);
    if (!file || std::memcmp(magic, "GOB\n", 4) != 0) return false;
    const std::uint64_t directory = word();
    if (!file || directory < 8 || directory + 4 > size) return false;
    file.seekg(static_cast<std::streamoff>(directory));
    const std::uint64_t count = word();
    if (!file || !count || count > 4096 || directory + 4 + count * 21 > size) return false;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t offset = word(), length = word();
        file.ignore(13);
        if (!file || offset + length > size) return false;
    }
    return true;
}

MapContents mapContents(const fs::path& gob) {
    MapContents contents;
    if (!validGob(gob)) return contents;
    std::ifstream file(gob, std::ios::binary);
    auto word = [&]() {
        std::array<unsigned char, 4> b{};
        file.read(reinterpret_cast<char*>(b.data()), 4);
        return std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24;
    };
    file.seekg(4);
    file.seekg(word());
    const auto count = word();
    std::set<std::string> levels;
    std::uint32_t listOffset{}, listLength{};
    for (std::uint32_t i = 0; i < count && file; ++i) {
        const auto offset = word(), length = word();
        std::array<char, 14> raw{};
        file.read(raw.data(), 13);
        const auto name = lower(raw.data());
        if (name == "jedi.lvl") {
            listOffset = offset;
            listLength = length;
        } else if (name.size() > 4 && name.ends_with(".lev")) {
            levels.insert(name.substr(0, name.size() - 4));
        }
    }

    contents.hoth = levels.contains("hothbase");

    // "LEVELS <n>" and then "Title, NAME, search paths" for each mission.
    std::vector<std::string> names;
    if (listLength && listLength <= (64u << 10)) {
        std::string text(listLength, '\0');
        file.clear();
        file.seekg(listOffset);
        file.read(text.data(), listLength);
        std::istringstream lines(text);
        std::string line;
        std::size_t wanted = 0;
        auto trim = [](std::string value) {
            const auto first = value.find_first_not_of(" \t\r"), last = value.find_last_not_of(" \t\r");
            return first == std::string::npos ? std::string{} : value.substr(first, last - first + 1);
        };
        while (std::getline(lines, line) && (!wanted || names.size() < wanted)) {
            line = trim(line);
            if (!wanted) {
                if (lower(line).starts_with("levels")) {
                    wanted = std::min<std::size_t>(std::strtoul(line.c_str() + 6, nullptr, 10), net::kCampaignLevelCount);
                }
                continue;
            }
            const auto first = line.find(',');
            if (first == std::string::npos) continue;
            const auto second = line.find(',', first + 1);
            auto title = trim(line.substr(0, first));
            if (!net::validUtf8(title)) title.clear();
            contents.titles.push_back(std::move(title));
            names.push_back(lower(trim(line.substr(first + 1, second - first - 1))));
        }
    }
    const bool listed = !names.empty();
    if (!listed) {
        names = {"secbase", "talay", "sewers", "testbase", "gromas", "dtention", "ramshed",
                 "robotics", "narshada", "jabship", "impcity", "fuelstat", "executor", "arc"};
    }
    std::uint16_t mask = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (levels.contains(names[i])) mask |= static_cast<std::uint16_t>(1u << i);
    }
    // No level of its own: play what its list names, or the first mission.
    if (!mask) mask = listed ? static_cast<std::uint16_t>((1u << names.size()) - 1) : 1;
    contents.levels = mask;
    return contents;
}

MapLibrary::MapLibrary(fs::path gameDirectory) : directory_(std::move(gameDirectory)) {}

void MapLibrary::refresh() {
    std::scoped_lock lock(mutex_);
    std::vector<MapEntry> found;
    for (const auto& folder : {downloadDirectory(), directory_}) {
        std::error_code error;
        for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            const auto& path = it->path();
            std::string stem, extension;
            try {
                stem = path.stem().string();
                extension = lower(path.extension().string());
            } catch (const std::exception&) {
                continue; // a name the active code page cannot express
            }
            std::error_code status;
            if (extension != ".gob" || !it->is_regular_file(status) || shipped(stem) || !net::validMapName(stem)) continue;
            const auto size = fs::file_size(path, status);
            const auto time = fs::last_write_time(path, status);
            if (status) continue;
            auto& cached = cache_[path];
            if (cached.size != size || cached.time != time) {
                cached = {size, time, std::nullopt, {}};
                if (validGob(path)) {
                    if (const auto hash = sha256File(path)) {
                        auto contents = mapContents(path);
                        cached.ref = net::MapRef{stem, static_cast<std::uint32_t>(size), *hash, contents.levels, contents.hoth};
                        cached.titles = std::move(contents.titles);
                    }
                }
            }
            if (!cached.ref) continue;
            const bool duplicate = std::any_of(found.begin(), found.end(),
                [&](const MapEntry& entry) { return entry.ref.hash == cached.ref->hash; });
            if (!duplicate) found.push_back({*cached.ref, path, cached.titles});
        }
    }
    std::sort(found.begin(), found.end(),
        [](const MapEntry& a, const MapEntry& b) { return lower(a.ref.name) < lower(b.ref.name); });
    entries_ = std::move(found);
}

std::vector<MapEntry> MapLibrary::list() const {
    std::scoped_lock lock(mutex_);
    return entries_;
}

std::optional<fs::path> MapLibrary::find(const net::MapRef& map) const {
    std::scoped_lock lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.ref.hash == map.hash) return entry.path;
    }
    return std::nullopt;
}

bool MapLibrary::install(const fs::path& downloaded, const net::MapRef& map) {
    std::error_code error;
    if (!map.custom() || !net::validMapName(map.name) || fs::file_size(downloaded, error) != map.size || error ||
        sha256File(downloaded) != map.hash || !validGob(downloaded)) {
        fs::remove(downloaded, error);
        return false;
    }
    auto target = downloadDirectory() / (map.name + ".gob");
    if (fs::exists(target, error) && sha256File(target) != map.hash) {
        target = downloadDirectory() / (map.name + "-" + toHex(map.hash).substr(0, 8) + ".gob");
    }
    fs::rename(downloaded, target, error);
    if (error) {
        Logger::instance().write(LogLevel::warning, "Could not store map: " + error.message());
        fs::remove(downloaded, error);
        return false;
    }
    refresh();
    return true;
}
} // namespace df
