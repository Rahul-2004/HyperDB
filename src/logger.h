#pragma once

#include <mutex>
#include <ostream>
#include <string>

enum class LogLevel {
    Debug = 0,
    Info,
    Warning,
    Error
};

class Logger {
public:
    explicit Logger(std::ostream& output, LogLevel minimumLevel = LogLevel::Info);

    void debug(const std::string& message);
    void info(const std::string& message);
    void warning(const std::string& message);
    void error(const std::string& message);

private:
    void write(LogLevel level, const std::string& message);
    static const char* levelName(LogLevel level);

    std::ostream& output_;
    LogLevel minimumLevel_;
    std::mutex mutex_;
};
