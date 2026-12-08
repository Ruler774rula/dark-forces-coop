// Decoder for Dark Forces Remaster actor sprites. Header only, standard library only.
// The binary formats and their evidence are described in docs/menu-and-assets-map.md.
//
//   sprites.gob   NAME.WAX   animation / view / frame tables and 8-bit cells
//   enhanced.gob  NAME.WXX   one 32-bit image per unique WAX cell, at twice the size
//   dark.gob      SECBASE.PAL 6-bit palette for the 8-bit fallback
//
// The .WXX has no tables of its own, so the .WAX is always required.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace df::sdk {

struct DecodedSpriteFrame {
    std::uint32_t width{}, height{};
    std::vector<std::uint8_t> rgba; // width * height * 4, top-down; alpha is 0 or opaque
};

namespace wxx_detail {

using Bytes = std::vector<std::uint8_t>;

inline constexpr std::size_t kSlots = 32;
inline constexpr std::uint32_t kMaxCellSide = 1024, kMaxCanvasSide = 2048;
inline constexpr std::size_t kMaxEntrySize = 64u << 20;

// Out-of-range reads yield zero, which every table treats as "none".
inline std::uint32_t u32(const Bytes& d, std::size_t at) {
    if (at > d.size() || d.size() - at < 4) return 0;
    return std::uint32_t(d[at]) | std::uint32_t(d[at + 1]) << 8 | std::uint32_t(d[at + 2]) << 16 |
           std::uint32_t(d[at + 3]) << 24;
}
inline std::int32_t i32(const Bytes& d, std::size_t at) { return static_cast<std::int32_t>(u32(d, at)); }

inline std::string upper(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return result;
}

// "GOB\n", u32 directory offset; directory: u32 count, then { u32 offset, u32 size, char name[13] }.
inline Bytes readGobEntry(const std::filesystem::path& gob, std::string_view name) {
    std::ifstream file(gob, std::ios::binary);
    Bytes head(8);
    const auto read = [&](std::size_t at, Bytes& out) {
        file.seekg(static_cast<std::streamoff>(at));
        file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        return static_cast<bool>(file);
    };
    if (!file || !read(0, head) || u32(head, 0) != 0x0A424F47u) return {};
    const std::size_t directory = u32(head, 4);
    Bytes count(4);
    if (!read(directory, count) || u32(count, 0) > 100000) return {};
    Bytes table(std::size_t(u32(count, 0)) * 21);
    if (table.empty() || !read(directory + 4, table)) return {};
    const std::string wanted = upper(name);
    for (std::size_t at = 0; at < table.size(); at += 21) {
        const char* raw = reinterpret_cast<const char*>(table.data() + at + 8);
        std::size_t length = 0;
        while (length < 13 && raw[length]) ++length;
        if (upper({raw, length}) != wanted) continue;
        const std::size_t size = u32(table, at + 4);
        if (!size || size > kMaxEntrySize) return {};
        Bytes entry(size);
        if (!read(u32(table, at), entry)) return {};
        return entry;
    }
    return {};
}

struct Frame {
    std::int32_t left{}, top{}; // from the object's anchor, in classic pixels, y down
    bool flip{};
    std::size_t cell{};         // offset in the .WAX
};

inline std::vector<Frame> viewFrames(const Bytes& wax, std::size_t anim, std::size_t view) {
    std::vector<Frame> frames;
    const std::size_t animAt = u32(wax, 0x20 + anim * 4);
    if (!animAt) return frames;
    const std::size_t viewAt = u32(wax, animAt + 0x1C + view * 4);
    if (!viewAt) return frames;
    for (std::size_t i = 0; i < kSlots; ++i) {
        const std::size_t at = u32(wax, viewAt + 0x10 + i * 4);
        if (!at) break;
        const std::size_t cell = u32(wax, at + 0x0C);
        if (!cell) break;
        frames.push_back({i32(wax, at), i32(wax, at + 4), i32(wax, at + 8) != 0, cell});
    }
    return frames;
}

// The engine numbers unique cells in anim, view, frame order (0xF0CE0); that number is
// the image index inside the .WXX.
inline std::vector<std::size_t> cellOrder(const Bytes& wax) {
    std::vector<std::size_t> cells;
    for (std::size_t anim = 0; anim < kSlots && u32(wax, 0x20 + anim * 4); ++anim) {
        const std::size_t animAt = u32(wax, 0x20 + anim * 4);
        for (std::size_t view = 0; view < kSlots && u32(wax, animAt + 0x1C + view * 4); ++view) {
            for (const auto& frame : viewFrames(wax, anim, view)) {
                if (std::find(cells.begin(), cells.end(), frame.cell) == cells.end()) cells.push_back(frame.cell);
            }
        }
    }
    return cells;
}

struct Image {
    std::uint32_t width{}, height{};
    Bytes rgba; // top-down, as seen on screen
};

// Cell header (0x18): width, height, compressed, data size, column table, texture id.
// Pixels are stored by column, bottom to top; index 0 is transparent.
inline Image decodeCell(const Bytes& wax, std::size_t cell, const Bytes& palette) {
    const std::uint32_t width = u32(wax, cell), height = u32(wax, cell + 4);
    const bool compressed = u32(wax, cell + 8) != 0;
    if (!width || !height || width > kMaxCellSide || height > kMaxCellSide || palette.size() < 768) return {};
    Image image{width, height, Bytes(std::size_t(width) * height * 4)};
    const auto put = [&](std::uint32_t x, std::uint32_t y, std::uint8_t index) {
        if (!index) return;
        auto* pixel = &image.rgba[(std::size_t(height - 1 - y) * width + x) * 4];
        for (int c = 0; c < 3; ++c) pixel[c] = static_cast<std::uint8_t>((palette[index * 3 + c] & 63) * 255 / 63);
        pixel[3] = 255;
    };
    for (std::uint32_t x = 0; x < width; ++x) {
        if (!compressed) {
            const std::size_t column = cell + 0x18 + std::size_t(x) * height;
            if (column + height > wax.size()) return {};
            for (std::uint32_t y = 0; y < height; ++y) put(x, y, wax[column + y]);
            continue;
        }
        // Column offsets are relative to the cell. RLE: 0x80|n = n transparent, n = n literals.
        std::size_t at = cell + u32(wax, cell + 0x18 + std::size_t(x) * 4);
        for (std::uint32_t y = 0; y < height;) {
            if (at >= wax.size()) return {};
            const std::uint8_t code = wax[at++];
            const std::uint32_t run = code & 0x80 ? code & 0x7F : code;
            if (!run || run > height - y) return {};
            if (code & 0x80) {
                y += run;
                continue;
            }
            if (at + run > wax.size()) return {};
            for (std::uint32_t i = 0; i < run; ++i) put(x, y++, wax[at++]);
        }
    }
    return image;
}

// .WXX: i32 count, count * u32 image size in dwords, then the images back to back. Each
// is RGBA, top-down, twice the cell size and mirrored horizontally (the engine mirrors
// its classic textures the same way before upload, 0xF04F0).
inline Image decodeHdCell(const Bytes& wxx, const Bytes& wax, std::size_t cell, std::size_t index) {
    const std::uint32_t count = u32(wxx, 0);
    const std::uint32_t width = u32(wax, cell), height = u32(wax, cell + 4);
    if (index >= count || count > 4096 || !width || !height || width > kMaxCellSide || height > kMaxCellSide) return {};
    std::size_t at = 4 + std::size_t(count) * 4;
    for (std::size_t i = 0; i < index; ++i) at += std::size_t(u32(wxx, 4 + i * 4)) * 4;
    const std::size_t size = std::size_t(u32(wxx, 4 + index * 4)) * 4;
    if (size != std::size_t(width) * height * 16 || at > wxx.size() || wxx.size() - at < size) return {};
    Image image{width * 2, height * 2, Bytes(size)};
    for (std::uint32_t y = 0; y < image.height; ++y) {
        for (std::uint32_t x = 0; x < image.width; ++x) {
            const auto* from = &wxx[at + (std::size_t(y) * image.width + (image.width - 1 - x)) * 4];
            // Transparent texels carry stray colours that would bleed when filtered.
            if (from[3]) std::copy_n(from, 4, &image.rgba[(std::size_t(y) * image.width + x) * 4]);
        }
    }
    return image;
}

// Places every frame on one canvas by its insertion point, so an animation does not jitter.
inline std::vector<DecodedSpriteFrame> compose(const std::vector<Frame>& frames, const std::vector<Image>& images,
                                               std::int32_t scale) {
    std::int64_t left = std::numeric_limits<std::int32_t>::max(), top = left, right = -left, bottom = -left;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        left = std::min<std::int64_t>(left, frames[i].left);
        top = std::min<std::int64_t>(top, frames[i].top);
        right = std::max<std::int64_t>(right, frames[i].left + std::int64_t(images[i].width) / scale);
        bottom = std::max<std::int64_t>(bottom, frames[i].top + std::int64_t(images[i].height) / scale);
    }
    const std::int64_t width = (right - left) * scale, height = (bottom - top) * scale;
    if (width <= 0 || height <= 0 || width > kMaxCanvasSide || height > kMaxCanvasSide) return {};
    std::vector<DecodedSpriteFrame> result;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const Image& image = images[i];
        DecodedSpriteFrame out{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                               Bytes(static_cast<std::size_t>(width * height) * 4)};
        const auto originX = static_cast<std::size_t>((frames[i].left - left) * scale);
        const auto originY = static_cast<std::size_t>((frames[i].top - top) * scale);
        for (std::uint32_t y = 0; y < image.height; ++y) {
            for (std::uint32_t x = 0; x < image.width; ++x) {
                const std::uint32_t source = frames[i].flip ? image.width - 1 - x : x;
                std::copy_n(&image.rgba[(std::size_t(y) * image.width + source) * 4], 4,
                            &out.rgba[((originY + y) * out.width + originX + x) * 4]);
            }
        }
        result.push_back(std::move(out));
    }
    return result;
}

} // namespace wxx_detail

