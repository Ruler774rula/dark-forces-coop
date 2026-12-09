#pragma once

#include "net/protocol.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <filesystem>
#include <map>
#include <string_view>

struct ImFont;
struct ImDrawList;
struct ImVec2;

namespace df::ui {

struct GameTexture {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    int width{}, height{};
};

struct RgbaImage {
    std::vector<std::uint8_t> pixels;
    unsigned width{};
    unsigned height{};
    [[nodiscard]] bool valid() const {
        return width > 0 && height > 0 && pixels.size() == std::size_t(width) * std::size_t(height) * 4;
    }
};

// Builds the clean starfield + planet menu background (logo and Moldy Crow removed)
// from DarkEX.kpf purely in memory. Shared by both the Multiplayer overlay and the
// native KEX menu background hook.
RgbaImage loadCleanTitleRgba(const std::filesystem::path& directory);

struct CharacterFrame {
    GameTexture texture;
    int offsetX{}, offsetY{};
    int canvasLeft{}, canvasTop{}, canvasRight{}, canvasBottom{};
    bool flipped{}, pointSampled{true};
};

// The orange bitmap font of the in-game HUD messages (fonts/GLOWING_HI in DarkEX.kpf).
// Widths and positions are in font texels; two texels are one pixel of the original 320x200 HUD.
struct HudFont {
    static constexpr int kHeight = 26;
    struct Glyph { int x{}, width{}; };
    GameTexture sheet; // the glyph row, pre-scaled so linear filtering keeps hard pixels
    int sheetWidth{};
    std::map<char32_t, Glyph> glyphs;

    [[nodiscard]] bool valid() const { return sheet.view && sheetWidth > 0 && !glyphs.empty(); }
    [[nodiscard]] float width(std::string_view utf8) const;
    void draw(ImDrawList& draw, std::string_view utf8, float x, float y, float scaleX, float scaleY,
              std::uint32_t tint) const;
};

class GameAssets {
public:
    void load(const std::filesystem::path& directory, ID3D11Device* device);
    const CharacterFrame* character(unsigned sprite, unsigned pose, unsigned direction, double seconds) const;
    void drawCharacter(ImDrawList& draw, const CharacterFrame& frame, ImVec2 min, ImVec2 max,
                       std::uint32_t tint);

    ImFont* titleFont{};
    ImFont* legendFont{};
    ImFont* menuItemFont{};
    ImFont* barFont{};
    ImFont* heading{};
    ImFont* button{};
    ImFont* body{};
    ImFont* mono{};
    GameTexture title, panel, vaultPanel, greenPanel, miniPopup, dialog, cursor;
    GameTexture confirmBtn, confirmBtnHover, confirmBtnPressed;
    GameTexture arrowLeft, arrowLeftActive, arrowRight, arrowRightActive;
    GameTexture arrowUpDisabled, arrowDownDisabled, sliderMiddle;
    std::array<GameTexture, 3> difficulty;
    std::array<GameTexture, 19> rebelCursor;
    std::array<GameTexture, 19> smallRebelCursor;
    HudFont hudFont;

private:
    struct Animation {
        std::vector<CharacterFrame> frames;
        unsigned fps{1};
    };
    void loadCharacterSprites(const std::filesystem::path& directory, ID3D11Device* device);

    std::array<std::array<std::array<Animation, 8>, 3>, net::kSprites.size()> sprites_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> pointSampler_;
};
} // namespace df::ui
