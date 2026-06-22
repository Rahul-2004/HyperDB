#pragma once

#include <atomic>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>

class Logger;
class Storage;
class WALManager;
struct WALRecord;

class DurableStoreError : public std::runtime_error {
public:
    explicit DurableStoreError(const std::string& message);
};

class DurableStore {
public:
    DurableStore(Storage& storage, WALManager& wal, Logger& logger);

    void recover(const WALRecord& record);
    void put(const std::string& key, const std::string& value);
    std::optional<std::string> get(const std::string& key) const;
    bool remove(const std::string& key);

    [[nodiscard]] bool isWritable() const;
    [[nodiscard]] bool requiresShutdown() const;

private:
    Storage& storage_;
    WALManager& wal_;
    Logger& logger_;
    std::mutex mutationMutex_;
    std::atomic<bool> fatalStorageFailure_{false};
};
