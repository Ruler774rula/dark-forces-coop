// Pattern scanner unit tests, SDK layout verification (compile-time and
// runtime) and an integration scan of the real Dark Forces Remaster binary.
#include "test_framework.h"

#include "common/localization.h"
#include "common/pattern_scanner.h"
#include "game/engine_interface.h"
#include "game/sprite_tint.h"
#include "net/protocol.h"
#include "sdk/df_clip_offsets.h"
#include "sdk/df_menu_offsets.h"
#include "sdk/df_offsets.h"
#include "sdk/df_sprite_offsets.h"
#include "sdk/df_types.h"
#include "sdk/wxx_decoder.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace df;

// The including translation unit only compiles if every static_assert in the
// SDK headers holds; these duplicates make the intent explicit.
static_assert(sizeof(void*) == 8, "MinGW-w64 x64 only");
static_assert(sizeof(sdk::Allocator) == 0x38);
static_assert(sizeof(sdk::SecObject) == 0x98);
static_assert(offsetof(sdk::SecObject, yaw) == 0x8E);
static_assert(sizeof(sdk::RWall) == 0xE0);
static_assert(sizeof(sdk::RSector) == 0xD0);
static_assert(offsetof(sdk::RSector, maxZ) == 0xCC);
static_assert(sizeof(sdk::Logic) == 0x38);
static_assert(sizeof(sdk::ProjectileLogic) == 0xD8);
static_assert(sizeof(sdk::ItemLogic) == 0x68);
static_assert(sizeof(sdk::DamageModule) == 0xE0);
static_assert(sizeof(sdk::InfElevator) == 0x80);
static_assert(offsetof(sdk::InfElevator, flags) == 0x78);
static_assert(sizeof(sdk::Trigger) == 0x70);
static_assert(offsetof(sdk::PlayerInfo, health) == 0x40);
static_assert(sizeof(sdk::AgentRecord) == 0x37);
static_assert(sdk::kImageBase == 0x140000000ull);

// Main menu layouts documented in df_menu_offsets.h.
static_assert(sdk::menu::kKexStrData == 0x10);
static_assert(sdk::menu::kTemplateSize == 0xD8);
static_assert(sdk::menu::kTemplateLabel == 0x10);
static_assert(sdk::menu::kTemplateHint == 0x38);
static_assert(sdk::menu::kTemplateTargetPanel == 0x60);
static_assert(sdk::menu::kTemplateName == 0xA8);
static_assert(sdk::menu::kItemNameData == 0x58);
static_assert(sdk::menu::kItemCallback == 0xD8);
static_assert(sdk::menu::kItemCallbackImpl == 0x110);
static_assert(sdk::menu::kPanelId == 0x08);
static_assert(sdk::menu::kPanelItems == 0x50);
static_assert(sdk::menu::kPanelCount == 0x5C);
static_assert(sdk::menu::kPanelSelected == 0x68);
static_assert(sdk::menu::kMainMenuPanelId == 3);
static_assert(sizeof(sdk::menu::PanelEntry) == 0x10);
static_assert(sizeof(sdk::menu::FuncImplVtable) == 6 * sizeof(void*));

std::vector<std::byte> bytesOf(std::initializer_list<int> values) {
    std::vector<std::byte> bytes;
    bytes.reserve(values.size());
    for (const int value : values) bytes.push_back(static_cast<std::byte>(value));
    return bytes;
}

std::ptrdiff_t offsetOf(const std::byte* base, const std::byte* match) {
    return match ? match - base : -1;
}

struct PeImage {
    std::uint16_t machine{};
    std::uint32_t timestamp{};
    std::uint16_t optionalMagic{};
    std::uint32_t textRva{};
    std::uint32_t textSize{};
    std::vector<std::byte> text;
};

std::optional<PeImage> loadPeText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return std::nullopt;
    const auto size = static_cast<std::size_t>(input.tellg());
    input.seekg(0);
    std::vector<std::uint8_t> image(size);
    if (!input.read(reinterpret_cast<char*>(image.data()), static_cast<std::streamsize>(size))) {
        return std::nullopt;
    }
    const auto read16 = [&](std::size_t offset) {
        std::uint16_t value{};
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
    };
    const auto read32 = [&](std::size_t offset) {
        std::uint32_t value{};
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
    };
    if (image.size() < 0x40 || read16(0) != 0x5A4D) return std::nullopt; // MZ
    const auto peOffset = static_cast<std::size_t>(read32(0x3C));
    if (peOffset + 24 > image.size() || read32(peOffset) != 0x00004550) return std::nullopt; // PE\0\0
    PeImage result;
    result.machine = read16(peOffset + 4 + 0);
    result.timestamp = read32(peOffset + 4 + 4);
    const auto sectionCount = read16(peOffset + 4 + 2);
    const auto optionalSize = read16(peOffset + 4 + 16);
    const auto optional = peOffset + 24;
    if (optional + 2 > image.size()) return std::nullopt;
    result.optionalMagic = read16(optional);
    if (result.optionalMagic != 0x20B) return std::nullopt; // PE32+
    const auto sections = optional + optionalSize;
    for (std::uint16_t index = 0; index < sectionCount; ++index) {
        const auto header = sections + static_cast<std::size_t>(index) * 40;
        if (header + 40 > image.size()) return std::nullopt;
        if (std::memcmp(image.data() + header, ".text\0\0", 8) != 0) continue;
        const auto virtualSize = read32(header + 8);
        result.textRva = read32(header + 12);
        const auto rawSize = read32(header + 16);
        const auto rawOffset = read32(header + 20);
        result.textSize = std::min(virtualSize, rawSize);
        if (rawOffset + result.textSize > image.size()) return std::nullopt;
        result.text.resize(result.textSize);
        std::memcpy(result.text.data(), image.data() + rawOffset, result.textSize);
        return result;
    }
    return std::nullopt;
}

