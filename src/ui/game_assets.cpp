#include "ui/game_assets.h"

#include "common/character_library.h"
#include "common/logger.h"

#if __has_include("sdk/wxx_decoder.h")
#include "sdk/wxx_decoder.h"
#define DF_HAS_WXX_DECODER
#endif

#include <imgui.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 4096
#include <stb_image.h>

#include <algorithm>
#include <bit>
#include <fstream>
#include <map>
#include <span>
#include <sstream>

namespace df::ui {
namespace {
using Bytes = std::vector<std::uint8_t>;
using Data = std::span<const std::uint8_t>;
using Microsoft::WRL::ComPtr;
constexpr std::size_t kEntryLimit = 32 * 1024 * 1024;
constexpr ImWchar kGlyphs[]{0x20, 0xff, 0x2013, 0x2026, 0x2122, 0x2122, 0};

bool fits(Data bytes, std::size_t offset, std::size_t length) {
    return offset <= bytes.size() && length <= bytes.size() - offset;
}

std::uint32_t little(Data bytes, std::size_t offset, unsigned count = 4) {
    if (!fits(bytes, offset, count)) return 0;
    std::uint32_t value{};
    for (unsigned i = 0; i < count; ++i) value |= std::uint32_t(bytes[offset + i]) << (8 * i);
    return value;
}

// Reads only the directory and requested entries, even for large GOBs.
class ArchiveFile {
public:
    explicit ArchiveFile(const std::filesystem::path& path) : file_(path, std::ios::binary | std::ios::ate) {
        if (file_) size_ = static_cast<std::uint64_t>(file_.tellg());
    }

    [[nodiscard]] std::uint64_t size() const { return size_; }

    Bytes read(std::uint64_t offset, std::size_t length) {
        if (offset > size_ || length > size_ - offset || length > kEntryLimit) return {};
        Bytes bytes(length);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset));
        if (!file_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(length))) return {};
        return bytes;
    }

private:
    std::ifstream file_;
    std::uint64_t size_{};
};

std::uint32_t crc32(Data bytes) {
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            auto crc = static_cast<std::uint32_t>(i);
            for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
            values[i] = crc;
        }
        return values;
    }();
    std::uint32_t crc = 0xffffffffu;
    for (const auto byte : bytes) crc = table[(crc ^ byte) & 0xff] ^ (crc >> 8);
    return ~crc;
}

class StoredZip {
public:
    explicit StoredZip(const std::filesystem::path& path) : file_(path) {
        const auto size = file_.size();
        const auto tailSize = static_cast<std::size_t>(std::min<std::uint64_t>(size, 22 + 65535));
        const auto tail = file_.read(size - tailSize, tailSize);
        if (tail.size() < 22) return;
        std::size_t end = tail.size() - 22;
        for (;;) {
            if (little(tail, end) == 0x06054b50 && end + 22 + little(tail, end + 20, 2) == tail.size()) break;
            if (end == 0) return;
            --end;
        }
        const auto entries = little(tail, end + 10, 2);
        const auto offset = little(tail, end + 16);
        const auto length = little(tail, end + 12);
        if (little(tail, end + 4) != 0 || little(tail, end + 8, 2) != entries ||
            std::uint64_t(offset) + length > size - tailSize + end) return;
        directoryOffset_ = offset;
        const auto directory = file_.read(offset, length);
        std::size_t at{};
        for (std::uint32_t i = 0; i < entries; ++i) {
            if (!fits(directory, at, 46) || little(directory, at) != 0x02014b50) {
                entries_.clear();
                return;
            }
            const auto nameLen = little(directory, at + 28, 2);
            const auto advance = 46 + nameLen + little(directory, at + 30, 2) + little(directory, at + 32, 2);
            if (!fits(directory, at, advance)) {
                entries_.clear();
                return;
            }
            const auto packed = little(directory, at + 20);
            if (!(little(directory, at + 8, 2) & 1) && little(directory, at + 10, 2) == 0 &&
                packed == little(directory, at + 24) && packed <= kEntryLimit &&
                little(directory, at + 34, 2) == 0) {
                std::string name(reinterpret_cast<const char*>(directory.data() + at + 46), nameLen);
                entries_.emplace(std::move(name), Entry{little(directory, at + 42), packed, little(directory, at + 16)});
            }
            at += advance;
        }
    }

