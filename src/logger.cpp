#include "logger.h"

#include <chrono>
#include <ctime>
#include <iomanip>

Logger::Logger(std::ostream& output, LogLevel minimumLevel)
    : output_(output), minimumLevel_(minimumLevel) {}

void Logger::debug(const std::string& message) {
    write(LogLevel::Debug, message);
}

void Logger::info(const std::string& message) {
    write(LogLevel::Info, message);
}

void Logger::warning(const std::string& message) {
    write(LogLevel::Warning, message);
}

void Logger::error(const std::string& message) {
    write(LogLevel::Error, message);
}

void Logger::write(LogLevel level, const std::string& message) {
    if (level < minimumLevel_) {
        return;
    }

    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm localTime{};
    localtime_r(&time, &localTime);

    std::lock_guard<std::mutex> lock(mutex_);
    output_ << std::put_time(&localTime, "%Y-%m-%d %H:%M:%S")
            << " [" << levelName(level) << "] " << message << std::endl;
}

const char* Logger::levelName(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:
            return "DEBUG";
        case LogLevel::Info:
            return "INFO";
        case LogLevel::Warning:
            return "WARN";
        case LogLevel::Error:
            return "ERROR";
    }

    return "UNKNOWN";
}
