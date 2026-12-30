#include "common/localization.h"

#include <atomic>

namespace df {
namespace {
constexpr const char* kStrings[][5] = {
    {"", "", "", "", ""},
#define DF_TEXT(key, en, es, fr, de, it) {en, es, fr, de, it},
#include "common/strings.inc"
#undef DF_TEXT
};

std::atomic currentLanguage{Language::english};
} // namespace

Language languageFromCode(std::string_view code) {
    if (code == "esp") return Language::spanish;
    if (code == "fra") return Language::french;
    if (code == "deu") return Language::german;
    if (code == "ita") return Language::italian;
    return Language::english;
}

Language gameLanguage() { return currentLanguage.load(std::memory_order_relaxed); }
void setGameLanguage(Language language) { currentLanguage.store(language, std::memory_order_relaxed); }

const char* text(Text key, Language language) {
    return kStrings[static_cast<std::size_t>(key)][static_cast<std::size_t>(language)];
}
} // namespace df