    Bytes get(std::string_view name) {
        const auto found = entries_.find(name);
        if (found == entries_.end()) return {};
        const auto [offset, length, crc] = found->second;
        const auto header = file_.read(offset, 30);
        if (header.size() != 30 || little(header, 0) != 0x04034b50 ||
            (little(header, 6, 2) & 1) || little(header, 8, 2) != 0) return {};
        const auto nameLength = little(header, 26, 2);
        const auto nameBytes = file_.read(std::uint64_t(offset) + 30, nameLength);
        if (nameBytes.size() != name.size() || !std::equal(nameBytes.begin(), nameBytes.end(), name.begin())) return {};
        const auto dataOffset = std::uint64_t(offset) + 30 + nameLength + little(header, 28, 2);
        if (dataOffset + length > directoryOffset_) return {};
        auto bytes = file_.read(dataOffset, length);
        if (bytes.size() != length || crc32(bytes) != crc) return {};
        return bytes;
    }

private:
    struct Entry { std::uint32_t offset{}, size{}, crc{}; };
    ArchiveFile file_;
    std::uint32_t directoryOffset_{};
    std::map<std::string, Entry, std::less<>> entries_;
};

class Gob {
public:
    explicit Gob(const std::filesystem::path& path) : file_(path) {
        const auto header = file_.read(0, 8);
        if (little(header, 0) != 0x0a424f47) return;
        const auto index = little(header, 4);
        const auto count = little(file_.read(index, 4), 0);
        if (count > 65536) return;
        const auto directory = file_.read(std::uint64_t(index) + 4, std::size_t(count) * 21);
        for (std::size_t at = 0; fits(directory, at, 21); at += 21) {
            const auto name = reinterpret_cast<const char*>(directory.data() + at + 8);
            std::string key(name, std::find(name, name + 13, '\0'));
            for (auto& ch : key) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            entries_.emplace(std::move(key), Entry{little(directory, at), little(directory, at + 4)});
        }
    }

    Bytes get(std::string_view name) {
        const auto found = entries_.find(name);
        return found == entries_.end() ? Bytes{} : file_.read(found->second.offset, found->second.size);
    }

private:
    struct Entry { std::uint32_t offset{}, size{}; };
    ArchiveFile file_;
    std::map<std::string, Entry, std::less<>> entries_;
};

GameTexture makeTexture(ID3D11Device* device, const std::uint8_t* rgba, unsigned width, unsigned height) {
    if (!rgba || !width || !height) return {};
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{rgba, 4 * width, 0};
    ComPtr<ID3D11Texture2D> texture;
    GameTexture result;
    if (SUCCEEDED(device->CreateTexture2D(&desc, &data, texture.GetAddressOf())) &&
        SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, result.view.GetAddressOf()))) {
        result.width = static_cast<int>(width);
        result.height = static_cast<int>(height);
    }
    return result;
}

GameTexture png(StoredZip& zip, ID3D11Device* device, std::string_view name) {
    const auto bytes = zip.get(name);
    if (bytes.empty()) return {};
    int w{}, h{};
    auto* rgba = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, nullptr, 4);
    auto result = makeTexture(device, rgba, static_cast<unsigned>(w), static_cast<unsigned>(h));
    stbi_image_free(rgba);
    return result;
}