// Every function the shipping engine bridge resolves.
const std::vector<const sdk::Pattern*>& keyFunctions() {
    static const std::vector<const sdk::Pattern*> patterns = {
        &sdk::pat::KexGameTick, &sdk::pat::PlayerUpdateMovement, &sdk::pat::LevelLoad,
        &sdk::pat::MissionCleanup, &sdk::pat::SectorSendMessage, &sdk::pat::WallSendMessage,
        &sdk::pat::MissionGoalComplete, &sdk::pat::ObjectSendMessage, &sdk::pat::ObjectFree,
        &sdk::pat::ProjectileCreate, &sdk::pat::EffectSpawn, &sdk::pat::PlayerApplyDamage,
        &sdk::pat::PlayerRespawnFromDeathMenu, &sdk::pat::ActorAttackFunc,
        &sdk::pat::ActorAttackFunc2, &sdk::pat::ActorIsPlayerVisible, &sdk::pat::ObjectAllocate,
        &sdk::pat::ObjectSetWax, &sdk::pat::SectorAddObject, &sdk::pat::SectorWhich3D,
        &sdk::pat::SectorWhich2D, &sdk::pat::SectorPointInside, &sdk::pat::FileResolve,
        &sdk::pat::WaxLoad, &sdk::pat::LevelSelect, &sdk::pat::ProjectileSetDirection,
        &sdk::pat::PlayerResetMotion, &sdk::pat::PlayerSetSector, &sdk::pat::PlayerRequestWeapon,
        &sdk::pat::WeaponSetImmediate, &sdk::pat::HudMessage, &sdk::pat::ElevatorUpdatePosition,
        &sdk::pat::ElevatorStartMoving, &sdk::pat::ActorHandleMessage, &sdk::pat::ActorDamageFunc,
        &sdk::pat::PlayerTask,
        &sdk::pat::AutomapDrawPlayer, &sdk::pat::AutomapDrawLine,
        &sdk::pat::AutomapDrawCircle, &sdk::pat::AutomapDrawDot,
        &sdk::pat::AudioPauseAll, &sdk::pat::AudioResumeAll, &sdk::pat::PlayerReadInput,
    };
    return patterns;
}

// Every engine global the shipping bridge resolves.
const std::vector<const sdk::DataPattern*>& keyGlobals() {
    static const std::vector<const sdk::DataPattern*> patterns = {
        &sdk::data::g_paused, &sdk::data::g_playerDead, &sdk::data::g_endMission,
        &sdk::data::g_goals, &sdk::data::g_gameMode, &sdk::data::g_levelIndex,
        &sdk::data::g_levelCount, &sdk::data::g_agentIndex, &sdk::data::g_agentRecords,
        &sdk::data::g_sectorCount, &sdk::data::g_sectors, &sdk::data::g_completeSector,
        &sdk::data::g_curTick, &sdk::data::g_inputBits, &sdk::data::g_invulnUntilTick,
        &sdk::data::g_msg, &sdk::data::g_msgArg1, &sdk::data::g_msgArg2, &sdk::data::g_msgEntity,
        &sdk::data::g_playerObject, &sdk::data::g_eyePosX, &sdk::data::g_eyePosY,
        &sdk::data::g_eyePosZ, &sdk::data::g_playerInfo, &sdk::data::g_health,
        &sdk::data::g_shields, &sdk::data::g_lives, &sdk::data::g_playerYaw,
        &sdk::data::g_playerPitch, &sdk::data::g_playerYPos, &sdk::data::g_playerVelX,
        &sdk::data::g_playerVelY, &sdk::data::g_playerVelZ, &sdk::data::g_curWeapon,
        &sdk::data::g_safeSpot, &sdk::data::g_filePath, &sdk::data::g_hudText,
        &sdk::data::g_hudTextExpireTick, &sdk::data::g_hudTextPriority,
        &sdk::data::g_hudTextDirty, &sdk::data::g_elevators,
        &sdk::data::g_automapActive, &sdk::data::g_remasterMode, &sdk::data::g_pdaActive,
        &sdk::data::g_mapScreenCx, &sdk::data::g_mapScreenCy, &sdk::data::g_mapScaleX,
        &sdk::data::g_mapScaleY, &sdk::data::g_mapX0, &sdk::data::g_mapZ0,
        &sdk::data::g_mapAllLayers, &sdk::data::g_mapLayer, &sdk::data::g_mapZoom,
        &sdk::data::g_automapPalette, &sdk::data::g_playerFrozen, &sdk::data::g_promptCount,
    };
    return patterns;
}

// Every native Main Menu function pattern from df_menu_offsets.h.
const std::vector<const sdk::Pattern*>& menuFunctions() {
    static const std::vector<const sdk::Pattern*> patterns = {
        &sdk::menu::pat::MenuMainBuild,
        &sdk::menu::pat::MenuItemTemplateDestroy,
        &sdk::menu::pat::KexStrAssign,
        &sdk::menu::pat::MenuPanelAddItem,
        &sdk::menu::pat::MenuPanelRebuild,
        &sdk::menu::pat::MenuCloseAll,
        &sdk::menu::pat::TitleDraw,
        &sdk::menu::pat::VoiceLanguageCode,
        &sdk::menu::pat::CvarBool,
    };
    return patterns;
}

