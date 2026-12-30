#pragma once

#include "df_offsets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace df::sdk::clip {

// 3DO view-space frustum clippers in khonsu_Shipping_Steam_x64.exe.
// The shipped clippers use 32-bit fixed16_16 cross products (z1*x0 - z0*x1),
// which overflow signed +/-32768 when a distant polygon straddles a screen edge
// (distance * edgeLength >= ~24500..32768) and project corrupted spikes across the sky.
using ClipFlat_t = std::int32_t (*)(Vec3Fx* verts, std::int32_t count);
using ClipTextured_t = std::int32_t (*)(Vec3Fx* verts, Vec2Fx* uvs, std::int32_t count);
using ClipGouraud_t = std::int32_t (*)(Vec3Fx* verts, fixed16_16* intensities, std::int32_t count);
using ClipTexGouraud_t = std::int32_t (*)(Vec3Fx* verts, Vec2Fx* uvs, fixed16_16* intensities, std::int32_t count);

inline constexpr Pattern ClipFlat{"ClipPolygonFlat",
    "48 89 4C 24 08 55 53 56 41 55 41 57 48 8B EC 48 83 EC 50 83 3D ?? ?? ?? ?? 01",
    0x0C6760};
inline constexpr Pattern ClipTextured{"ClipPolygonTextured",
    "48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 48 "
    "F3 0F 10 05 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? F3 0F 58 05 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? "
    "4C 89 0D ?? ?? ?? ?? 33 D2 48 89 3D ?? ?? ?? ?? 48 89 55 D8",
    0x0C7340};
inline constexpr Pattern ClipGouraud{"ClipPolygonGouraud",
    "48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 48 "
    "F3 0F 10 05 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? F3 0F 58 05 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? "
    "4C 89 0D ?? ?? ?? ?? 33 D2 48 89 3D ?? ?? ?? ?? 48 89 55 E8",
    0x0C8360};
inline constexpr Pattern ClipTexGouraud{"ClipPolygonTexGouraud",
    "44 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 58",
    0x0C92D0};

// Clips a view-space 3DO polygon against the solid walls of the object's home sector and
// returns the list to draw (the input list when no wall cuts it). A mesh much larger than
// its sector gets cut by the infinite plane of a wall it merely touches, at some yaws only.
using ClipToWalls_t = void* (*)(RSector* sector, void* polygon);
inline constexpr Pattern ClipToWalls{"ClipPolygonToSectorWalls",
    "48 89 4C 24 08 55 53 56 41 56 48 8D 6C 24 D8 48 81 EC 28 01 00 00 65 48 8B 04 25 58 00 00 00 "
    "48 8B F2 BA 10 00 00 00 4C 8B 00",
    0x088840};

// Frustum slope globals read by the clippers:
//   X slope (float, dimensionless): *g_clipXSlope0 + *g_clipXSlope1
//   Y top/bot slopes (fixed16_16):  *g_clipYTop / 65536.0, *g_clipYBot / 65536.0
inline constexpr DataPattern ClipXSlope0{"g_clipXSlope0",
    "F3 0F 10 05 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? F3 0F 58 05 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? "
    "4C 89 0D ?? ?? ?? ?? 33 D2 48 89 3D ?? ?? ?? ?? 48 89 55 D8",
    0x568380, 4, 8, 0x0C735D};
inline constexpr DataPattern ClipXSlope1{"g_clipXSlope1",
    "F3 0F 58 05 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 4C 89 0D ?? ?? ?? ?? 33 D2 48 89 3D ?? ?? ?? ?? 48 89 55 D8",
    0x54C930, 4, 8, 0x0C736C};
inline constexpr DataPattern ClipYTop{"g_clipYTop",
    "4C 63 35 ?? ?? ?? ?? 49 63 50 08 49 63 4A 08 45 8B 78 04 49 0F AF D6",
    0x568388, 3, 7, 0x0C7CE0};
inline constexpr DataPattern ClipYBot{"g_clipYBot",
    "48 63 05 ?? ?? ?? ?? 49 63 50 08 49 63 49 08 41 8B 70 04 48 0F AF D0",
    0x568384, 3, 7, 0x0C8040};
inline constexpr DataPattern RenderMode{"g_renderMode",
    "83 3D ?? ?? ?? ?? 01 4C 8D 05 ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? F3 0F 58 05",
    0x56837C, 2, 7, 0x0C6773};
inline constexpr DataPattern FlatNearFlag{"g_flatNearFlag",
    "80 3D ?? ?? ?? ?? 00 B8 00 40 00 00 0F 44 D8 45 33 ED",
    0x487DF7, 2, 7, 0x0C67BA};

// JediModel::radius offset (fixed16_16), verified at 0x1400d3442.
inline constexpr std::size_t kModelRadiusOffset = 0x40;
inline constexpr int kMaxClipVerts = 32;

inline fixed16_16 toFixedClamped(double v) {
    const double clamped = std::clamp(v, -2147483520.0, 2147483520.0);
    return static_cast<fixed16_16>(std::llround(clamped));
}

