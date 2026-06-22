#pragma once

#include "wal_record.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>

class Logger;

class WALError : public std::runtime_error {
public:
    explicit WALError(const std::string& message);
};

struct RecoveryResult {
    std::uint64_t recordsReplayed = 0;
    std::uint64_t bytesTruncated = 0;
};

class WALManager {
public:
    explicit WALManager(
        std::string path,
        Logger& logger,
        std::size_t maximumRecordSize = 64 * 1024);
    ~WALManager();

    WALManager(const WALManager&) = delete;
    WALManager& operator=(const WALManager&) = delete;

    void open();
    RecoveryResult recover(
        const std::function<void(const WALRecord&)>& applyRecord);
    std::uint64_t appendAndSync(
        WALOperation operation,
        const std::string& key,
        const std::string& value = {});
    void close();

    [[nodiscard]] bool isHealthy() const;
    [[nodiscard]] const std::string& path() const;

private:
    void ensureOpen() const;
    void acquireFileLock();
    void syncParentDirectoryIfCreated(bool fileExisted);
    void truncateTail(std::uint64_t validBytes, std::uint64_t fileSize);
    void markUnhealthy(const std::string& message);
    static void writeAll(int descriptor, const std::string& data);
    static void syncFile(int descriptor);

    std::string path_;
    Logger& logger_;
    std::size_t maximumRecordSize_;

    mutable std::mutex mutex_;
    int descriptor_ = -1;
    std::uint64_t nextSequence_ = 1;
    std::atomic<bool> healthy_{true};
    bool recoveryCompleted_ = false;
};