// Every native Main Menu global from df_menu_offsets.h.
const std::vector<const sdk::DataPattern*>& menuGlobals() {
    static const std::vector<const sdk::DataPattern*> patterns = {
        &sdk::menu::data::MenuItemTemplateInit,
        &sdk::menu::data::g_mainMenuPanel,
        &sdk::menu::data::g_menuCurrentPanel,
        &sdk::menu::data::g_menuNextPanel,
        &sdk::menu::data::g_inTitleScreen,
        &sdk::menu::data::g_menuStartLevel,
        &sdk::menu::data::g_skipBriefing,
        &sdk::menu::data::g_cutscenesEnabled,
        &sdk::menu::data::g_pistolOwned,
        &sdk::menu::data::g_abortToMenu,
        &sdk::menu::data::g_rhi,
        &sdk::menu::data::g_titleTexture,
    };
    return patterns;
}

const std::filesystem::path kGameBinary =
    LR"(E:\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster\khonsu_Shipping_Steam_x64.exe)";
const std::filesystem::path kGameDirectory =
    LR"(E:\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster)";

// ---- synthetic GOB fixtures (exercise the classic .WAX fallback) -----------
void put32(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint32_t value) {
    REQUIRE(at + 4 <= bytes.size());
    for (int i = 0; i < 4; ++i) bytes[at + static_cast<std::size_t>(i)] =
        static_cast<std::uint8_t>(value >> (8 * i));
}

struct GobEntry {
    std::string name;
    std::vector<std::uint8_t> bytes;
};

std::vector<std::uint8_t> makeGob(const std::vector<GobEntry>& entries) {
    const std::size_t tableAt = 12; // magic + directory offset + count
    const std::size_t dataAt = tableAt + entries.size() * 21;
    std::vector<std::uint8_t> gob(dataAt, 0);
    put32(gob, 0, 0x0A424F47u); // "GOB\n"
    put32(gob, 4, 8);
    put32(gob, 8, static_cast<std::uint32_t>(entries.size()));
    std::size_t offset = dataAt;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        const std::size_t at = tableAt + i * 21;
        put32(gob, at, static_cast<std::uint32_t>(offset));
        put32(gob, at + 4, static_cast<std::uint32_t>(entry.bytes.size()));
        for (std::size_t c = 0; c < entry.name.size() && c < 12; ++c) {
            gob[at + 8 + c] = static_cast<std::uint8_t>(entry.name[c]);
        }
        gob.insert(gob.end(), entry.bytes.begin(), entry.bytes.end());
        offset += entry.bytes.size();
    }
    return gob;
}

// One animation, one view, one uncompressed 2x2 cell, column-major like WAX.
std::vector<std::uint8_t> makeWax() {
    std::vector<std::uint8_t> wax(0x280, 0);
    put32(wax, 0x20, 0x100);          // anim 0 at 0x100
    put32(wax, 0x11C, 0x1A0);         // view 0 at 0x1A0
    put32(wax, 0x1B0, 0x240);         // frame 0 at 0x240
    put32(wax, 0x240, 0);             // left
    put32(wax, 0x244, 0);             // top
    put32(wax, 0x248, 0);             // flip
    put32(wax, 0x24C, 0x260);         // cell at 0x260
    put32(wax, 0x260, 2);             // width
    put32(wax, 0x264, 2);             // height
    put32(wax, 0x268, 0);             // uncompressed
    put32(wax, 0x26C, 4);             // data size
    wax[0x278] = 1;                   // x=0, bottom pixel
    wax[0x279] = 2;                   // x=0, top pixel
    wax[0x27A] = 3;                   // x=1, bottom pixel
    wax[0x27B] = 4;                   // x=1, top pixel
    return wax;
}

struct TempGame {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "df_coop_wax_fallback";
    TempGame() { std::filesystem::create_directories(dir); }
    ~TempGame() {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
};

void writeFile(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    REQUIRE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(static_cast<bool>(out));
}

} // namespace

TEST("all five game languages have valid strings and matching format arguments") {
    constexpr std::array languages{Language::english, Language::spanish, Language::french,
                                    Language::german, Language::italian};
    constexpr std::array keys{
#define DF_TEXT(key, en, es, fr, de, it) Text::key,
#include "common/strings.inc"
#undef DF_TEXT
    };
    const auto formatArguments = [](std::string_view value) {
        std::vector<std::string_view> result;
        std::size_t offset = 0;
        while ((offset = value.find('%', offset)) != std::string_view::npos) {
            const auto start = offset++;
            REQUIRE(offset < value.size());
            if (value[offset] == '%') {
                ++offset;
                continue;
            }
            const auto end = value.find_first_of("sduf", offset);
            REQUIRE(end != std::string_view::npos);
            result.push_back(value.substr(start, end - start + 1));
            offset = end + 1;
        }
        return result;
    };
    for (const auto key : keys) {
        const auto expected = formatArguments(english(key));
        for (const auto language : languages) {
            const std::string_view value = text(key, language);
            CHECK(!value.empty());
            CHECK(net::validUtf8(value));
            CHECK(formatArguments(value) == expected);
        }
    }
    CHECK(languageFromCode("eng") == Language::english);
    CHECK(languageFromCode("esp") == Language::spanish);
    CHECK(languageFromCode("fra") == Language::french);
    CHECK(languageFromCode("deu") == Language::german);
    CHECK(languageFromCode("ita") == Language::italian);
    CHECK(languageFromCode("") == Language::english);
}

TEST("sprite tint keeps RGBA alpha and classic palette transparency and lighting") {
    std::array<std::uint8_t, 8> rgba{80, 120, 160, 255, 200, 150, 100, 128};
    game::tintSpriteRgba(rgba, {0, 0, 255});
    CHECK((rgba == std::array<std::uint8_t, 8>{0, 0, 160, 255, 0, 0, 100, 128}));

    std::array<std::uint8_t, 256 * 3> palette{};
    palette[3 * 4] = palette[3 * 4 + 2] = 63;
    palette[3 * 5 + 2] = 63;
    palette[3 * 40] = palette[3 * 40 + 2] = 63;
    palette[3 * 41 + 2] = 63;
    const auto remap = game::spritePaletteRemap(palette, {0, 0, 255});
    CHECK_EQ(remap[0], 0);
    CHECK_EQ(remap[4], 5);
    CHECK_EQ(remap[40], 41);
}

