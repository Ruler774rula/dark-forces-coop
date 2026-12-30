#include "common/pattern_scanner.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <vector>

namespace df {
PatternScanner PatternScanner::mainText() {
    const auto* base = reinterpret_cast<const std::byte*>(GetModuleHandleW(nullptr));
    if (!base) return PatternScanner({});
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        static_cast<unsigned>(dos->e_lfanew) > 4096 - sizeof(IMAGE_NT_HEADERS)) return PatternScanner({});
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC) {
        return PatternScanner({});
    }
    const auto* section = IMAGE_FIRST_SECTION(nt);
    const auto size = nt->OptionalHeader.SizeOfImage;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (std::memcmp(section->Name, ".text\0\0", sizeof(section->Name)) == 0 &&
            section->VirtualAddress < size) {
            const auto length = std::min(section->Misc.VirtualSize, size - section->VirtualAddress);
            return PatternScanner({base + section->VirtualAddress, length});
        }
    }
    return PatternScanner({});
}

const std::byte* PatternScanner::findUnique(std::string_view pattern) const {
    constexpr std::string_view whitespace = " \t\r\n";
    std::vector<int> tokens;
    for (;;) {
        const auto start = pattern.find_first_not_of(whitespace);
        if (start == std::string_view::npos) break;
        pattern.remove_prefix(start);
        const auto end = pattern.find_first_of(whitespace);
        const auto token = pattern.substr(0, end);
        pattern.remove_prefix(token.size());
        if (token == "?" || token == "??") {
            tokens.push_back(-1);
        } else {
            unsigned byte{};
            const auto [last, error] = std::from_chars(token.data(), token.data() + token.size(), byte, 16);
            if (token.size() != 2 || last != token.data() + token.size() || error != std::errc{}) return nullptr;
            tokens.push_back(static_cast<int>(byte));
        }
    }
    if (tokens.empty() || tokens.size() > bytes_.size()) return nullptr;
    const auto fixed = std::find_if(tokens.begin(), tokens.end(), [](int value) { return value >= 0; });
    if (fixed == tokens.end()) return nullptr;
    const auto anchor = static_cast<std::size_t>(fixed - tokens.begin());
    const auto* current = bytes_.data() + anchor;
    const auto* end = bytes_.data() + (bytes_.size() - tokens.size() + anchor + 1);
    const std::byte* unique{};
    while (current < end) {
        const auto* candidate = static_cast<const std::byte*>(std::memchr(current, *fixed, end - current));
        if (!candidate) break;
        const auto* start = candidate - anchor;
        bool matched = true;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i] >= 0 && std::to_integer<int>(start[i]) != tokens[i]) {
                matched = false;
                break;
            }
        }
        if (matched) {
            if (unique) return nullptr;
            unique = start;
        }
        current = candidate + 1;
    }
    return unique;
}
} // namespace df
