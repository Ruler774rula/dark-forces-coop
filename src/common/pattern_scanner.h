#pragma once

#include <cstddef>
#include <span>
#include <string_view>

namespace df {
class PatternScanner {
public:
    explicit PatternScanner(std::span<const std::byte> bytes) : bytes_(bytes) {}
    static PatternScanner mainText();
    [[nodiscard]] const std::byte* findUnique(std::string_view idaPattern) const;
private:
    std::span<const std::byte> bytes_;
};
} // namespace df