TEST("the game binary resolves the sprite tint hooks at the expected addresses") {
    if (!std::filesystem::exists(kGameBinary)) return;
    const auto image = loadPeText(kGameBinary);
    REQUIRE(image.has_value());
    const PatternScanner scanner(std::span<const std::byte>(image->text.data(), image->text.size()));
    for (const auto& pattern : {sdk::sprite::RegisterCell, sdk::sprite::DecodeCell, sdk::sprite::ReadFile}) {
        const auto* match = scanner.findUnique(pattern.ida);
        REQUIRE(match);
        CHECK_EQ(image->textRva + std::size_t(match - image->text.data()), pattern.rva);
    }
    const auto& palette = sdk::sprite::LevelPalette;
    const auto* match = scanner.findUnique(palette.ida);
    REQUIRE(match);
    CHECK_EQ(image->textRva + std::size_t(match - image->text.data()), palette.matchRva);
    CHECK_EQ(sdk::resolveData(match, palette) - reinterpret_cast<std::uintptr_t>(image->text.data()) + image->textRva,
             palette.rva);
}

TEST("the game binary resolves the 3D clipper hooks and frustum globals at exact RVAs") {
    if (!std::filesystem::exists(kGameBinary)) return;
    const auto image = loadPeText(kGameBinary);
    REQUIRE(image.has_value());
    const PatternScanner scanner(std::span<const std::byte>(image->text.data(), image->text.size()));
    for (const auto& pattern : {sdk::clip::ClipFlat, sdk::clip::ClipTextured,
                                sdk::clip::ClipGouraud, sdk::clip::ClipTexGouraud,
                                sdk::clip::ClipToWalls}) {
        const auto* match = scanner.findUnique(pattern.ida);
        REQUIRE(match);
        CHECK_EQ(image->textRva + std::size_t(match - image->text.data()), pattern.rva);
    }
    for (const auto& data : {sdk::clip::ClipXSlope0, sdk::clip::ClipXSlope1, sdk::clip::ClipYTop,
                             sdk::clip::ClipYBot, sdk::clip::RenderMode, sdk::clip::FlatNearFlag}) {
        const auto* match = scanner.findUnique(data.ida);
        REQUIRE(match);
        CHECK_EQ(image->textRva + std::size_t(match - image->text.data()), data.matchRva);
        CHECK_EQ(sdk::resolveData(match, data) - reinterpret_cast<std::uintptr_t>(image->text.data()) + image->textRva,
                 data.rva);
    }
}

TEST("64-bit 3D frustum clipper handles distant polygons without fixed16_16 overflow") {
    // Distant mountain quad straddling the 16:9 left frustum edge (x = -1.333 * z) at z = 1200,
    // edge length ~200: |z1*x0 - z0*x1| ~= 320,000 >> 32,768 (would overflow KEX's 32-bit clipper).
    std::array<sdk::Vec3Fx, 32> verts{};
    std::array<sdk::Vec2Fx, 32> uvs{};
    const auto fx = [](double v) { return static_cast<sdk::fixed16_16>(std::llround(v * 65536.0)); };
    verts[0] = {fx(-1800.0), fx(-80.0), fx(1200.0)};
    verts[1] = {fx(-1500.0), fx(-80.0), fx(1200.0)};
    verts[2] = {fx(-1500.0), fx(40.0),  fx(1200.0)};
    verts[3] = {fx(-1800.0), fx(40.0),  fx(1200.0)};
    uvs[0] = {fx(0.0), fx(0.0)};
    uvs[1] = {fx(1.0), fx(0.0)};
    uvs[2] = {fx(1.0), fx(1.0)};
    uvs[3] = {fx(0.0), fx(1.0)};

    const double scaleX = 4.0 / 3.0;
    const int n = sdk::clip::clipPolygon3D(verts.data(), uvs.data(), nullptr, 4,
                                           sdk::kFixedOne, scaleX, -0.75, 0.75);
    REQUIRE_EQ(n, 4);
    for (int i = 0; i < n; ++i) {
        const double x = verts[i].x / 65536.0;
        const double y = verts[i].y / 65536.0;
        const double z = verts[i].z / 65536.0;
        CHECK(z >= 1199.9 && z <= 1200.1);
        CHECK(x >= -scaleX * z - 0.05 && x <= -1499.9);
        CHECK(y >= -80.1 && y <= 40.1);
        const double u = uvs[i].x / 65536.0;
        const double v = uvs[i].z / 65536.0;
        CHECK(u >= 0.66 && u <= 1.01);
        CHECK(v >= -0.01 && v <= 1.01);
    }

    // Polygon completely outside the right frustum is culled cleanly.
    verts[0] = {fx(2000.0), fx(-20.0), fx(1000.0)};
    verts[1] = {fx(2200.0), fx(-20.0), fx(1000.0)};
    verts[2] = {fx(2200.0), fx(20.0),  fx(1000.0)};
    CHECK_EQ(sdk::clip::clipPolygon3D(verts.data(), uvs.data(), nullptr, 3,
                                      sdk::kFixedOne, scaleX, -0.75, 0.75), 0);
}

TEST("pattern scanner finds exact matches") {
    const auto bytes = bytesOf({0x11, 0x22, 0x33, 0x44, 0x55});
    const PatternScanner scanner(bytes);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("11 22 33")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("33 44 55")), 2);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("44")), 3);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("44 55")), 3);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("11")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("aa bb")), -1); // not present
}