// All frames of one animation (actors: 0 walk, 1 attack, 3 die, 5 stand, 12 hurt) seen
// from one view (0..31, 0 = facing the camera). Frames share one size. HD when
// enhanced.gob has a matching .WXX, otherwise the classic sprite. An animation the
// sprite does not have falls back to animation 0 (CRIX has only that one). Returns an
// empty vector if the files are missing or malformed. Reads from disk on every call.
inline std::vector<DecodedSpriteFrame> loadSpritePreviewFrames(
    const std::filesystem::path& gameDir,
    std::string_view spriteBaseName, // "COMMANDO.WAX" or "COMMANDO"
    int animIndex,
    int viewIndex) {
    using namespace wxx_detail;
    const std::string base = upper(spriteBaseName.substr(0, spriteBaseName.find('.')));
    if (base.empty() || viewIndex < 0 || viewIndex >= int(kSlots)) return {};
    const Bytes wax = readGobEntry(gameDir / "sprites.gob", base + ".WAX");
    if (wax.size() < 0x20 + kSlots * 4) return {};
    const auto view = static_cast<std::size_t>(viewIndex);
    std::vector<Frame> frames;
    if (animIndex >= 0 && animIndex < int(kSlots)) frames = viewFrames(wax, static_cast<std::size_t>(animIndex), view);
    if (frames.empty()) frames = viewFrames(wax, 0, view);
    if (frames.empty()) return {};

    std::vector<Image> images;
    if (const Bytes wxx = readGobEntry(gameDir / "enhanced.gob", base + ".WXX"); !wxx.empty()) {
        const auto cells = cellOrder(wax);
        for (const auto& frame : frames) {
            const auto index = static_cast<std::size_t>(std::find(cells.begin(), cells.end(), frame.cell) - cells.begin());
            Image image = decodeHdCell(wxx, wax, frame.cell, index);
            if (image.rgba.empty()) break;
            images.push_back(std::move(image));
        }
        if (images.size() == frames.size()) return compose(frames, images, 2);
        images.clear();
    }
    const Bytes palette = readGobEntry(gameDir / "dark.gob", "SECBASE.PAL");
    for (const auto& frame : frames) {
        Image image = decodeCell(wax, frame.cell, palette);
        if (image.rgba.empty()) return {};
        images.push_back(std::move(image));
    }
    return compose(frames, images, 1);
}

} // namespace df::sdk