// Removes the baked logo and Moldy Crow ship from gfx/TitleScreen.png in memory,
// replacing that region seamlessly with the real blue starfield sampled from its edges
// while keeping the glowing planet below untouched and DarkEX.kpf unmodified on disk.
RgbaImage buildCleanTitleRgba(StoredZip& zip) {
    const auto bytes = zip.get("gfx/TitleScreen.png");
    if (bytes.empty()) return {};
    int w{}, h{};
    auto* rgba = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, nullptr, 4);
    if (!rgba) return {};
    RgbaImage img;
    img.width = static_cast<unsigned>(w);
    img.height = static_cast<unsigned>(h);
    img.pixels.assign(rgba, rgba + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
    stbi_image_free(rgba);
    if (w >= 1920 && h >= 1080) {
        const float sxScale = static_cast<float>(w) / 3840.0f;
        const float syScale = static_cast<float>(h) / 2160.0f;
        const int x0 = static_cast<int>(1000.0f * sxScale);
        const int x1 = std::min(w - 1, static_cast<int>(3420.0f * sxScale));
        const int tileW = std::max(64, static_cast<int>(940.0f * sxScale));
        const int srcX0 = static_cast<int>(36.0f * sxScale);
        const int srcH = std::max(64, static_cast<int>(1040.0f * syScale));
        const int yShift = static_cast<int>(317.0f * syScale);
        const int feather = std::max(12, static_cast<int>(34.0f * syScale));
        const int yBase = static_cast<int>(1118.0f * syScale);
        const int yRight = static_cast<int>(1152.0f * syScale);
        const int xRightStart = static_cast<int>(2320.0f * sxScale);
        const int xRightEnd = static_cast<int>(2680.0f * sxScale);

        const Bytes orig = img.pixels;
        auto* dst = img.pixels.data();
        for (int x = x0; x < x1; ++x) {
            const float rightT = std::clamp(float(x - xRightStart) / float(std::max(1, xRightEnd - xRightStart)), 0.0f, 1.0f);
            const int yEnd = std::min(h, static_cast<int>(yBase + (yRight - yBase) * rightT));
            float ax = 1.0f;
            if (x < x0 + feather) ax = std::min(ax, float(x - x0) / float(feather));
            if (x > x1 - feather) ax = std::min(ax, float(x1 - x) / float(feather));
            const int rel = x - x0;
            const int tile = rel / tileW;
            int tx = rel % tileW;
            if (tile & 1) tx = tileW - 1 - tx;
            const int sx = std::clamp(srcX0 + tx, 0, w - 1);
            for (int y = 0; y < yEnd; ++y) {
                const float ay = (y < yEnd - feather) ? 1.0f : std::max(0.0f, float(yEnd - y) / float(feather));
                const float a = ax * ay;
                if (a <= 0.0f) continue;
                const int sy = (y + tile * yShift) % srcH;
                const auto srcIdx = (static_cast<std::size_t>(sy) * w + sx) * 4;
                const auto dstIdx = (static_cast<std::size_t>(y) * w + x) * 4;
                if (a >= 0.999f) {
                    dst[dstIdx + 0] = orig[srcIdx + 0];
                    dst[dstIdx + 1] = orig[srcIdx + 1];
                    dst[dstIdx + 2] = orig[srcIdx + 2];
                    dst[dstIdx + 3] = 255;
                } else {
                    for (int c = 0; c < 3; ++c) {
                        const float d = static_cast<float>(orig[dstIdx + c]);
                        const float s = static_cast<float>(orig[srcIdx + c]);
                        dst[dstIdx + c] = static_cast<std::uint8_t>(std::clamp(d + (s - d) * a, 0.0f, 255.0f));
                    }
                    dst[dstIdx + 3] = 255;
                }
            }
        }
    }
    return img;
}

GameTexture cleanTitleBackground(StoredZip& zip, ID3D11Device* device) {
    const auto img = buildCleanTitleRgba(zip);
    if (!img.valid()) return {};
    return makeTexture(device, img.pixels.data(), img.width, img.height);
}

ImFont* font(StoredZip& zip, std::string_view name, float pixels, float rasterHeight, int oversampleH = 1) {
    auto bytes = zip.get(name);
    if (bytes.empty()) return nullptr;
    auto* copy = IM_ALLOC(bytes.size());
    std::copy(bytes.begin(), bytes.end(), static_cast<std::uint8_t*>(copy));
    ImFontConfig cfg;
    // Keep ImGui's layout metrics in screen pixels, but bake the glyphs at menu resolution.
    cfg.OversampleH = oversampleH;
    cfg.OversampleV = 1;
    cfg.RasterizerDensity = rasterHeight / pixels;
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(copy, static_cast<int>(bytes.size()), pixels, &cfg, kGlyphs);
}