TEST("pattern scanner supports single and double byte wildcards") {
    const auto bytes = bytesOf({0x11, 0x22, 0x33, 0x44, 0x55});
    const PatternScanner scanner(bytes);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("11 ?? 33")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("11 ? 33")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("?? 22 33")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("?? ?? 55")), 2);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("? 22")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("? ?? 55")), 2);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("11 ?? ?? ?? 55")), 0);
}

TEST("pattern scanner refuses ambiguous patterns") {
    const auto duplicated = bytesOf({0xAA, 0xBB, 0xCC, 0xAA, 0xBB, 0xCC});
    const PatternScanner scanner(duplicated);
    CHECK_NULL(scanner.findUnique("AA BB"));
    CHECK_NULL(scanner.findUnique("AA BB CC"));
    CHECK_NULL(scanner.findUnique("?? BB CC"));
    // A longer pattern that only matches once is still accepted.
    CHECK_EQ(offsetOf(duplicated.data(), scanner.findUnique("AA BB CC AA BB CC")), 0);
    const auto mixed = bytesOf({0xAA, 0xBB, 0xCC, 0xAA, 0xBB, 0xDD});
    const PatternScanner distinct(mixed);
    CHECK_EQ(offsetOf(mixed.data(), distinct.findUnique("AA BB CC")), 0);
    CHECK_EQ(offsetOf(mixed.data(), distinct.findUnique("AA BB DD")), 3);
}

TEST("pattern scanner returns null for missing or malformed patterns") {
    const auto bytes = bytesOf({0x01, 0x02, 0x03});
    const PatternScanner scanner(bytes);
    CHECK_NULL(scanner.findUnique("04"));
    CHECK_NULL(scanner.findUnique("01 02 03 04")); // longer than the buffer
    CHECK_NULL(scanner.findUnique(""));
    CHECK_NULL(scanner.findUnique("   "));
    CHECK_NULL(scanner.findUnique("??"));
    CHECK_NULL(scanner.findUnique("? ? ?"));
    CHECK_NULL(scanner.findUnique("GG"));
    CHECK_NULL(scanner.findUnique("1"));
    CHECK_NULL(scanner.findUnique("123"));
    CHECK_NULL(scanner.findUnique("01 0"));
    CHECK_NULL(scanner.findUnique("01 GG"));
    const PatternScanner empty(std::span<const std::byte>{});
    CHECK_NULL(empty.findUnique("00"));
    CHECK_NULL(empty.findUnique("??"));
}

TEST("pattern scanner tolerates flexible whitespace and lowercase hex") {
    const auto bytes = bytesOf({0xAA, 0xBB, 0xCC});
    const PatternScanner scanner(bytes);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("aa\tbb\ncc")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("  AA\r\n BB  CC  ")), 0);
    CHECK_EQ(offsetOf(bytes.data(), scanner.findUnique("Aa Bb Cc")), 0);
}

TEST("SDK layouts and constants match the documented engine bytes") {
    CHECK_EQ(sizeof(void*), std::size_t{8});
    CHECK_EQ(sizeof(sdk::Allocator), std::size_t{0x38});
    CHECK_EQ(sizeof(sdk::AllocNode), std::size_t{0x10});
    CHECK_EQ(sizeof(sdk::SecObject), std::size_t{0x98});
    CHECK_EQ(offsetof(sdk::SecObject, type), std::size_t{0x08});
    CHECK_EQ(offsetof(sdk::SecObject, pos), std::size_t{0x18});
    CHECK_EQ(offsetof(sdk::SecObject, asset), std::size_t{0x68});
    CHECK_EQ(offsetof(sdk::SecObject, sector), std::size_t{0x78});
    CHECK_EQ(offsetof(sdk::SecObject, yaw), std::size_t{0x8E});
    CHECK_EQ(sizeof(sdk::RWall), std::size_t{0xE0});
    CHECK_EQ(offsetof(sdk::RWall, infLink), std::size_t{0xB8});
    CHECK_EQ(sizeof(sdk::RSector), std::size_t{0xD0});
    CHECK_EQ(offsetof(sdk::RSector, floorHeight), std::size_t{0x38});
    CHECK_EQ(offsetof(sdk::RSector, objectList), std::size_t{0x88});
    CHECK_EQ(offsetof(sdk::RSector, maxZ), std::size_t{0xCC});
    CHECK_EQ(sizeof(sdk::Logic), std::size_t{0x38});
    CHECK_EQ(sizeof(sdk::ProjectileLogic), std::size_t{0xD8});
    CHECK_EQ(offsetof(sdk::ProjectileLogic, damage), std::size_t{0x3C});
    CHECK_EQ(sizeof(sdk::ItemLogic), std::size_t{0x68});
    CHECK_EQ(sizeof(sdk::DamageModule), std::size_t{0xE0});
    CHECK_EQ(offsetof(sdk::DamageModule, hitPoints), std::size_t{0xC0});
    CHECK_EQ(sizeof(sdk::ActorDispatch), std::size_t{0xB0});
    CHECK_EQ(sizeof(sdk::InfLink), std::size_t{0x28});
    CHECK_EQ(sizeof(sdk::InfStop), std::size_t{0x30});
    CHECK_EQ(sizeof(sdk::InfElevator), std::size_t{0x80});
    CHECK_EQ(offsetof(sdk::InfElevator, value), std::size_t{0x48});
    CHECK_EQ(offsetof(sdk::InfElevator, flags), std::size_t{0x78});
    CHECK_EQ(sizeof(sdk::Trigger), std::size_t{0x70});
    CHECK_EQ(offsetof(sdk::Trigger, enabled), std::size_t{0x48});
    CHECK_EQ(sizeof(sdk::SafeSpot), std::size_t{0x18});
    CHECK_EQ(sizeof(sdk::AgentRecord), std::size_t{0x37});
    CHECK_EQ(offsetof(sdk::PlayerInfo, redKey), std::size_t{0x37});
    CHECK_EQ(offsetof(sdk::PlayerInfo, health), std::size_t{0x40});
    CHECK_EQ(sizeof(sdk::PlayerInfo), std::size_t{0x4C});

    CHECK_EQ(sdk::kImageBase, std::uintptr_t{0x140000000ull});
    CHECK_EQ(sdk::kPeTimestamp, 0x663083B1u);
    CHECK_EQ(sdk::kTicksPerSecond, 144u);
    CHECK_EQ(sdk::kAngleFull, 0x4000);
    CHECK_EQ(sdk::kFixedOne, 0x10000);
    CHECK_NEAR(sdk::fixedToFloat(0x10000), 1.0f, 1e-9);
    CHECK_EQ(sdk::floatToFixed(1.0f), 0x10000);
    CHECK_EQ(sdk::floatToFixed(0.5f), 0x8000);

    // Main Menu layouts and pattern tables.
    CHECK_EQ(sizeof(sdk::menu::PanelEntry), std::size_t{0x10});
    CHECK_EQ(sizeof(sdk::menu::FuncImplVtable), std::size_t{6 * sizeof(void*)});
    CHECK_EQ(sdk::menu::kMainMenuPanelId, 3);
    CHECK_EQ(sdk::menu::kTemplateSize, std::size_t{0xD8});
    CHECK_EQ(sdk::menu::kPanelCount, std::size_t{0x5C});
    CHECK_EQ(menuFunctions().size(), std::size_t{9});
    CHECK_EQ(menuGlobals().size(), std::size_t{12});
    CHECK_EQ(menuFunctions().size() + menuGlobals().size(), std::size_t{21});
    for (const auto* pattern : menuFunctions()) {
        CHECK_NOT_NULL(pattern->name);
        CHECK_NOT_NULL(pattern->ida);
        CHECK_NE(pattern->rva, 0u);
    }
    for (const auto* pattern : menuGlobals()) {
        CHECK_NOT_NULL(pattern->name);
        CHECK_NOT_NULL(pattern->ida);
        CHECK_NE(pattern->rva, 0u);
        CHECK_NE(pattern->instrLen, 0u);
        CHECK_NE(pattern->matchRva, 0u);
    }
}

