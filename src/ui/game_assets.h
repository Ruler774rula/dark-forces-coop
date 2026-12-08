#pragma once

#include "net/protocol.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <filesystem>

struct ImFont;
struct ImDrawList;
struct ImVec2;

namespace df::ui {

struct GameTexture {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    int width{}, height{};
};

struct CharacterFrame {
    GameTexture texture;
    int offsetX{}, offsetY{};
    int canvasLeft{}, canvasTop{}, canvasRight{}, canvasBottom{};
    bool flipped{}, pointSampled{true};
};

class GameAssets {
public:
    void load(const std::filesystem::path& directory, ID3D11Device* device);
    const CharacterFrame* character(unsigned sprite, unsigned pose, unsigned direction, double seconds) const;
    void drawCharacter(ImDrawList& draw, const CharacterFrame& frame, ImVec2 min, ImVec2 max,
                       std::uint32_t tint);

    ImFont* titleFont{};
    ImFont* menuItemFont{};
    ImFont* barFont{};
    ImFont* heading{};
    ImFont* button{};
    ImFont* body{};
    ImFont* mono{};
    GameTexture title, panel, vaultPanel, greenPanel, miniPopup, dialog, cursor;
    GameTexture confirmBtn, confirmBtnHover, confirmBtnPressed;
    GameTexture arrowLeft, arrowLeftActive, arrowRight, arrowRightActive;
    std::array<GameTexture, 3> difficulty;
    std::array<GameTexture, 19> rebelCursor;
    std::array<GameTexture, 19> smallRebelCursor;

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
