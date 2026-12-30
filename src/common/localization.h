#pragma once

#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>

namespace df {
enum class Language : std::uint8_t { english, spanish, french, german, italian };

enum class Text : std::uint16_t {
    None,
#define DF_TEXT(key, en, es, fr, de, it) key,
#include "common/strings.inc"
#undef DF_TEXT
};

Language languageFromCode(std::string_view code);
Language gameLanguage();
void setGameLanguage(Language language);
const char* text(Text key, Language language);
inline const char* english(Text key) { return text(key, Language::english); }
inline const char* tr(Text key) { return text(key, gameLanguage()); }

template<class... Args>
std::string formatText(Language language, Text key, Args... args) {
    const char* format = text(key, language);
    const int size = std::snprintf(nullptr, 0, format, args...);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    std::snprintf(result.data(), result.size() + 1, format, args...);
    return result;
}

template<class... Args>
std::string formatText(Text key, Args... args) {
    return formatText(gameLanguage(), key, args...);
}
} // namespace df
