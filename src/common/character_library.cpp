#include "common/character_library.h"

#include "common/map_library.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <set>

namespace df {
namespace fs = std::filesystem;
namespace {
constexpr std::size_t kMaxFile = 4u << 20, kHeader = 32 + 32 * 4;
constexpr std::uint32_t kWaxVersion = 0x11000, kMaxCellSide = 512;
constexpr int kViews = 32;
// The sequences a remote player plays, in the layout every Dark Forces enemy uses.
constexpr int kWalk = 0, kAttack = 1, kDie = 3, kStand = 5, kHurt = 12;

std::uint32_t le(std::span<const std::uint8_t> bytes, std::size_t at) {
    return std::uint32_t(bytes[at]) | std::uint32_t(bytes[at + 1]) << 8 | std::uint32_t(bytes[at + 2]) << 16 |
           std::uint32_t(bytes[at + 3]) << 24;
}
bool fits(std::span<const std::uint8_t> bytes, std::size_t at, std::size_t length) {
    return at <= bytes.size() && length <= bytes.size() - at;
}

// Every column of the cell lies inside the file, so the engine never reads beyond it.
bool cellValid(std::span<const std::uint8_t> wax, std::size_t cell) {
    if (!fits(wax, cell, 0x18)) return false;
    const auto width = le(wax, cell), height = le(wax, cell + 4);
    if (!width || !height || width > kMaxCellSide || height > kMaxCellSide) return false;
    if (le(wax, cell + 8) == 0) return fits(wax, cell + 0x18, std::size_t(width) * height);
    if (!fits(wax, cell + 0x18, std::size_t(width) * 4)) return false;
    for (std::uint32_t x = 0; x < width; ++x) {
        std::size_t at = cell + le(wax, cell + 0x18 + std::size_t(x) * 4);
        for (std::uint32_t y = 0; y < height;) {
            if (at >= wax.size()) return false;
            const auto code = wax[at++];
            const std::uint32_t run = code & 0x80 ? code & 0x7F : code;
            if (!run || run > height - y) return false;
            if (!(code & 0x80)) {
                if (!fits(wax, at, run)) return false;
                at += run;
            }
            y += run;
        }
    }
    return true;
}

// What a frame shows: its pixels (by hash, mirrored or not), how many are drawn and the drawn box.
struct Picture {
    std::uint64_t hash{};
    std::uint32_t opaque{}, width{}, height{};
    bool operator==(const Picture& other) const { return hash == other.hash; }
};

// Only for cells cellValid accepted.
Picture picture(std::span<const std::uint8_t> wax, std::size_t cell, bool flipped) {
    const auto width = le(wax, cell), height = le(wax, cell + 4);
    const bool compressed = le(wax, cell + 8) != 0;
    Picture result{14695981039346656037ull};
    const auto mix = [&](std::uint8_t value) { result.hash = (result.hash ^ value) * 1099511628211ull; };
    std::uint32_t left = width, right = 0, bottom = height, top = 0;
    std::vector<std::uint8_t> column(height);
    for (std::uint32_t x = 0; x < width; ++x) {
        if (compressed) {
            std::size_t at = cell + le(wax, cell + 0x18 + std::size_t(x) * 4);
            for (std::uint32_t y = 0; y < height;) {
                const auto code = wax[at++];
                const std::uint32_t run = code & 0x80 ? code & 0x7F : code;
                for (std::uint32_t i = 0; i < run; ++i) column[y + i] = code & 0x80 ? 0 : wax[at + i];
                if (!(code & 0x80)) at += run;
                y += run;
            }
        } else {
            std::copy_n(wax.begin() + std::ptrdiff_t(cell + 0x18 + std::size_t(x) * height), height, column.begin());
        }
        for (std::uint32_t y = 0; y < height; ++y) {
            mix(column[y]);
            if (!column[y]) continue;
            ++result.opaque;
            left = std::min(left, x), right = std::max(right, x), bottom = std::min(bottom, y), top = std::max(top, y);
        }
    }
    mix(flipped);
    if (result.opaque) result.width = right - left + 1, result.height = top - bottom + 1;
    return result;
}

using Sequence = std::vector<Picture>;

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
}
} // namespace

