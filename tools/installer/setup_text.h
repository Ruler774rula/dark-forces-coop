#pragma once

#include "common/localization.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

// The installer's own texts, in the same five languages as the game.
namespace df_installer {

enum class Msg : std::uint16_t {
#define SETUP_TEXT(key, en, es, fr, de, it) key,
#include "setup_strings.inc"
#undef SETUP_TEXT
};

struct LanguageInfo {
    df::Language id;
    const wchar_t* code;
    const wchar_t* name;
};

inline constexpr std::array<LanguageInfo, 5> kLanguages{{
    {df::Language::english, L"en", L"English"},
    {df::Language::spanish, L"es", L"Español"},
    {df::Language::french, L"fr", L"Français"},
    {df::Language::german, L"de", L"Deutsch"},
    {df::Language::italian, L"it", L"Italiano"},
}};

// Chosen on the UI thread before any worker starts.
inline df::Language gLanguage = df::Language::english;

inline const wchar_t* Tr(Msg key) {
    static constexpr const wchar_t* kTexts[][5] = {
#define SETUP_TEXT(key, en, es, fr, de, it) {L##en, L##es, L##fr, L##de, L##it},
#include "setup_strings.inc"
#undef SETUP_TEXT
    };
    return kTexts[static_cast<std::size_t>(key)][static_cast<std::size_t>(gLanguage)];
}

inline std::wstring Tr(Msg key, std::initializer_list<std::wstring_view> args) {
    std::wstring out;
    const std::wstring_view format = Tr(key);
    for (std::size_t i = 0; i < format.size(); ++i) {
        const std::size_t index = i + 2 < format.size() && format[i] == L'{' && format[i + 2] == L'}'
                                      ? static_cast<std::size_t>(format[i + 1] - L'0') : args.size();
        if (index < args.size()) {
            out += args.begin()[index];
            i += 2;
        } else {
            out += format[i];
        }
    }
    return out;
}

inline const LanguageInfo& CurrentLanguage() { return kLanguages[static_cast<std::size_t>(gLanguage)]; }

inline bool SetLanguage(std::wstring_view code) {
    for (const auto& language : kLanguages) {
        if (code.substr(0, 2) != language.code) continue;
        gLanguage = language.id;
        return true;
    }
    return false;
}

}  // namespace df_installer