// The game bakes Inter Bold once at 24, 32 and 40 px and stretches those sheets to the screen.
// ImGui sizes a font by its line height, which is 1.21 em for Inter.
constexpr float kInterLine = 3408.0f / 2816.0f;
// Menu pixels are taller than wide, like those of the 557x304 datapad panel.
constexpr float kMenuPixelAspect = 2.642f / 2.229f;

ImFont* menuFont(StoredZip& zip, float em, float widthScale) {
    return font(zip, "fonts/Inter-Bold.otf", em * widthScale * kMenuPixelAspect * kInterLine, em * kInterLine);
}

void scaleAdvances(ImFont* f, float xScale, float density) {
    // The game's sheets hold whole-pixel advances, which gives its text slightly looser letters.
    const auto advance = [=](float value) {
        return (density > 0.0f ? std::round(value * density) / density : value) * xScale;
    };
    for (auto& glyph : f->Glyphs) {
        glyph.X0 *= xScale;
        glyph.X1 *= xScale;
        glyph.AdvanceX = advance(glyph.AdvanceX);
    }
    for (auto& value : f->IndexAdvanceX) value = advance(value);
    f->FallbackAdvanceX = advance(f->FallbackAdvanceX);
}

// Condenses a font to the menu's pixel shape. nativeEm is the sheet size of the game's own menu fonts.
void condenseFont(ImFont* f, float nativeEm = 0.0f) {
    if (f) scaleAdvances(f, 1.0f / kMenuPixelAspect, nativeEm * kInterLine / f->FontSize);
}

// WAX cells store indexed pixels in columns. Compressed columns use literal
// runs and transparent skips. Their offsets are relative to the cell header.
GameTexture waxCell(ID3D11Device* device, Data wax, std::size_t cell, Data palette) {
    if (!cell || !fits(wax, cell, 24)) return {};
    const auto w = little(wax, cell);
    const auto h = little(wax, cell + 4);
    const auto compressed = little(wax, cell + 8);
    const auto length = little(wax, cell + 12);
    if (!w || !h || w > 512 || h > 512 || compressed > 1) return {};
    if (compressed && (length < 24 + 4 * w || !fits(wax, cell, length))) return {};
    if (!compressed && !fits(wax, cell + 24, std::size_t(w) * h)) return {};
    const auto bytes = wax.subspan(cell, compressed ? length : 24 + w * h);
    Bytes rgba(std::size_t(w) * h * 4);
    auto pixel = [&](unsigned x, unsigned y, std::uint8_t index) {
        if (!index) return;
        auto* out = rgba.data() + ((h - 1 - y) * w + x) * 4;
        for (unsigned channel = 0; channel < 3; ++channel) {
            const auto value = palette[index * 3u + channel];
            out[channel] = static_cast<std::uint8_t>((value << 2) | (value >> 4));
        }
        out[3] = 255;
    };
    for (unsigned x = 0; x < w; ++x) {
        if (!compressed) {
            for (unsigned y = 0; y < h; ++y) pixel(x, y, bytes[24 + x * h + y]);
            continue;
        }
        std::size_t pos = little(bytes, 24 + 4 * x);
        if (pos < 24 + 4 * w) return {};
        unsigned y{};
        while (y < h) {
            if (!fits(bytes, pos, 1)) return {};
            const unsigned run = bytes[pos++];
            const unsigned count = run & 0x7f;
            if (!count || count > h - y) return {};
            if (run & 0x80) {
                y += count;
                continue;
            }
            if (!fits(bytes, pos, count)) return {};
            for (unsigned i = 0; i < count; ++i) pixel(x, y++, bytes[pos++]);
        }
    }
    return makeTexture(device, rgba.data(), w, h);
}
// KEX .kfont: "mapchar { code x y w h o  // comment ... }". The HUD font is a single row.
HudFont loadHudFont(StoredZip& zip, ID3D11Device* device) {
    HudFont result;
    const auto metrics = zip.get("fonts/GLOWING_HI.kfont");
    std::istringstream lines(std::string(metrics.begin(), metrics.end()));
    bool inMap{};
    int used{};
    for (std::string line; std::getline(lines, line);) {
        if (!inMap) {
            inMap = line.find('{') != std::string::npos;
            continue;
        }
        if (line.find('}') < line.find("//")) break;
        std::istringstream fields(line.substr(0, line.find("//")));
        long code{}, x{}, y{}, w{}, h{};
        if (!(fields >> code >> x >> y >> w >> h) || code < 0 || x < 0 || w < 0 || y != 0 ||
            x + w > 4096) continue;
        result.glyphs[static_cast<char32_t>(code)] = {static_cast<int>(x), static_cast<int>(w)};
        used = std::max(used, static_cast<int>(x + w));
    }
    const auto bytes = zip.get("fonts/GLOWING_HI.png");
    if (bytes.empty() || !used) return {};
    int w{}, h{};
    auto* rgba = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, nullptr, 4);
    if (rgba && w >= used && h >= HudFont::kHeight) {
        constexpr int kScale = 4;
        const int outW = used * kScale, outH = HudFont::kHeight * kScale;
        Bytes pixels(std::size_t(outW) * outH * 4);
        for (int y = 0; y < outH; ++y) {
            for (int x = 0; x < outW; ++x) {
                const auto* source = rgba + (std::size_t(y / kScale) * w + x / kScale) * 4;
                auto* target = pixels.data() + (std::size_t(y) * outW + x) * 4;
                std::copy_n(source, 4, target);
                // The accent marks above the letters (rows 0-7) are tall white and black
                // placeholders: shorten them and paint them in the letter's own colours.
                if (y / kScale >= 8 || !source[3] || source[0] != source[1] || source[1] != source[2] ||
                    (source[0] != 0x00 && source[0] != 0xFF)) continue;
                if (y / kScale < 4) {
                    target[3] = 0;
                    continue;
                }
                const bool fill = source[0] == 0xFF;
                target[0] = fill ? 0xEB : 0x93;
                target[1] = fill ? 0xAB : 0x00;
                target[2] = 0x00;
            }
        }
        result.sheet = makeTexture(device, pixels.data(), outW, outH);
        result.sheetWidth = used;
    }
    stbi_image_free(rgba);
    return result;
}

