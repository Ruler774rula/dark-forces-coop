// Extra player characters: which WAX files qualify, how they are identified and how that travels.
#include "test_framework.h"

#include "common/character_library.h"
#include "common/config.h"
#include "common/map_library.h"
#include "net/character_download.h"
#include "net/protocol.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace df;
using namespace df::net;
namespace fs = std::filesystem;

namespace {
using Bytes = std::vector<std::uint8_t>;

void put(Bytes& bytes, std::size_t at, std::uint32_t value) {
    if (bytes.size() < at + 4) bytes.resize(at + 4);
    for (int i = 0; i < 4; ++i) bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

// A WAX laid out like the game's own soldiers: walking (two steps) and standing pictures for 8 directions, a firing
// pose, a four-frame death ending on the floor and a hurt frame. Each switch breaks one of those.
struct Spec {
    std::vector<int> actions{0, 1, 3, 5, 12};
    std::uint32_t height = 60, width = 20;
    int views = 32; // angles that have pictures
    bool compressed = false, walkMoves = true, directional = true, attackPose = true, deathFalls = true, blankStand = false;
};

Bytes makeWax(const Spec& spec = {}) {
    Bytes wax(32 + 32 * 4);
    put(wax, 0, 0x11000);
    std::uint8_t nextColor = 1;
    const auto cell = [&](std::uint32_t width, std::uint32_t height, std::uint8_t color) {
        const auto at = static_cast<std::uint32_t>(wax.size());
        put(wax, at, width);
        put(wax, at + 4, height);
        put(wax, at + 8, spec.compressed ? 1 : 0);
        wax.resize(at + 0x18);
        if (spec.compressed) {
            const auto columns = at + 0x18;
            wax.resize(columns + width * 4);
            for (std::uint32_t x = 0; x < width; ++x) {
                put(wax, columns + x * 4, static_cast<std::uint32_t>(wax.size() - at));
                for (std::uint32_t left = height; left;) { // runs of up to 127 literal pixels
                    const auto run = std::min<std::uint32_t>(left, 100);
                    wax.push_back(static_cast<std::uint8_t>(run));
                    wax.insert(wax.end(), run, color);
                    left -= run;
                }
            }
        } else {
            wax.resize(at + 0x18 + width * height, color);
        }
        return at;
    };
    std::map<int, std::uint32_t> cells; // picture key -> cell
    const auto picture = [&](int key, std::uint32_t width, std::uint32_t height) {
        auto& at = cells[key];
        if (!at) at = cell(width, height, key < 0 ? 0 : nextColor++);
        return at;
    };
    // One sequence: a view block followed by its frames and their cells.
    const auto sequence = [&](const std::vector<std::array<std::uint32_t, 3>>& frames) { // key, width, height
        const auto view = static_cast<std::uint32_t>(wax.size());
        wax.resize(wax.size() + 16 + 32 * 4);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto frame = static_cast<std::uint32_t>(wax.size());
            wax.resize(wax.size() + 32);
            put(wax, view + 16 + static_cast<std::uint32_t>(i) * 4, frame);
            put(wax, frame + 12, picture(static_cast<int>(frames[i][0]), frames[i][1], frames[i][2]));
        }
        return view;
    };
    const std::uint32_t w = spec.width, h = spec.height;
    const auto standKey = [&](int direction) { return spec.blankStand ? -1 : 500 + direction; };
    for (const int action : spec.actions) {
        const auto animation = static_cast<std::uint32_t>(wax.size());
        wax.resize(wax.size() + 28 + 32 * 4);
        put(wax, 32 + action * 4, animation);
        std::map<int, std::uint32_t> byDirection;
        for (int angle = 0; angle < spec.views; ++angle) {
            // Walking and standing are drawn per direction; the rest show one picture from every side.
            const int direction = spec.directional && (action == 0 || action == 5) ? angle / 4 : 0;
            auto& view = byDirection[direction];
            if (!view) {
                std::vector<std::array<std::uint32_t, 3>> frames;
                const auto key = [&](int k) { return static_cast<std::uint32_t>(k); };
                switch (action) {
                case 0: frames = {{key(100 + direction * 2), w, h}, {key(spec.walkMoves ? 101 + direction * 2 : 100 + direction * 2), w, h}}; break;
                case 5: frames = {{key(standKey(direction)), w, h}}; break;
                case 1: frames = {{key(spec.attackPose ? 300 : standKey(0)), w, h}}; break;
                case 3: frames = {{key(400), w, h}, {key(401), w, h}, {key(402), w, h},
                                  {key(403), spec.deathFalls ? h : w, spec.deathFalls ? 12 : h}}; break;
                default: frames = {{key(600 + action), w, h}}; break;
                }
                view = sequence(frames);
            }
            put(wax, animation + 28 + angle * 4, view);
        }
    }
    return wax;
}

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name) : path(fs::temp_directory_path() / ("df_characters_" + name)) {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code error; fs::remove_all(path, error); }
};

