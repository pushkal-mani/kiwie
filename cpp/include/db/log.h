#pragma once
#include <cstdio>

// Minimal logging for development and debugging.
// Not structured, not level-configurable, not JSON.
// Writes one line to stderr with level, file, line, message.
// Upgrade to structured logging if operationally needed.

namespace db
{
    enum class LogLevel
    {
        kInfo,
        kWarn,
        kError
    }; 

    inline void Log(LogLevel level, const char *file, int line, const char *msg)
    {
        const char *logLevel = level == LogLevel::kInfo   ? "INFO"
                               : level == LogLevel::kWarn ? "WARN"
                                                          : "ERROR";

        std::fprintf(stderr, "[%s] %s:%d %s\n", logLevel, file, line, msg);
    }
} // namespace db

#define LOG_INFO(msg)  ::db::Log(::db::LogLevel::kInfo,  __FILE__, __LINE__, (msg))
#define LOG_WARN(msg)  ::db::Log(::db::LogLevel::kWarn,  __FILE__, __LINE__, (msg))
#define LOG_ERROR(msg) ::db::Log(::db::LogLevel::kError, __FILE__, __LINE__, (msg))