bool compatibleCharacter(std::span<const std::uint8_t> wax) {
    if (wax.size() < kHeader || wax.size() > kMaxFile || le(wax, 0) != kWaxVersion) return false;
    // Every sequence and every cell must be sound, whether a player shows it or not.
    std::set<std::size_t> checked;
    std::array<std::array<Sequence, kViews>, 32> sequences{};
    std::map<std::pair<std::size_t, bool>, Picture> pictures;
    for (int action = 0; action < 32; ++action) {
        const auto animation = le(wax, 32 + std::size_t(action) * 4);
        if (!animation) continue;
        if (!fits(wax, animation, 28 + kViews * 4)) return false;
        for (int view = 0; view < kViews; ++view) {
            const auto sequence = le(wax, animation + 28 + std::size_t(view) * 4);
            if (!sequence) continue;
            if (!fits(wax, sequence, 16 + 32 * 4)) return false;
            for (int i = 0; i < 32; ++i) {
                const auto frame = le(wax, sequence + 16 + std::size_t(i) * 4);
                if (!frame) break;
                if (!fits(wax, frame, 16)) return false;
                const auto x = std::int32_t(le(wax, frame)), y = std::int32_t(le(wax, frame + 4));
                if (x < -1024 || x > 1024 || y < -1024 || y > 1024) return false;
                const auto cell = le(wax, frame + 12);
                if (checked.insert(cell).second && !cellValid(wax, cell)) return false;
                const bool flipped = le(wax, frame + 8) != 0;
                auto found = pictures.find({cell, flipped});
                if (found == pictures.end()) found = pictures.emplace(std::pair{cell, flipped}, picture(wax, cell, flipped)).first;
                sequences[std::size_t(action)][std::size_t(view)].push_back(found->second);
            }
        }
    }

    // Like the game's own soldiers: each of these sequences has pictures for all 32 viewing angles.
    for (const int action : {kWalk, kAttack, kDie, kStand, kHurt}) {
        for (const auto& view : sequences[std::size_t(action)]) {
            if (view.empty()) return false;
        }
    }
    const auto distinct = [](const Sequence& sequence) {
        std::vector<std::uint64_t> hashes;
        for (const auto& picture : sequence) hashes.push_back(picture.hash);
        std::sort(hashes.begin(), hashes.end());
        return std::size_t(std::unique(hashes.begin(), hashes.end()) - hashes.begin());
    };
    const auto& walk = sequences[kWalk];
    const auto& stand = sequences[kStand];
    const auto& front = stand[0][0];
    // Nothing blank where a living player is drawn (an invisible or half-made sprite).
    for (const int action : {kWalk, kAttack, kStand, kHurt}) {
        for (const auto& picture : sequences[std::size_t(action)][0]) {
            if (picture.opaque < 200) return false;
        }
    }
    // The legs move whichever way the player is seen walking.
    for (int view = 0; view < kViews; view += 4) {
        if (distinct(walk[std::size_t(view)]) < 2) return false;
    }
    // Seen from behind it is the back of the character, not the front again.
    if (walk[0] == walk[16] || front == stand[16][0]) return false;
    // Firing shows a pose of its own.
    const auto& attack = sequences[kAttack][0];
    if (std::all_of(attack.begin(), attack.end(), [&](const Picture& picture) {
            return picture == front || std::find(walk[0].begin(), walk[0].end(), picture) != walk[0].end();
        })) {
        return false;
    }
    // Dying is animated and ends on the floor (or with nothing left), not standing.
    const auto& death = sequences[kDie][0];
    if (distinct(death) < 3) return false;
    if (death.back().opaque && death.back().height * 4 > front.height * 3) return false;
    // A person: not a pickup, not a creature the size of a wall, not wider than tall.
    return front.height >= 40 && front.height <= 110 && front.width * 100 <= front.height * 115;
}