// Next code point of a UTF-8 string. The font draws capitals and small letters alike but only
// has the accented small ones, so accented capitals map to them.
char32_t hudCodePoint(std::string_view text, std::size_t& at) {
    const auto lead = static_cast<unsigned char>(text[at++]);
    const int extra = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
    char32_t code = extra ? lead & (0x3F >> extra) : lead;
    for (int i = 0; i < extra && at < text.size(); ++i) {
        code = (code << 6) | (static_cast<unsigned char>(text[at++]) & 0x3F);
    }
    if (code >= 0xC0 && code <= 0xDE && code != 0xD7) code += 0x20;
    return code;
}
} // namespace

float HudFont::width(std::string_view utf8) const {
    float total{};
    for (std::size_t at = 0; at < utf8.size();) {
        auto glyph = glyphs.find(hudCodePoint(utf8, at));
        if (glyph == glyphs.end()) glyph = glyphs.find(U' ');
        if (glyph != glyphs.end()) total += static_cast<float>(glyph->second.width + 1);
    }
    return std::max(0.0f, total - 1.0f);
}

void HudFont::draw(ImDrawList& draw, std::string_view utf8, float x, float y, float scaleX, float scaleY,
                   std::uint32_t tint) const {
    if (!valid()) return;
    const auto texture = reinterpret_cast<ImTextureID>(sheet.view.Get());
    for (std::size_t at = 0; at < utf8.size();) {
        const char32_t code = hudCodePoint(utf8, at);
        auto glyph = glyphs.find(code);
        if (glyph == glyphs.end()) glyph = glyphs.find(U' ');
        if (glyph == glyphs.end()) continue;
        const auto [left, w] = glyph->second;
        if (code != U' ' && w > 0) {
            draw.AddImage(texture, {x, y}, {x + w * scaleX, y + kHeight * scaleY},
                          {float(left) / sheetWidth, 0.0f}, {float(left + w) / sheetWidth, 1.0f}, tint);
        }
        x += (w + 1) * scaleX;
    }
}

