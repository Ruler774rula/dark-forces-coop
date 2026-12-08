#pragma once
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace df {
enum class LogLevel { debug, info, warning, error };
class Logger {
public:
    static Logger& instance();
    bool open(const std::filesystem::path& path);
    void write(LogLevel level, std::string_view message);
    [[nodiscard]] std::vector<std::string> lines() const;
private:
    mutable std::mutex mutex_;
    std::deque<std::string> lines_;
    std::ofstream file_;
};
} // namespace df