net::CharacterId characterId(const net::Sha256& hash) {
    net::CharacterId id{};
    for (int i = 7; i >= 0; --i) id = id << 8 | hash[std::size_t(i)];
    return id ? id : 1;
}

std::string characterIdText(net::CharacterId id) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (int i = 15; i >= 0; --i, id >>= 4) text[std::size_t(i)] = digits[id & 15];
    return text;
}

std::optional<net::CharacterId> parseCharacterId(std::string_view text) {
    if (text.size() != 16) return std::nullopt;
    net::CharacterId id{};
    for (const char c : text) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return std::nullopt;
        id = id << 4 | net::CharacterId(digit);
    }
    return id ? std::optional{id} : std::nullopt;
}

CharacterLibrary::CharacterLibrary(fs::path gameDirectory) : directory_(std::move(gameDirectory)) {}

void CharacterLibrary::refresh() {
    std::scoped_lock lock(mutex_);
    std::vector<CharacterEntry> found;
    std::size_t rejected{};
    std::error_code error;
    for (fs::recursive_directory_iterator it(directory(), fs::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        const auto& path = it->path();
        std::string stem;
        try {
            if (lower(path.extension().string()) != ".wax") continue;
            stem = path.stem().string();
        } catch (const std::exception&) {
            continue; // a name the active code page cannot express
        }
        std::error_code status;
        if (!it->is_regular_file(status)) continue;
        const auto size = fs::file_size(path, status);
        const auto time = fs::last_write_time(path, status);
        if (status || size > kMaxFile) {
            ++rejected;
            continue;
        }
        auto& cached = cache_[path];
        if (cached.size != size || cached.time != time) {
            cached = {size, time, 0};
            std::ifstream file(path, std::ios::binary);
            std::vector<std::uint8_t> bytes(size);
            if (file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) &&
                compatibleCharacter(bytes)) {
                if (const auto hash = sha256File(path)) cached.id = characterId(*hash);
            }
        }
        if (!cached.id) {
            ++rejected;
            continue;
        }
        found.push_back({cached.id, stem, path});
    }
    // Of identical copies the one nearest the top folder is listed, whatever order the disk gives.
    const auto depth = [](const fs::path& path) { return std::distance(path.begin(), path.end()); };
    std::sort(found.begin(), found.end(), [&](const CharacterEntry& a, const CharacterEntry& b) {
        return depth(a.path) != depth(b.path) ? depth(a.path) < depth(b.path) : lower(a.path.string()) < lower(b.path.string());
    });
    std::vector<CharacterEntry> unique;
    for (auto& entry : found) {
        if (std::none_of(unique.begin(), unique.end(), [&](const CharacterEntry& other) { return other.id == entry.id; })) {
            unique.push_back(std::move(entry));
        }
    }
    found = std::move(unique);
    std::sort(found.begin(), found.end(), [](const CharacterEntry& a, const CharacterEntry& b) {
        const auto left = lower(a.name), right = lower(b.name);
        return left != right ? left < right : a.id < b.id;
    });
    entries_ = std::move(found);
    rejected_ = rejected;
}

std::vector<CharacterEntry> CharacterLibrary::list() const {
    std::scoped_lock lock(mutex_);
    return entries_;
}

std::optional<CharacterEntry> CharacterLibrary::find(net::CharacterId id) const {
    if (!id) return std::nullopt;
    std::scoped_lock lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.id == id) return entry;
    }
    return std::nullopt;
}

std::size_t CharacterLibrary::rejected() const {
    std::scoped_lock lock(mutex_);
    return rejected_;
}
} // namespace df