void GameAssets::load(const std::filesystem::path& directory, ID3D11Device* device) {
    StoredZip zip(directory / L"DarkEX.kpf");
    hudFont = loadHudFont(zip, device);
    // Sheet sizes and scales measured from the native main menu at 1080p.
    titleFont = menuFont(zip, 40.0f, 1.2f);
    menuItemFont = menuFont(zip, 40.0f, 15.0f / 14.0f);
    barFont = menuFont(zip, 24.0f, 9.0f / 7.0f);
    constexpr auto inter = "fonts/Inter-Bold.otf";
    legendFont = font(zip, inter, 30.1f, 32.0f * kInterLine); // square pixels, below the panel
    // Lobby controls keep their size on every screen, so bake them at exactly that size. The extra
    // horizontal samples keep the condensed letters sharp.
    body = font(zip, inter, 19, 19, 3);
    if (!body) {
        ImFontConfig fallback;
        fallback.SizePixels = 19;
        body = ImGui::GetIO().Fonts->AddFontDefault(&fallback);
    }
    heading = font(zip, inter, 24, 24, 3);
    button = font(zip, inter, 21, 21, 3);
    mono = font(zip, "fonts/RobotoMono-Bold.ttf", 16, 16);
    ImGui::GetIO().FontDefault = body;

    if (ImGui::GetIO().Fonts->Build()) {
        condenseFont(titleFont, 40.0f);
        condenseFont(menuItemFont, 40.0f);
        condenseFont(barFont, 24.0f);
        condenseFont(body);
        condenseFont(heading);
        condenseFont(button);
    }

    title = cleanTitleBackground(zip, device);
    panel = png(zip, device, "gfx/menu/main_window.png");
    greenPanel = png(zip, device, "gfx/menu/yesno/panel_green.png");
    miniPopup = png(zip, device, "gfx/menu/mini-popup.png");
    dialog = png(zip, device, "gfx/menu/yesno/panel_dialog.png");
    cursor = png(zip, device, "gfx/jedi-cursor.png");
    confirmBtn = png(zip, device, "gfx/menu/yesno/confirm_button.png");
    confirmBtnHover = png(zip, device, "gfx/menu/yesno/confirm_button_hover.png");
    confirmBtnPressed = png(zip, device, "gfx/menu/yesno/confirm_button_pressed.png");
    arrowLeft = png(zip, device, "gfx/menu/arrow_left.png");
    arrowLeftActive = png(zip, device, "gfx/menu/arrow_left_active.png");
    arrowRight = png(zip, device, "gfx/menu/arrow_right.png");
    arrowRightActive = png(zip, device, "gfx/menu/arrow_right_active.png");
    arrowUpDisabled = png(zip, device, "gfx/menu/arrow_up_disabled.png");
    arrowDownDisabled = png(zip, device, "gfx/menu/arrow_down_disabled.png");
    railTop = png(zip, device, "gfx/menu/field_top_vert.png");
    railMiddle = png(zip, device, "gfx/menu/field_middle_vert.png");
    railBottom = png(zip, device, "gfx/menu/field_bottom_vert.png");
    keyEnter = png(zip, device, "gfx/controller/keyboard/13.png");
    keyEscape = png(zip, device, "gfx/controller/keyboard/27.png");
    padA = png(zip, device, "gfx/controller/xbox/f0002.png");
    padB = png(zip, device, "gfx/controller/xbox/f0001.png");

    constexpr std::array paths{"gfx/menu/MISS_EASY.png", "gfx/menu/MISS_MED.png", "gfx/menu/MISS_HARD.png"};
    for (unsigned i = 0; i < paths.size(); ++i) difficulty[i] = png(zip, device, paths[i]);

    unsigned rebelLoaded{};
    for (unsigned i = 0; i < rebelCursor.size(); ++i) {
        const auto num = std::to_string(i + 1);
        const std::string bigPath = (i == 18) ? "gfx/menu/cursor19.png" : ("gfx/menu/CURSOR" + num + ".png");
        const std::string smallPath = (i == 18) ? "gfx/menu/smallcursor19.png" : ("gfx/menu/SMALLCURSOR" + num + ".png");
        rebelCursor[i] = png(zip, device, bigPath);
        smallRebelCursor[i] = png(zip, device, smallPath);
        if (rebelCursor[i].view) ++rebelLoaded;
    }
    Logger::instance().write(LogLevel::info,
        "Native menu assets loaded: panel=" + std::to_string(panel.view ? 1 : 0) +
        " rebelFrames=" + std::to_string(rebelLoaded));

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxAnisotropy = 1;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&sampler, pointSampler_.GetAddressOf());
    device->GetImmediateContext(context_.GetAddressOf());
    loadCharacterSprites(directory, device);
}

