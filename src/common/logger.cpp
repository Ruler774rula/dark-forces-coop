#include "common/logger.h"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace df {
Logger& Logger::instance() {
    // Keep the logger alive through process teardown, when Windows can terminate
    // worker threads before the DLL is notified. Every file write is flushed.
    static auto* logger = new Logger;
    return *logger;
}
bool Logger::open(const std::filesystem::path& path) {
    std::scoped_lock lock(mutex_);
    file_.close();
    file_.clear();
    file_.open(path, std::ios::app);
    return file_.good();
}
void Logger::write(LogLevel level, std::string_view message) {
    constexpr const char* labels[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    localtime_s(&local, &now);
    std::ostringstream line;
    line << std::put_time(&local, "%Y-%m-%d %H:%M:%S") << " ["
         << labels[static_cast<unsigned>(level)] << "] " << message;
    std::scoped_lock lock(mutex_);
    lines_.push_back(line.str());
    if (lines_.size() > 400) lines_.pop_front();
    if (file_) file_ << lines_.back() << std::endl;
}
std::vector<std::string> Logger::lines() const {
    std::scoped_lock lock(mutex_);
    return {lines_.begin(), lines_.end()};
}
} // namespace df
