#pragma once

#include "df_offsets.h"

namespace df::sdk::sprite {
struct IndexedImage {
    std::uint64_t header;
    std::uint8_t* pixels;
    std::size_t size;
    int width, height;
};
static_assert(offsetof(IndexedImage, pixels) == 0x08);
static_assert(offsetof(IndexedImage, width) == 0x18);

using RegisterCell_t = void (*)(const char* key, const char* path, const Wax* wax, WaxCell* cell);
using DecodeCell_t = void (*)(IndexedImage* image, const Wax* wax, const WaxCell* cell);
using ReadFile_t = std::size_t (*)(void* file, std::uint8_t* buffer, std::size_t size);

inline constexpr Pattern RegisterCell{"RegisterWaxCell",
    "48 89 5C 24 08 4C 89 4C 24 20 48 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 E0 FD FF FF", 0x0F04F0};
inline constexpr Pattern DecodeCell{"DecodeWaxCell",
    "48 89 5C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 81 EC A0 02 00 00 4D 8B F8 4C 8B E9", 0x0EFDA0};
inline constexpr Pattern ReadFile{"ReadGameFile",
    "40 53 55 41 56 48 83 EC 20 49 8B E8 4C 8B F2 48 8B D9 48 85 C9 75 19 41 B8 22 02 00 00", 0x076A80};
inline constexpr DataPattern LevelPalette{"LevelPalette",
    "41 B8 00 03 00 00 48 8D 15 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? 90 48 85 FF 74 09",
    0x55ED30, 9, 13, 0x09A17B};
inline constexpr std::uintptr_t kReadHdPixelsReturn = 0x0F03B3;
} // namespace df::sdk::sprite