void GameAssets::loadCharacterSprites(const std::filesystem::path& directory, ID3D11Device* device) {
    Gob source(directory / L"sprites.gob");
    Gob levels(directory / L"dark.gob");
    palette_ = levels.get("SECBASE.PAL");
    classicAvailable_ = palette_.size() == 768 && *std::max_element(palette_.begin(), palette_.end()) <= 63;
    device_ = device;
#ifdef DF_HAS_WXX_DECODER
    Gob enhanced(directory / L"enhanced.gob");
#endif
    unsigned classicLoaded{}, hdLoaded{};
    for (unsigned sprite = 0; sprite < net::kSprites.size(); ++sprite) {
        const auto wax = source.get(net::kSprites[sprite]);
        Bytes wxx;
#ifdef DF_HAS_WXX_DECODER
        const std::string_view spriteName = net::kSprites[sprite];
        wxx = enhanced.get(std::string(spriteName.substr(0, spriteName.size() - 3)) + "WXX");
#endif
        const auto hd = buildSprite(sprites_[sprite], wax, wxx);
        if (character(sprite, 0, 0, 0)) {
            if (hd) ++hdLoaded;
            else ++classicLoaded;
        }
    }
    Logger::instance().write(LogLevel::info, "Character previews loaded: " + std::to_string(hdLoaded) +
        " HD, " + std::to_string(classicLoaded) + " classic");
}

// Decodes every viewing angle of the idle, walking and firing sequences. Returns whether it used HD art.
bool GameAssets::buildSprite(SpriteSet& set, const Bytes& wax, const Bytes& wxx) {
    constexpr std::array<unsigned, 3> actions{5, 0, 1};
    if (little(wax, 0) != 0x11000 || !fits(wax, 32, 32 * 4)) return false;
    ID3D11Device* device = device_.Get();
    struct CellTexture { GameTexture texture; bool classic{true}; };
    std::map<std::size_t, CellTexture> cells;
#ifdef DF_HAS_WXX_DECODER
    const auto cellOrder = wxx.empty() ? std::vector<std::size_t>{} : sdk::wxx_detail::cellOrder(wax);
#else
    (void)wxx;
#endif
    const Data palette = palette_;
    bool hd{};
    int left{}, top{}, right{}, bottom{};
    for (unsigned pose = 0; pose < actions.size(); ++pose) {
        auto action = little(wax, 32 + actions[pose] * 4);
        if (!action) action = little(wax, 32);
        if (!action || !fits(wax, action, 156)) continue;
        const auto fps = std::clamp(little(wax, action + 8), 1u, 24u);
        for (unsigned direction = 0; direction < 8; ++direction) {
            const auto angle = direction * 4;
            const auto sequence = little(wax, action + 28 + angle * 4);
            if (!sequence || !fits(wax, sequence, 144)) continue;
            auto& animation = set[pose][direction];
            animation.fps = fps;
            for (unsigned i = 0; i < 32; ++i) {
                const auto frame = little(wax, sequence + 16 + i * 4);
                if (!frame || !fits(wax, frame, 32)) break;
                const auto cell = little(wax, frame + 12);
                const int x = std::bit_cast<std::int32_t>(little(wax, frame));
                const int y = std::bit_cast<std::int32_t>(little(wax, frame + 4));
                if (x < -1024 || x > 1024 || y < -1024 || y > 1024) continue;
                auto [entry, fresh] = cells.try_emplace(cell);
                auto& image = entry->second;
                if (fresh) {
#ifdef DF_HAS_WXX_DECODER
                    const auto found = std::find(cellOrder.begin(), cellOrder.end(), cell);
                    if (found != cellOrder.end()) {
                        const auto index = static_cast<std::size_t>(found - cellOrder.begin());
                        const auto decoded = sdk::wxx_detail::decodeHdCell(wxx, wax, cell, index);
                        if (!decoded.rgba.empty()) {
                            image.texture = makeTexture(device, decoded.rgba.data(), decoded.width, decoded.height);
                            image.classic = !image.texture.view;
                        }
                    }
#endif
                    if (!image.texture.view && classicAvailable_) image.texture = waxCell(device, wax, cell, palette);
                }
                if (!image.texture.view) continue;
                const int factor = image.classic ? 1 : 2;
                left = std::min(left, x);
                top = std::min(top, y);
                right = std::max(right, x + image.texture.width / factor);
                bottom = std::max(bottom, y + image.texture.height / factor);
                hd |= !image.classic;
                CharacterFrame output;
                output.texture = image.texture;
                output.offsetX = x;
                output.offsetY = y;
                output.flipped = little(wax, frame + 8) != 0;
                output.pointSampled = image.classic;
                animation.frames.push_back(std::move(output));
            }
        }
    }
    for (auto& pose : set) {
        for (auto& direction : pose) {
            for (auto& frame : direction.frames) {
                frame.canvasLeft = left;
                frame.canvasTop = top;
                frame.canvasRight = right;
                frame.canvasBottom = bottom;
            }
        }
    }
    return hd;
}