void write(const fs::path& path, const Bytes& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                static_cast<std::streamsize>(bytes.size()));
}
} // namespace

TEST("a soldier laid out like the game's own qualifies") {
    CHECK(compatibleCharacter(makeWax()));
    CHECK(compatibleCharacter(makeWax({.height = 70, .compressed = true})));
    CHECK(compatibleCharacter(makeWax({.height = 100, .width = 50})));
}

TEST("sprites missing what a remote player shows are refused") {
    CHECK(!compatibleCharacter(makeWax({.actions = {0, 1, 5, 12}})));    // never dies
    CHECK(!compatibleCharacter(makeWax({.actions = {1, 3, 5, 12}})));    // never walks
    CHECK(!compatibleCharacter(makeWax({.actions = {0, 1, 3, 5}})));     // never shows a hit
    CHECK(!compatibleCharacter(makeWax({.actions = {0, 1, 3, 12}})));    // never stands still
    CHECK(!compatibleCharacter(makeWax({.views = 16})));                // pictures for half of the angles
    CHECK(!compatibleCharacter(makeWax({.height = 10})));               // a pickup, not a person
    CHECK(!compatibleCharacter(makeWax({.height = 300})));              // a monster the size of a wall
    CHECK(!compatibleCharacter(makeWax({.height = 50, .width = 90})));  // a creature wider than tall
    CHECK(!compatibleCharacter({}));
}

TEST("sprites whose animations are not like the game's soldiers are refused") {
    CHECK(!compatibleCharacter(makeWax({.walkMoves = false})));  // a statue sliding along
    CHECK(!compatibleCharacter(makeWax({.directional = false}))); // the same face from every side
    CHECK(!compatibleCharacter(makeWax({.attackPose = false})));  // fires without moving
    CHECK(!compatibleCharacter(makeWax({.deathFalls = false})));  // dies standing up
    CHECK(!compatibleCharacter(makeWax({.blankStand = true})));   // invisible when still
}

TEST("damaged files never reach the engine") {
    auto wax = makeWax();
    wax.resize(wax.size() - 40); // the last cell loses its pixels
    CHECK(!compatibleCharacter(wax));
    wax = makeWax();
    put(wax, 0, 0x12345);
    CHECK(!compatibleCharacter(wax));
    wax = makeWax();
    put(wax, 32, static_cast<std::uint32_t>(wax.size() + 8)); // a sequence outside the file
    CHECK(!compatibleCharacter(wax));
    wax = makeWax({.compressed = true});
    wax[wax.size() - 61] = 0xFF; // the last column starts with a run longer than the column
    CHECK(!compatibleCharacter(wax));
}

TEST("the library lists compatible files once, by content, and ignores the rest") {
    TempDir dir("library");
    const auto pilot = makeWax();
    write(dir.path / "df_characters" / "pilot.wax", pilot);
    write(dir.path / "df_characters" / "nested" / "same_pilot_copy.WAX", pilot);
    write(dir.path / "df_characters" / "droid.wax", makeWax({.compressed = true}));
    write(dir.path / "df_characters" / "broken.wax", makeWax({.actions = {0}}));
    write(dir.path / "df_characters" / "notes.txt", {'h', 'i'});
    CharacterLibrary library(dir.path);
    library.refresh();
    const auto list = library.list();
    REQUIRE(list.size() == 2);
    CHECK_EQ(list[0].name, std::string("droid"));
    CHECK_EQ(list[1].name, std::string("pilot"));
    CHECK_EQ(library.rejected(), std::size_t{1});
    CHECK(library.find(list[1].id).has_value());
    CHECK(!library.find(0).has_value());
    CHECK(!library.find(list[1].id + 1).has_value());
    CHECK(list[0].id != list[1].id);
}

