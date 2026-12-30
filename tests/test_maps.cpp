// Custom map support: names, wire format, library scan and the TCP transfer.
#include "test_framework.h"

#include "common/map_library.h"
#include "net/map_transfer.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace df::net;
namespace fs = std::filesystem;

namespace {
std::string archive(const std::vector<std::pair<std::string, std::string>>& files) {
    auto word = [](std::uint32_t v) {
        std::string s;
        for (int i = 0; i < 4; ++i) s += static_cast<char>(v >> (8 * i));
        return s;
    };
    std::string data, directory = word(static_cast<std::uint32_t>(files.size()));
    for (auto [name, bytes] : files) {
        directory += word(static_cast<std::uint32_t>(8 + data.size())) + word(static_cast<std::uint32_t>(bytes.size()));
        name.resize(13, '\0');
        directory += name;
        data += bytes;
    }
    return "GOB\n" + word(static_cast<std::uint32_t>(8 + data.size())) + data + directory;
}

// A minimal well-formed GOB: header, payload, then a one entry directory.
std::string gob(const std::string& payload) {
    auto word = [](std::uint32_t v) {
        std::string s;
        for (int i = 0; i < 4; ++i) s += static_cast<char>(v >> (8 * i));
        return s;
    };
    std::string name = "JEDI.LVL";
    name.resize(13, '\0');
    return "GOB\n" + word(static_cast<std::uint32_t>(8 + payload.size())) + payload + word(1) + word(8) +
           word(static_cast<std::uint32_t>(payload.size())) + name;
}

void write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* name) : path(fs::temp_directory_path() / (std::string("df_coop_test_") + name)) {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

template<class Done>
bool waitFor(Done done) {
    for (int i = 0; i < 600; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}
} // namespace

TEST("map names that could leave the folder or hit a device are rejected") {
    for (const auto* good : {"WPLANT", "mtkurek", "Dark Tide (v2)", "a.b"}) CHECK(validMapName(good));
    for (const auto* bad : {"", ".", "..", "..\\x", "a/b", "a\\b", "c:x", " lead", "trail.", "CON", "nul", "com1",
                            "LPT9.old", "x\ny"}) {
        CHECK_FALSE(validMapName(bad));
    }
    CHECK_FALSE(validMapName(std::string(kMaxMapName + 1, 'a')));
}

TEST("sha-256 matches the published test vectors") {
    TempDir dir("sha");
    write(dir.path / "empty", "");
    write(dir.path / "abc", "abc");
    write(dir.path / "million", std::string(1000000, 'a'));
    CHECK_EQ(df::toHex(*df::sha256File(dir.path / "empty")),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(df::toHex(*df::sha256File(dir.path / "abc")),
             std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(df::toHex(*df::sha256File(dir.path / "million")),
             std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

TEST("the lobby carries the custom map and refuses an unsafe one") {
    LobbyState lobby;
    lobby.slots[0] = {true, false, true, Identity{}, 1};
    lobby.map = {"WPLANT", 1234, {}};
    lobby.map.hash[31] = 7;
    lobby.rules.sharedKeys = false;
    CHECK(!lobby.shareKeys());
    lobby.map.hoth = true;
    CHECK(lobby.shareKeys());
    const auto decoded = decode(encode({1, lobby}));
    REQUIRE(decoded.has_value());
    CHECK(std::get<LobbyState>(decoded->message).map == lobby.map);

    lobby.map.name = "..\\evil";
    CHECK(encode({1, lobby}).empty());
    lobby.map.name = "WPLANT";
    lobby.levelIndex = 3; // not one of the archive's missions
    CHECK(encode({1, lobby}).empty());
    lobby.map.levels = 0b1000;
    CHECK_FALSE(encode({1, lobby}).empty());
}

TEST("Hoth is identified by level contents, independent of the shared file name") {
    TempDir temp("hoth");
    write(temp.path / "renamed.gob", archive({{"hOtHbAsE.LeV", "map"}}));
    write(temp.path / "HOTHBASE.gob", archive({{"OTHER.LEV", "map"}}));
    df::MapLibrary library(temp.path);
    library.refresh();
    CHECK(library.list().size() == 2);
    for (const auto& entry : library.list())
        CHECK(entry.ref.hoth == (entry.ref.name == "renamed"));
}

TEST("the library lists valid missions only, once each") {
    TempDir dir("library");
    write(dir.path / "WPLANT.GOB", gob("level one"));
    write(dir.path / "df_maps" / "copy.gob", gob("level one"));
    write(dir.path / "DARK.GOB", gob("shipped"));
    write(dir.path / "broken.gob", "GOB\nnope");
    write(dir.path / "notes.txt", gob("text"));
    df::MapLibrary library(dir.path);
    library.refresh();
    const auto maps = library.list();
    REQUIRE_EQ(maps.size(), std::size_t{1});
    CHECK_EQ(maps[0].ref.name, std::string("copy"));
    CHECK(library.find(maps[0].ref).has_value());
}

TEST("an archive's missions come from its level list and its level files") {
    TempDir dir("contents");
    const std::string list = "LEVELS 3\r\nThe Docks, DOCKS, x\r\nThe Mines,  MINES, x\r\nEscape, ESCAPE, x\r\n// end\r\n";
    write(dir.path / "campaign.gob", archive({{"JEDI.LVL", list}, {"DOCKS.LEV", "1"}, {"MINES.LEV", "2"}, {"ESCAPE.LEV", "3"}}));
    const auto campaign = df::mapContents(dir.path / "campaign.gob");
    CHECK_EQ(campaign.levels, std::uint16_t{0b111});
    REQUIRE_EQ(campaign.titles.size(), std::size_t{3});
    CHECK_EQ(campaign.titles[1], std::string("The Mines"));

    // A full list that only replaces one level: just that one is this map's.
    write(dir.path / "partial.gob", archive({{"JEDI.LVL", list}, {"mines.lev", "2"}}));
    CHECK_EQ(df::mapContents(dir.path / "partial.gob").levels, std::uint16_t{0b010});

    // A classic mod without a list replaces campaign missions by name.
    write(dir.path / "replace.gob", archive({{"TALAY.LEV", "x"}, {"ARC.LEV", "y"}}));
    CHECK_EQ(df::mapContents(dir.path / "replace.gob").levels, std::uint16_t{(1 << 1) | (1 << 13)});
    write(dir.path / "assets.gob", archive({{"X.BM", "x"}}));
    CHECK_EQ(df::mapContents(dir.path / "assets.gob").levels, std::uint16_t{1});

    df::MapLibrary library(dir.path);
    library.refresh();
    for (const auto& entry : library.list()) {
        if (entry.ref.name != "campaign") continue;
        CHECK_EQ(entry.ref.levels, std::uint16_t{0b111});
        CHECK_EQ(entry.titles.size(), std::size_t{3});
    }
}

TEST("a guest downloads the selected map from the host over TCP") {
    TempDir host("host"), guest("guest");
    const auto bytes = gob(std::string(300000, 'x') + "end");
    write(host.path / "big.gob", bytes);
    df::MapLibrary hostMaps(host.path), guestMaps(guest.path);
    hostMaps.refresh();
    REQUIRE_EQ(hostMaps.list().size(), std::size_t{1});
    const auto map = hostMaps.list()[0].ref;

    constexpr std::uint16_t port = 38417;
    CoopSession session;
    REQUIRE(session.host(port, Identity{}));
    REQUIRE(session.startWorker());
    session.updateLobbyConfig(Rules{}, 0, 1, map);
    REQUIRE(waitFor([&] { return session.view().lobby.map == map; }));
    MapServer server(session, hostMaps);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    MapDownloader downloader(guestMaps);
    const Endpoint address{0x7f000001u, port};
    auto finished = [&] { return downloader.status().state != MapDownloader::State::downloading; };

    // Only the offered file can be requested.
    auto other = map;
    other.hash[0] ^= 1;
    REQUIRE(downloader.start(address, other));
    REQUIRE(waitFor(finished));
    CHECK(downloader.status().state == MapDownloader::State::failed);

    REQUIRE(downloader.start(address, map));
    REQUIRE(waitFor(finished));
    CHECK(downloader.status().state == MapDownloader::State::done);
    const auto stored = guestMaps.find(map);
    REQUIRE(stored.has_value());
    CHECK_EQ(fs::file_size(*stored), std::uintmax_t{bytes.size()});
    CHECK(df::sha256File(*stored) == map.hash);
    session.stop();
}

TEST("a download never overwrites a different local file with the same name") {
    TempDir dir("collision");
    write(dir.path / "df_maps" / "same.gob", gob("old version"));
    write(dir.path / "incoming.part", gob("new version"));
    df::MapLibrary library(dir.path);
    const auto hash = df::sha256File(dir.path / "incoming.part");
    REQUIRE(hash.has_value());
    const MapRef map{"same", static_cast<std::uint32_t>(fs::file_size(dir.path / "incoming.part")), *hash};
    CHECK(library.install(dir.path / "incoming.part", map));
    CHECK_EQ(library.list().size(), std::size_t{2});
}

DFTEST_MAIN
