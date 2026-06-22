#include "durable_store.h"

#include "logger.h"
#include "storage.h"
#include "wal_manager.h"
#include "wal_record.h"

#include <cstdint>
#include <exception>

DurableStoreError::DurableStoreError(const std::string& message)
    : std::runtime_error(message) {}

DurableStore::DurableStore(
    Storage& storage,
    WALManager& wal,
    Logger& logger)
    : storage_(storage), wal_(wal), logger_(logger) {}

void DurableStore::recover(const WALRecord& record) {
    storage_.apply(record);
}

void DurableStore::put(
    const std::string& key,
    const std::string& value) {
    std::lock_guard<std::mutex> lock(mutationMutex_);

    if (!isWritable()) {
        throw DurableStoreError("database is read-only");
    }

    const std::uint64_t sequence =
        wal_.appendAndSync(WALOperation::Put, key, value);

    try {
        storage_.put(key, value, sequence);
    } catch (const std::exception& error) {
        fatalStorageFailure_.store(true);
        logger_.error(
            "Fatal storage apply failure after durable PUT: " +
            std::string(error.what()));
        throw DurableStoreError(
            "durable write could not be applied in memory");
    }
}

std::optional<std::string> DurableStore::get(
    const std::string& key) const {
    return storage_.get(key);
}

bool DurableStore::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutationMutex_);

    if (!isWritable()) {
        throw DurableStoreError("database is read-only");
    }

    const bool existed = storage_.get(key).has_value();
    const std::uint64_t sequence =
        wal_.appendAndSync(WALOperation::Delete, key);

    try {
        static_cast<void>(storage_.remove(key, sequence));
        return existed;
    } catch (const std::exception& error) {
        fatalStorageFailure_.store(true);
        logger_.error(
            "Fatal storage apply failure after durable DELETE: " +
            std::string(error.what()));
        throw DurableStoreError(
            "durable write could not be applied in memory");
    }
}

bool DurableStore::isWritable() const {
    return wal_.isHealthy() && storage_.isHealthy() &&
        !fatalStorageFailure_.load();
}

bool DurableStore::requiresShutdown() const {
    return fatalStorageFailure_.load();
}