TEST("resolveData applies the recorded RIP-relative displacement") {
    // 0x48 0x8D 0x0D <disp32>: lea rcx, [rip+disp] with a 7 byte instruction.
    auto bytes = bytesOf({0x48, 0x8D, 0x0D, 0x00, 0x00, 0x00, 0x00, 0xCC, 0xCC});
    const std::int32_t displacement = 0x10;
    std::memcpy(bytes.data() + 3, &displacement, sizeof(displacement));
    const sdk::DataPattern pattern{"synthetic", "", 0, 3, 7, 0};
    const auto resolved = sdk::resolveData(bytes.data(), pattern);
    CHECK_EQ(static_cast<std::int64_t>(resolved) - static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(bytes.data())), 23);
    const std::int32_t negative = -0x10;
    std::memcpy(bytes.data() + 3, &negative, sizeof(negative));
    const auto behind = sdk::resolveData(bytes.data(), pattern);
    CHECK_EQ(static_cast<std::int64_t>(behind) - static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(bytes.data())), -9);
}

TEST("real game binary resolves every bridge pattern at its exact RVA") {
    std::error_code probeError;
    if (!std::filesystem::exists(kGameBinary, probeError) || probeError) {
        std::printf("    skipped: %ls is not installed\n", kGameBinary.c_str());
        return;
    }
    const auto image = loadPeText(kGameBinary);
    REQUIRE(image.has_value());
    CHECK_EQ(image->machine, std::uint16_t{0x8664}); // AMD64
    CHECK_EQ(image->optionalMagic, std::uint16_t{0x20B});
    CHECK_EQ(image->timestamp, sdk::kPeTimestamp);
    CHECK_GT(image->text.size(), std::size_t{1'000'000});
    CHECK_EQ(image->text.size(), std::size_t{image->textSize});

    const PatternScanner scanner(std::span<const std::byte>(image->text.data(), image->text.size()));
    unsigned found = 0;
    for (const auto* pattern : keyFunctions()) {
        const auto* match = scanner.findUnique(pattern->ida);
        ++dftest::state().checks;
        if (!match) {
            dftest::reportFailure(__FILE__, __LINE__,
                std::string("function pattern missing or ambiguous: ") + pattern->name);
            continue;
        }
        ++found;
        const auto rva = static_cast<std::int64_t>(image->textRva) +
            static_cast<std::int64_t>(match - image->text.data());
        CHECK_MSG(rva == static_cast<std::int64_t>(pattern->rva),
                  std::string(pattern->name) + " RVA 0x" + std::to_string(rva) + " != 0x" +
                      std::to_string(pattern->rva));
    }
    for (const auto* pattern : keyGlobals()) {
        const auto* match = scanner.findUnique(pattern->ida);
        ++dftest::state().checks;
        if (!match) {
            dftest::reportFailure(__FILE__, __LINE__,
                std::string("global pattern missing or ambiguous: ") + pattern->name);
            continue;
        }
        ++found;
        const auto matchRva = static_cast<std::int64_t>(image->textRva) +
            static_cast<std::int64_t>(match - image->text.data());
        CHECK_MSG(matchRva == static_cast<std::int64_t>(pattern->matchRva),
                  std::string(pattern->name) + " match RVA 0x" + std::to_string(matchRva) +
                      " != 0x" + std::to_string(pattern->matchRva));
        const auto base = reinterpret_cast<std::uintptr_t>(image->text.data());
        const auto resolved = sdk::resolveData(match, *pattern);
        const auto delta = static_cast<std::int64_t>(resolved) - static_cast<std::int64_t>(base);
        const auto rva = static_cast<std::int64_t>(image->textRva) + delta;
        CHECK_MSG(rva == static_cast<std::int64_t>(pattern->rva),
                  std::string(pattern->name) + " resolved 0x" + std::to_string(rva) +
                      " != 0x" + std::to_string(pattern->rva));
    }
    CHECK_EQ(found, static_cast<unsigned>(keyFunctions().size() + keyGlobals().size()));
    std::printf("    scanned %zu .text bytes, %u bridge patterns resolved\n", image->text.size(), found);

    // Ambiguity and absence are detected on the real image as well.
    CHECK_NULL(scanner.findUnique("48 8B 05"));
    CHECK_NULL(scanner.findUnique("DE AD BE EF DE AD BE EF DE AD BE EF DE AD BE EF"));
}

