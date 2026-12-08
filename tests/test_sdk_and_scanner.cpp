// Pattern scanner unit tests, SDK layout verification (compile-time and
// runtime) and an integration scan of the real Dark Forces Remaster binary.
#include "test_framework.h"

#include "common/pattern_scanner.h"
#include "sdk/df_offsets.h"
#include "sdk/df_types.h"

#include <algorithm>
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
    };
    return patterns;
}

const std::filesystem::path kGameBinary =
    LR"(E:\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster\khonsu_Shipping_Steam_x64.exe)";

} // namespace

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

DFTEST_MAIN
