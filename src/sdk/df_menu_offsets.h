// Main menu and menu-to-mission symbols. Companion to df_offsets.h, kept apart because
// every symbol here is optional: a miss disables one menu feature, never the gameplay hooks.
//
// Target: khonsu_Shipping_Steam_x64.exe, 5,284,864 bytes, PE timestamp 0x663083B1.
// Every pattern matches exactly once in .text. Static analysis only; see
// docs/menu-and-assets-map.md for the evidence behind each name and offset.
#pragma once

#include "df_offsets.h"

namespace df::sdk::menu {

// ---- layouts ---------------------------------------------------------------
// kexStr: { char sso[16]; char* data; size_t length; size_t capacity; }
inline constexpr std::size_t kKexStrData = 0x10;

// kexDarkMenu::kexDarkBuildSelectableItem, the stack template the menu builders fill in.
// Virtual slot 0 builds the real heap kexDarkMenuSelectableItem from it.
inline constexpr std::size_t kTemplateSize = 0xD8;
inline constexpr std::size_t kTemplateLabel = 0x10;       // kexStr; a leading '$' is localized
inline constexpr std::size_t kTemplateHint = 0x38;        // kexStr
inline constexpr std::size_t kTemplateTargetPanel = 0x60; // int; 0 opens no panel
inline constexpr std::size_t kTemplateName = 0xA8;        // kexStr; lookup key

// kexDarkMenuSelectableItem (0x1E0 bytes)
inline constexpr std::size_t kItemNameData = 0x58;  // char* of the kexStr at 0x48
inline constexpr std::size_t kItemHidden = 0x70;    // u8; set by the panel's on-open callback (0x16EB10)
inline constexpr std::size_t kItemLabel = 0x80;     // kexStr copied from the build template at 0x1584B2
inline constexpr std::size_t kItemHint = 0xA8;      // kexStr copied from the build template at 0x1584C2
inline constexpr std::size_t kItemCallback = 0xD8;  // std::function<void(kexDarkMenuPanel&, unsigned)> storage
inline constexpr std::size_t kItemCallbackImpl = 0x110;

// kexDarkMenuPanel
inline constexpr std::size_t kPanelId = 0x08;       // int; 3 = title (main) menu, 5 = pause menu
inline constexpr std::size_t kPanelItems = 0x50;    // PanelEntry*
inline constexpr std::size_t kPanelCount = 0x5C;    // uint32
inline constexpr std::size_t kPanelSelected = 0x68; // uint32
inline constexpr std::int32_t kMainMenuPanelId = 3;
inline constexpr std::int32_t kPauseMenuPanelId = 5;
inline constexpr std::size_t kPanelSlotStride = 2;  // pointers per entry of the panel array

struct PanelEntry { // kexSharedPtr<kexDarkMenuItem>
    std::byte* item;
    void* refCount;
};

// MSVC std::function implementation object. A callable without state only needs its vtable
// pointer written into the function's inline storage and the impl pointer aimed at it.
struct FuncImplVtable {
    void* (*copy)(const void* self, void* where);
    void* (*move)(void* self, void* where);
    void (*call)(void* self, void* panel, const std::uint32_t* index);
    const void* (*targetType)(const void* self);
    void (*destroy)(void* self, bool deallocate);
    const void* (*get)(const void* self);
};

// ---- function pointer types (Win64 ABI, KEX main thread) -------------------
namespace fn {
using MenuMainBuild_t = void (*)(void* panelTemplate);       // documented only: runs once at startup
using MenuItemTemplateInit_t = void* (*)(void* storage);     // storage: kTemplateSize bytes
using MenuItemTemplateDestroy_t = void (*)(void* storage);
using MenuItemTemplateBuild_t = std::byte* (*)(void* storage); // template vtable slot 0
using KexStrAssign_t = void (*)(void* kexStr, const char* text, std::size_t length);
using MenuPanelAddItem_t = void (*)(void* panel, std::byte* item); // appends, takes ownership
using MenuPanelRebuild_t = void (*)(void* panel);            // recomputes sections and name map
using MenuCloseAll_t = void (*)(bool skipConfigSave);
using TitleDraw_t = void (*)();
using VoiceLanguageCode_t = const char* (*)(); // eng/fra/deu/ita/esp from the active KEX locale
using CvarBool_t = bool (*)(const void* cvar, std::uint32_t slot);
} // namespace fn

// ---- functions -------------------------------------------------------------
namespace pat {
inline constexpr Pattern MenuMainBuild{"MenuMainBuild",
    "48 89 5C 24 10 48 89 74 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 80 F8 FF FF", 0x172D70};
inline constexpr Pattern MenuItemTemplateDestroy{"MenuItemTemplateDestroy",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8D 99 A8 00 00 00", 0x7F7E0};
inline constexpr Pattern KexStrAssign{"KexStrAssign",
    "48 89 6C 24 18 48 89 7C 24 20 41 56 48 83 EC 20 49 8D 40 01", 0x124780};
inline constexpr Pattern MenuPanelAddItem{"MenuPanelAddItem",
    "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8B F2", 0x23CDD0};
inline constexpr Pattern MenuPanelRebuild{"MenuPanelRebuild",
    "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 40 4C 8B F1", 0x23CE70};
inline constexpr Pattern MenuCloseAll{"MenuCloseAll",
    "48 89 5C 24 08 57 48 83 EC 20 0F B6 D9 48 8D 4C 24 38", 0x178ED0};
inline constexpr Pattern TitleDraw{"TitleDraw",
    "40 55 48 8D 6C 24 F0 48 81 EC 10 01 00 00 48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 08 84 C0 0F 84", 0x802E0};
inline constexpr Pattern VoiceLanguageCode{"VoiceLanguageCode",
    "48 83 EC 28 E8 ?? ?? ?? ?? 8B 90 80 00 00 00 83 EA 01 74 3F 83 EA 01 74 2E", 0x11D1B0};
inline constexpr Pattern CvarBool{"CvarBool",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 30 8B F2 48 8B D9 48 8D 2D", 0x1380B0};
} // namespace pat

// ---- referenced addresses --------------------------------------------------
// Resolved with resolveData(): address = match + instrLen + rel32.
namespace data {
// A CALL site: the template constructor's own body is not unique in .text.
inline constexpr DataPattern MenuItemTemplateInit{"MenuItemTemplateInit",
    "E8 ?? ?? ?? ?? 48 8B F8 44 89 78 0C", 0x158EF0, 1, 5, 0x158D62};
// Panel pointer of g_menuPanels[3] (a kexSharedPtr array at 0x700900, stride 0x10).
inline constexpr DataPattern g_mainMenuPanel{"g_mainMenuPanel",
    "48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? BA 04 00 00 00 48 8D 8D 50 15 00 00", 0x700930, 3, 7, 0x175BD9};
inline constexpr DataPattern g_menuCurrentPanel{"g_menuCurrentPanel",
    "48 83 3D ?? ?? ?? ?? 00 75 3F", 0x709B00, 3, 8, 0x11C5DA};
inline constexpr DataPattern g_menuNextPanel{"g_menuNextPanel",
    "48 83 3D ?? ?? ?? ?? 00 75 35", 0x709B08, 3, 8, 0x11C5E4};
// u8: non-zero while the game thread sits in the title/main menu loop (0x80870).
inline constexpr DataPattern g_inTitleScreen{"g_inTitleScreen",
    "44 0F B6 05 ?? ?? ?? ?? 85 C9", 0x54C8D7, 4, 8, 0x17A0D6};
// int: 1-based mission chosen in the menu; non-zero makes the title loop return it.
inline constexpr DataPattern g_menuStartLevel{"g_menuStartLevel",
    "C7 05 ?? ?? ?? ?? 01 00 00 00 B1 01", 0x55E6C8, 2, 10, 0x17D01F};
// u8: skips the briefing. Also ends a mission right after loading, so clear it on load.
inline constexpr DataPattern g_skipBriefing{"g_skipBriefing",
    "38 1D ?? ?? ?? ?? 74 13 33 C9", 0x54C8D3, 2, 6, 0xA1A94};
// u8: zero makes the cutscene player (0x73010) return at once.
inline constexpr DataPattern g_cutscenesEnabled{"g_cutscenesEnabled",
    "80 3D ?? ?? ?? ?? 00 8B D9 0F 84 ?? ?? ?? ??", 0x4886C5, 2, 7, 0x73019};
inline constexpr DataPattern g_pistolOwned{"g_pistolOwned",
    "0F B6 0D ?? ?? ?? ?? 48 8B D0", 0x487DEF, 3, 7, 0xC00F1};
// u8: with g_endMission, leaves the mission for the main menu.
inline constexpr DataPattern g_abortToMenu{"g_abortToMenu",
    "C6 05 ?? ?? ?? ?? 01 48 83 C4 58 C3", 0x7002E8, 2, 7, 0x9EF2B};
// kexRHI* (D3D11 or Vulkan renderer interface) and kexTexture* holding gfx/TitleScreen.png.
inline constexpr DataPattern g_rhi{"g_rhi",
    "48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 08 84 C0 0F 84 60 05 00 00", 0x66B2A8, 3, 7, 0x802EE};
inline constexpr DataPattern g_titleTexture{"g_titleTexture",
    "48 8B 05 ?? ?? ?? ?? C7 45 20 00 00 00 FF 48 85 C0 0F 84", 0x66E358, 3, 7, 0x8045A};
} // namespace data

} // namespace df::sdk::menu