TEST("real game binary resolves every native main menu pattern at its exact RVA") {
    std::error_code probeError;
    if (!std::filesystem::exists(kGameBinary, probeError) || probeError) {
        std::printf("    skipped: %ls is not installed\n", kGameBinary.c_str());
        return;
    }
    const auto image = loadPeText(kGameBinary);
    REQUIRE(image.has_value());
    CHECK_EQ(image->timestamp, sdk::kPeTimestamp);
    CHECK_EQ(image->machine, std::uint16_t{0x8664});

    const PatternScanner scanner(std::span<const std::byte>(image->text.data(), image->text.size()));
    unsigned found = 0;
    for (const auto* pattern : menuFunctions()) {
        const auto* match = scanner.findUnique(pattern->ida);
        ++dftest::state().checks;
        if (!match) {
            dftest::reportFailure(__FILE__, __LINE__,
                std::string("menu function pattern missing or ambiguous: ") + pattern->name);
            continue;
        }
        ++found;
        const auto rva = static_cast<std::int64_t>(image->textRva) +
            static_cast<std::int64_t>(match - image->text.data());
        CHECK_MSG(rva == static_cast<std::int64_t>(pattern->rva),
                  std::string(pattern->name) + " RVA 0x" + std::to_string(rva) + " != 0x" +
                      std::to_string(pattern->rva));
    }
    for (const auto* pattern : menuGlobals()) {
        const auto* match = scanner.findUnique(pattern->ida);
        ++dftest::state().checks;
        if (!match) {
            dftest::reportFailure(__FILE__, __LINE__,
                std::string("menu global pattern missing or ambiguous: ") + pattern->name);
            continue;
        }
        ++found;
        const auto matchRva = static_cast<std::int64_t>(image->textRva) +
            static_cast<std::int64_t>(match - image->text.data());
        CHECK_MSG(matchRva == static_cast<std::int64_t>(pattern->matchRva),
                  std::string(pattern->name) + " match RVA 0x" + std::to_string(matchRva) +
                      " != 0x" + std::to_string(pattern->matchRva));
        const auto base = reinterpret_cast<std::uintptr_t>(image->text.data());
        const auto resolved = sdk::resolveData(match, *pattern);
        const auto delta = static_cast<std::int64_t>(resolved) - static_cast<std::int64_t>(base);
        const auto rva = static_cast<std::int64_t>(image->textRva) + delta;
        CHECK_MSG(rva == static_cast<std::int64_t>(pattern->rva),
                  std::string(pattern->name) + " resolved 0x" + std::to_string(rva) +
                      " != 0x" + std::to_string(pattern->rva));
    }
    CHECK_EQ(found, static_cast<unsigned>(menuFunctions().size() + menuGlobals().size()));
    CHECK_EQ(found, 21u);
    std::printf("    resolved %u native main menu patterns\n", found);
}

TEST("real game sprites decode to complete RGBA frames through the .WXX decoder") {
    std::error_code probeError;
    if (!std::filesystem::exists(kGameDirectory, probeError) || probeError) {
        std::printf("    skipped: %ls is not installed\n", kGameDirectory.c_str());
        return;
    }
    CHECK(std::filesystem::exists(kGameDirectory / "sprites.gob", probeError));
    CHECK(std::filesystem::exists(kGameDirectory / "enhanced.gob", probeError));
    CHECK(std::filesystem::exists(kGameDirectory / "dark.gob", probeError));

    for (const char* sprite : df::net::kSprites) {
        for (const int anim : {0, 5}) {
            for (const int view : {0, 4}) {
                const auto frames = df::sdk::loadSpritePreviewFrames(kGameDirectory, sprite, anim, view);
                CHECK_MSG(!frames.empty(), std::string("no frames decoded for ") + sprite);
                if (frames.empty()) continue;
                const auto width = frames.front().width;
                const auto height = frames.front().height;
                CHECK_GT(width, 0u);
                CHECK_GT(height, 0u);
                CHECK_LE(width, df::sdk::wxx_detail::kMaxCanvasSide);
                CHECK_LE(height, df::sdk::wxx_detail::kMaxCanvasSide);
                for (const auto& frame : frames) {
                    CHECK_EQ(frame.width, width); // one canvas per animation
                    CHECK_EQ(frame.height, height);
                    const auto expected = std::size_t{width} * height * 4;
                    CHECK_EQ(frame.rgba.size(), expected);
                    if (frame.rgba.size() != expected) continue;
                    std::size_t opaque = 0;
                    for (std::size_t i = 3; i < frame.rgba.size(); i += 4) {
                        opaque += frame.rgba[i] != 0;
                    }
                    CHECK_GT(opaque, std::size_t{0});
                }
            }
        }
    }
}

