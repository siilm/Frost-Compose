#include "core/log.hpp"

#include <windows.h>

#include <filesystem>
#include <sstream>

namespace fc::log {

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

Logger::~Logger() {
    shutdown();
}

bool Logger::init(const std::wstring& log_file_path, bool also_debug_output, Level min_level) {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }

    debug_output_ = also_debug_output;
    min_level_ = min_level;
    path_ = log_file_path;

    if (!log_file_path.empty()) {
        std::error_code ec;
        std::filesystem::path p(log_file_path);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path(), ec);
        }
        file_ = _wfopen(log_file_path.c_str(), L"ab");
        if (!file_) {
            return false;
        }
    }
    return true;
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_) {
        std::fflush(file_);
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::flush() {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_) {
        std::fflush(file_);
    }
}

std::wstring Logger::log_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return path_;
}

const char* Logger::level_to_str(Level level) {
    switch (level) {
        case Level::Debug: return "DEBUG";
        case Level::Info:  return "INFO";
        case Level::Warn:  return "WARN";
        case Level::Error: return "ERROR";
    }
    return "INFO";
}

std::string Logger::utc_iso8601_now() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

void Logger::write(Level level,
                   std::string_view subsystem,
                   std::string_view message,
                   const std::vector<Field>& fields) {
    if (static_cast<int>(level) < static_cast<int>(min_level_)) {
        return;
    }

    std::ostringstream oss;
    oss << "[" << utc_iso8601_now() << "] "
        << "[" << level_to_str(level) << "] "
        << "[" << subsystem << "] "
        << message;

    if (!fields.empty()) {
        oss << " |";
        for (const auto& f : fields) {
            oss << " " << f.key << "=" << f.value;
        }
    }
    oss << "\n";

    const std::string line = oss.str();

    std::lock_guard<std::mutex> lk(mu_);
    if (file_) {
        std::fwrite(line.data(), 1, line.size(), file_);
        std::fflush(file_);
    }
    if (debug_output_) {
        OutputDebugStringA(line.c_str());
    }
}

} // namespace fc::log
