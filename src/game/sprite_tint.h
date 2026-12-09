#pragma once

#include "net/protocol.h"

#include <limits>
#include <span>

namespace df::game {
inline constexpr net::Color kUntinted{255, 255, 255};
using SpritePalette = std::span<const std::uint8_t, 256 * 3>;

inline std::uint8_t tintChannel(unsigned source, unsigned tint) {
    return static_cast<std::uint8_t>((source * tint + 127) / 255);
}

inline void tintSpriteRgba(std::span<std::uint8_t> pixels, net::Color color) {
    for (std::size_t offset = 0; offset + 3 < pixels.size(); offset += 4) {
        for (std::size_t channel = 0; channel < color.size(); ++channel) {
            pixels[offset + channel] = tintChannel(pixels[offset + channel], color[channel]);
        }
    }
}

inline std::array<std::uint8_t, 256> spritePaletteRemap(SpritePalette palette, net::Color color) {
    std::array<std::uint8_t, 256> remap{}; // index 0 stays transparent
    for (int source = 1; source < 256; ++source) {
        const net::Color target{
            tintChannel(palette[3 * source], color[0]),
            tintChannel(palette[3 * source + 1], color[1]),
            tintChannel(palette[3 * source + 2], color[2])};
        int best = source;
        int minDistance = std::numeric_limits<int>::max();
        // The classic renderer treats indices 1–31 as fullbright.
        const int first = source < 32 ? 1 : 32;
        const int end = source < 32 ? 32 : 256;
        for (int candidate = first; candidate < end; ++candidate) {
            int distance = 0;
            for (std::size_t channel = 0; channel < target.size(); ++channel) {
                const int delta = int(target[channel]) - palette[3 * candidate + channel];
                distance += delta * delta;
            }
            if (distance < minDistance) {
                minDistance = distance;
                best = candidate;
            }
        }
        remap[source] = static_cast<std::uint8_t>(best);
    }
    return remap;
}
} // namespace df::game