const CharacterFrame* GameAssets::pick(const SpriteSet& set, unsigned pose, unsigned direction, double seconds) {
    if (pose >= 3 || direction >= 8) return nullptr;
    const auto& animations = set[pose];
    for (unsigned angle = 0; angle < 8; ++angle) {
        const auto& animation = animations[(direction + angle) % 8];
        if (!animation.frames.empty()) {
            const auto frame = static_cast<std::size_t>(std::max(0.0, seconds) * animation.fps);
            return &animation.frames[frame % animation.frames.size()];
        }
    }
    return pose == 0 ? nullptr : pick(set, 0, direction, seconds);
}

const CharacterFrame* GameAssets::character(unsigned sprite, unsigned pose, unsigned direction, double seconds) const {
    return sprite < sprites_.size() ? pick(sprites_[sprite], pose, direction, seconds) : nullptr;
}

const CharacterFrame* GameAssets::character(const CharacterEntry& entry, unsigned pose, unsigned direction,
                                            double seconds) {
    auto [found, fresh] = custom_.try_emplace(entry.id);
    if (fresh && device_) {
        // A file the player added: classic art only, decoded once the first time it is shown.
        std::ifstream file(entry.path, std::ios::binary);
        const Bytes wax((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (!wax.empty()) buildSprite(found->second, wax, {});
    }
    return pick(found->second, pose, direction, seconds);
}

void GameAssets::beginPixelArt(ImDrawList& draw) const {
    if (!pointSampler_) return;
    struct Binding { ID3D11DeviceContext* context; ID3D11SamplerState* sampler; };
    Binding binding{context_.Get(), pointSampler_.Get()};
    draw.AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
        const auto& state = *static_cast<const Binding*>(cmd->UserCallbackData);
        state.context->PSSetSamplers(0, 1, &state.sampler);
    }, &binding, sizeof(binding));
}

void GameAssets::endPixelArt(ImDrawList& draw) const {
    if (pointSampler_) draw.AddCallback(ImDrawCallback_ResetRenderState, nullptr);
}

void GameAssets::drawCharacter(ImDrawList& draw, const CharacterFrame& frame, ImVec2 min, ImVec2 max,
                               std::uint32_t tint) {
    if (frame.pointSampled) beginPixelArt(draw);
    draw.AddImage(reinterpret_cast<ImTextureID>(frame.texture.view.Get()), min, max,
                  {frame.flipped ? 1.0f : 0.0f, 0}, {frame.flipped ? 0.0f : 1.0f, 1}, tint);
    if (frame.pointSampled) endPixelArt(draw);
}

RgbaImage loadCleanTitleRgba(const std::filesystem::path& directory) {
    StoredZip zip(directory / "DarkEX.kpf");
    return buildCleanTitleRgba(zip);
}
} // namespace df::ui