// 64-bit floating-point Sutherland-Hodgman clipper matching Jedi Engine's exact 5 frustum planes
// (near Z, left X, right X, top Y, bottom Y) without 32-bit fixed16_16 cross-product overflow.
inline std::int32_t clipPolygon3D(Vec3Fx* verts, Vec2Fx* uvs, fixed16_16* intensities, std::int32_t count,
                                  fixed16_16 nearZFx, double scaleX, double slopeTop, double slopeBot) {
    if (!verts || count < 3 || count > kMaxClipVerts) return 0;

    // Fast-path outcode test: 90%+ of polygons are either wholly inside all 5 frustum
    // planes (trivial accept: zero copies, zero rounding) or wholly outside one plane
    // (trivial reject: zero clipping work).
    const double nearZ = static_cast<double>(nearZFx);
    unsigned outOr = 0;
    unsigned outAnd = 0x1Fu;
    for (std::int32_t k = 0; k < count; ++k) {
        const double x = static_cast<double>(verts[k].x);
        const double y = static_cast<double>(verts[k].y);
        const double z = static_cast<double>(verts[k].z);
        const double sxz = scaleX * z;
        unsigned code = 0;
        if (z < nearZ) code |= 1u;
        if (x < -sxz) code |= 2u;
        if (x > sxz) code |= 4u;
        if (y < slopeTop * z) code |= 8u;
        if (y > slopeBot * z) code |= 16u;
        outOr |= code;
        outAnd &= code;
    }
    if (outAnd != 0) return 0;
    if (outOr == 0) return count;

    struct Vert {
        double x, y, z, u, v, i;
    };
    Vert a[kMaxClipVerts], b[kMaxClipVerts];
    for (std::int32_t k = 0; k < count; ++k) {
        a[k] = {
            static_cast<double>(verts[k].x),
            static_cast<double>(verts[k].y),
            static_cast<double>(verts[k].z),
            uvs ? static_cast<double>(uvs[k].x) : 0.0,
            uvs ? static_cast<double>(uvs[k].z) : 0.0,
            intensities ? static_cast<double>(intensities[k]) : 0.0,
        };
    }

    auto* src = a;
    auto* dst = b;
    int n = count;

    auto clipPlane = [&](auto distFn, bool clampNearZ) -> bool {
        int outN = 0;
        for (int k = 0; k < n; ++k) {
            const Vert& p0 = src[k];
            const Vert& p1 = src[(k + 1 == n) ? 0 : (k + 1)];
            const double d0 = distFn(p0);
            const double d1 = distFn(p1);
            if (d0 >= 0.0) {
                if (outN < kMaxClipVerts) dst[outN++] = p0;
            }
            if ((d0 > 0.0 && d1 < 0.0) || (d0 < 0.0 && d1 > 0.0)) {
                const double t = d0 / (d0 - d1);
                Vert mid{
                    p0.x + (p1.x - p0.x) * t,
                    p0.y + (p1.y - p0.y) * t,
                    clampNearZ ? nearZ : (p0.z + (p1.z - p0.z) * t),
                    p0.u + (p1.u - p0.u) * t,
                    p0.v + (p1.v - p0.v) * t,
                    p0.i + (p1.i - p0.i) * t,
                };
                if (outN < kMaxClipVerts) dst[outN++] = mid;
            }
        }
        std::swap(src, dst);
        n = outN;
        return n >= 3;
    };

    // Clip only against planes actually straddled; if near-plane clipped, test all 4 side planes
    // because new vertices created at nearZ may straddle X/Y bounds even when z < 0 did not.
    const bool nearClip = (outOr & 1u) != 0;
    if (nearClip && !clipPlane([&](const Vert& p) { return p.z - nearZ; }, true)) return 0;
    if ((nearClip || (outOr & 2u)) && !clipPlane([&](const Vert& p) { return p.x + scaleX * p.z; }, false)) return 0;
    if ((nearClip || (outOr & 4u)) && !clipPlane([&](const Vert& p) { return scaleX * p.z - p.x; }, false)) return 0;
    if ((nearClip || (outOr & 8u)) && !clipPlane([&](const Vert& p) { return p.y - slopeTop * p.z; }, false)) return 0;
    if ((nearClip || (outOr & 16u)) && !clipPlane([&](const Vert& p) { return slopeBot * p.z - p.y; }, false)) return 0;

    for (int k = 0; k < n; ++k) {
        verts[k].x = toFixedClamped(src[k].x);
        verts[k].y = toFixedClamped(src[k].y);
        verts[k].z = std::max(nearZFx, toFixedClamped(src[k].z));
        if (uvs) {
            uvs[k].x = toFixedClamped(src[k].u);
            uvs[k].z = toFixedClamped(src[k].v);
        }
        if (intensities) {
            intensities[k] = toFixedClamped(src[k].i);
        }
    }
    return n;
}

} // namespace df::sdk::clip