TEST("a changed file is read again and a deleted one disappears") {
    TempDir dir("changes");
    write(dir.path / "df_characters" / "a.wax", makeWax());
    CharacterLibrary library(dir.path);
    library.refresh();
    REQUIRE(library.list().size() == 1);
    const auto before = library.list()[0].id;
    write(dir.path / "df_characters" / "a.wax", makeWax({.height = 61}));
    library.refresh();
    REQUIRE(library.list().size() == 1);
    CHECK(library.list()[0].id != before);
    fs::remove(dir.path / "df_characters" / "a.wax");
    library.refresh();
    CHECK(library.list().empty());
}

TEST("character ids round trip as text") {
    CHECK_EQ(characterIdText(0x0123456789abcdefull), std::string("0123456789abcdef"));
    CHECK_EQ(parseCharacterId("0123456789ABCDEF").value_or(0), 0x0123456789abcdefull);
    CHECK(!parseCharacterId("0123").has_value());
    CHECK(!parseCharacterId("zzzzzzzzzzzzzzzz").has_value());
    CHECK(!parseCharacterId("0000000000000000").has_value());
}

TEST("a custom character travels with the identity and its stock stand-in") {
    Identity identity{"Rebel", 2, {1, 2, 3}, 0xDEADBEEF12345678ull};
    const auto bytes = encode({0, JoinRequest{7, identity}});
    REQUIRE(!bytes.empty());
    const auto decoded = decode(bytes);
    REQUIRE(decoded.has_value());
    const auto* request = std::get_if<JoinRequest>(&decoded->message);
    REQUIRE(request != nullptr);
    CHECK_EQ(request->identity.sprite, std::uint8_t{2});
    CHECK_EQ(request->identity.character, 0xDEADBEEF12345678ull);
    identity.sprite = 9; // not one of the game's characters
    CHECK(encode({0, JoinRequest{7, identity}}).empty());
}

TEST("the profile remembers the chosen character") {
    TempDir dir("config");
    Config config;
    config.identity.character = 0x00000000000000ABull;
    config.identity.sprite = 1;
    REQUIRE(config.save(dir.path / "df_coop.ini"));
    const auto loaded = Config::load(dir.path / "df_coop.ini");
    CHECK_EQ(loaded.identity.character, 0xABull);
    CHECK_EQ(loaded.identity.sprite, std::uint8_t{1});
    config.identity.character = 0;
    REQUIRE(config.save(dir.path / "df_coop.ini"));
    CHECK_EQ(Config::load(dir.path / "df_coop.ini").identity.character, net::CharacterId{0});
}

TEST("the pack keeps only its hand-picked soldiers") {
    TempDir dir("prune");
    const auto pack = dir.path / "df_characters" / "df21";
    write(pack / "stranger.wax", makeWax());       // works as a character, but not one of the pack's soldiers
    write(pack / "notes.txt", {'h', 'i'});
    write(pack / "checked.txt", {'+'});            // the list older versions kept
    write(dir.path / "df_characters" / "mine.wax", makeWax()); // the player's own files are not the pack's
    CHECK(!approvedSoldier(0));
    CHECK(!approvedSoldier(characterId(*sha256File(pack / "stranger.wax"))));
    CHECK(packSize() > 100);
    CHECK_EQ(prunePack(pack), std::size_t{1});
    CHECK(!fs::exists(pack / "stranger.wax"));
    CHECK(!fs::exists(pack / "checked.txt"));
    CHECK(fs::exists(pack / "notes.txt"));
    CHECK(fs::exists(dir.path / "df_characters" / "mine.wax"));
    CHECK_EQ(prunePack(pack), std::size_t{0});
    CHECK_EQ(prunePack(dir.path / "missing"), std::size_t{0});
}

DFTEST_MAIN
