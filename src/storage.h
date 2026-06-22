#pragma once

#include "wal_record.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

struct ValueEntry {
    std::uint64_t sequenceNumber = 0;
    std::string value;
    bool tombstone = false;
};

struct SSTableMetadata {
    std::string fileName;
    std::string minKey;
    std::string maxKey;
    std::uint64_t entryCount = 0;
    std::uint64_t creationTime = 0;
    std::uint64_t fileSize = 0;
};

class SSTable {
public:
    static constexpr std::size_t kSparseIndexInterval = 128;

    explicit SSTable(std::filesystem::path path);

    void open();
    [[nodiscard]] std::optional<ValueEntry> get(
        const std::string& key) const;
    [[nodiscard]] const SSTableMetadata& metadata() const;
    [[nodiscard]] const std::string& fileName() const;
    [[nodiscard]] std::vector<std::pair<std::string, ValueEntry>>
    records() const;

private:
    struct IndexEntry {
        std::string key;
        std::uint64_t offset = 0;
    };

    static bool readRecord(
        std::istream& input,
        std::string& key,
        ValueEntry& entry);

    std::filesystem::path path_;
    SSTableMetadata metadata_;
    std::vector<IndexEntry> sparseIndex_;
};

class SSTableWriter {
public:
    static std::shared_ptr<SSTable> write(
        const std::filesystem::path& directory,
        std::uint64_t generation,
        const std::map<std::string, ValueEntry>& entries);

    static std::string fileNameForGeneration(std::uint64_t generation);
};

class ManifestManager {
public:
    explicit ManifestManager(std::filesystem::path directory);

    [[nodiscard]] std::vector<std::string> load() const;
    void save(const std::vector<std::string>& sstableFiles) const;
    void removeOrphanedSSTables(
        const std::vector<std::string>& manifestFiles) const;

private:
    [[nodiscard]] std::filesystem::path path() const;

    std::filesystem::path directory_;
};

class Storage {
public:
    explicit Storage(
        std::filesystem::path directory = "hyperdb-data",
        std::size_t memtableMaxEntries = 100000,
        std::size_t memtableMaxBytes = 8 * 1024 * 1024);
    ~Storage();

    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    void put(const std::string& key, const std::string& value);
    void put(
        const std::string& key,
        const std::string& value,
        std::uint64_t sequenceNumber);
    std::optional<std::string> get(const std::string& key) const;
    bool remove(const std::string& key);
    bool remove(const std::string& key, std::uint64_t sequenceNumber);
    void apply(const WALRecord& record);
    std::size_t size() const;
    std::size_t sstableCount() const;
    void waitForFlushes();
    [[nodiscard]] bool isHealthy() const;

private:
    struct FrozenMemTable {
        std::uint64_t generation = 0;
        std::map<std::string, ValueEntry> entries;
    };

    void applyMutation(
        const std::string& key,
        ValueEntry entry);
    void maybeFreezeActiveLocked(
        std::shared_ptr<FrozenMemTable>& frozen);
    void enqueueFlush(std::shared_ptr<FrozenMemTable> frozen);
    void flushWorkerLoop();
    void publishFlushedTable(
        const std::shared_ptr<FrozenMemTable>& frozen,
        std::shared_ptr<SSTable> sstable);
    void loadSSTables();
    std::uint64_t allocateLocalSequence();
    static std::size_t entryBytes(
        const std::string& key,
        const ValueEntry& entry);

    std::filesystem::path directory_;
    ManifestManager manifest_;
    std::size_t memtableMaxEntries_;
    std::size_t memtableMaxBytes_;

    mutable std::shared_mutex mutex_;
    std::map<std::string, ValueEntry> activeMemTable_;
    std::size_t activeMemTableBytes_ = 0;
    std::deque<std::shared_ptr<FrozenMemTable>> immutableMemTables_;
    std::vector<std::shared_ptr<SSTable>> sstablesNewestFirst_;

    mutable std::mutex flushMutex_;
    std::condition_variable flushCondition_;
    std::deque<std::shared_ptr<FrozenMemTable>> flushQueue_;
    bool stopFlushThread_ = false;
    std::thread flushThread_;

    std::atomic<bool> healthy_{true};
    std::atomic<std::uint64_t> nextLocalSequence_{1};
    std::uint64_t nextSSTableGeneration_ = 1;
};
