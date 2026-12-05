#pragma once

#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fc::log {

enum class Level {
    Debug = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3
};

struct Field {
    std::string key;
    std::string value;
};

class Logger {
public:
    static Logger& instance();

    bool init(const std::wstring& log_file_path, bool also_debug_output = true, Level min_level = Level::Debug);
    void shutdown();
    void flush();

    void write(Level level,
               std::string_view subsystem,
               std::string_view message,
               const std::vector<Field>& fields = {});

    std::wstring log_path() const;

private:
    Logger() = default;
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    static const char* level_to_str(Level level);
    static std::string utc_iso8601_now();

    mutable std::mutex mu_;
    FILE* file_ = nullptr;
    std::wstring path_;
    bool debug_output_ = true;
    Level min_level_ = Level::Debug;
};

inline void debug(std::string_view sub, std::string_view msg, const std::vector<Field>& fields = {}) {
    Logger::instance().write(Level::Debug, sub, msg, fields);
}

inline void info(std::string_view sub, std::string_view msg, const std::vector<Field>& fields = {}) {
    Logger::instance().write(Level::Info, sub, msg, fields);
}

inline void warn(std::string_view sub, std::string_view msg, const std::vector<Field>& fields = {}) {
    Logger::instance().write(Level::Warn, sub, msg, fields);
}

inline void error(std::string_view sub, std::string_view msg, const std::vector<Field>& fields = {}) {
    Logger::instance().write(Level::Error, sub, msg, fields);
}

} // namespace fc::log