TEST("sprite preview loader refuses missing games and malformed requests") {
    const std::filesystem::path missing = LR"(C:\definitely-not-a-dark-forces-install)";
    CHECK(df::sdk::loadSpritePreviewFrames(missing, "COMMANDO", 0, 0).empty());
    CHECK(df::sdk::loadSpritePreviewFrames(kGameDirectory, "", 0, 0).empty());
    CHECK(df::sdk::loadSpritePreviewFrames(kGameDirectory, ".WAX", 0, 0).empty());
    CHECK(df::sdk::loadSpritePreviewFrames(kGameDirectory, "COMMANDO", 0, -1).empty());
    CHECK(df::sdk::loadSpritePreviewFrames(kGameDirectory, "COMMANDO", 0, 32).empty());
    CHECK(df::sdk::loadSpritePreviewFrames(kGameDirectory, "NO_SUCH_SPRITE", 0, 0).empty());
}

TEST("classic .WAX cells decode when the enhanced archive lacks the sprite") {
    TempGame game;
    std::vector<std::uint8_t> palette(768, 0);
    palette[3] = 63;                       // index 1: red
    palette[7] = 63;                       // index 2: green
    palette[11] = 63;                      // index 3: blue
    palette[12] = palette[13] = palette[14] = 63; // index 4: white
    writeFile(game.dir / "sprites.gob", makeGob({{"TEST.WAX", makeWax()}}));
    writeFile(game.dir / "dark.gob", makeGob({{"SECBASE.PAL", palette}}));
    writeFile(game.dir / "enhanced.gob", makeGob({{"OTHER.WXX", std::vector<std::uint8_t>(8, 0)}}));

    const auto frames = df::sdk::loadSpritePreviewFrames(game.dir, "TEST.WAX", 0, 0);
    REQUIRE_EQ(frames.size(), std::size_t{1});
    CHECK_EQ(frames[0].width, 2u);
    CHECK_EQ(frames[0].height, 2u);
    REQUIRE_EQ(frames[0].rgba.size(), std::size_t{16});
    const auto pixel = [&](std::size_t index) {
        return std::array<std::uint8_t, 4>{frames[0].rgba[index * 4], frames[0].rgba[index * 4 + 1],
                                           frames[0].rgba[index * 4 + 2], frames[0].rgba[index * 4 + 3]};
    };
    CHECK(pixel(0) == (std::array<std::uint8_t, 4>{0, 255, 0, 255}));   // top-left: index 2
    CHECK(pixel(1) == (std::array<std::uint8_t, 4>{255, 255, 255, 255})); // top-right: index 4
    CHECK(pixel(2) == (std::array<std::uint8_t, 4>{255, 0, 0, 255}));   // bottom-left: index 1
    CHECK(pixel(3) == (std::array<std::uint8_t, 4>{0, 0, 255, 255}));   // bottom-right: index 3

    // A missing animation falls back to animation 0 (CRIX-style sprites).
    const auto fallback = df::sdk::loadSpritePreviewFrames(game.dir, "test", 7, 0);
    REQUIRE_EQ(fallback.size(), std::size_t{1});
    CHECK(fallback[0].rgba == frames[0].rgba);

    // Without the palette the 8-bit cells cannot be decoded at all.
    std::error_code ignored;
    std::filesystem::remove(game.dir / "dark.gob", ignored);
    CHECK(df::sdk::loadSpritePreviewFrames(game.dir, "TEST.WAX", 0, 0).empty());
}

TEST("automap projection matches Jedi Engine screen mapping") {
    df::game::AutomapSnapshot hd;
    hd.active = true;
    hd.remaster = true;
    hd.centerX = 10 * 65536;
    hd.centerZ = 20 * 65536;
    hd.zoom = 2 * 65536; // 2x zoom
    hd.screenCx = 960;
    hd.screenCy = 540;
    hd.scaleX = 1920.0f / 320.0f; // 6.0
    hd.scaleY = 1080.0f / 200.0f; // 5.4

    // Center maps exactly to viewport center.
    const auto c = df::game::projectAutomapPoint(hd, hd.centerX, hd.centerZ, 1920.0f, 1080.0f);
    CHECK(std::abs(c.x - 960.0f) < 0.01f);
    CHECK(std::abs(c.y - 540.0f) < 0.01f);

    // East (+X) maps right (+X screen), North (+Z) maps UP (-Y screen).
    const auto ne = df::game::projectAutomapPoint(hd, 20 * 65536, 30 * 65536, 1920.0f, 1080.0f);
    CHECK(std::abs(ne.x - (960.0f + 10.0f * 6.0f * 2.0f)) < 0.5f);
    CHECK(std::abs(ne.y - (540.0f - 10.0f * 5.4f * 2.0f)) < 0.5f);

    // Classic 320x200 mode scales smoothly to full viewport.
    df::game::AutomapSnapshot classic = hd;
    classic.remaster = false;
    classic.screenCx = 160;
    classic.screenCy = 100;
    classic.scaleX = 1.0f;
    classic.scaleY = 1.0f;
    const auto cc = df::game::projectAutomapPoint(classic, classic.centerX, classic.centerZ, 1920.0f, 1080.0f);
    CHECK(std::abs(cc.x - 960.0f) < 0.01f);
    CHECK(std::abs(cc.y - 540.0f) < 0.01f);
    const auto cne = df::game::projectAutomapPoint(classic, 20 * 65536, 30 * 65536, 1920.0f, 1080.0f);
    CHECK(std::abs(cne.x - (960.0f + 10.0f * 6.0f * 2.0f)) < 0.5f);
    CHECK(std::abs(cne.y - (540.0f - 10.0f * 5.4f * 2.0f)) < 0.5f);
}

DFTEST_MAIN
