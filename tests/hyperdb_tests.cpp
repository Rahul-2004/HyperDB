#include "durable_store.h"
#include "logger.h"
#include "protocol.h"
#include "storage.h"
#include "wal_manager.h"
#include "wal_record.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        path_ = std::filesystem::temp_directory_path() /
            ("hyperdb-tests-" + std::to_string(::getpid()) + "-" +
             std::to_string(counter_++));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::filesystem::path file(const std::string& name) const {
        return path_ / name;
    }

private:
    static std::atomic<unsigned int> counter_;
    std::filesystem::path path_;
};

std::atomic<unsigned int> TemporaryDirectory::counter_{0};

void testProtocolParser() {
    ProtocolParser parser;

    const Request put = parser.parse("put user1 Rahul Kumar");
    require(put.isValid(), "PUT should parse");
    require(put.command == Command::Put, "PUT command mismatch");
    require(put.key == "user1", "PUT key mismatch");
    require(put.value == "Rahul Kumar", "PUT value mismatch");

    require(
        !parser.parse("GET user1 extra").isValid(),
        "GET with extra arguments should fail");
    require(
        !parser.parse("PUT user1").isValid(),
        "PUT without a value should fail");
}

void testWALRecordCodec() {
    const WALRecord original{
        42,
        WALOperation::Put,
        "key%one",
        "line one\tline two\n"};

    std::string encoded = WALRecordCodec::encode(original);
    require(!encoded.empty() && encoded.back() == '\n', "missing newline");
    encoded.pop_back();

    const WALDecodeResult decoded = WALRecordCodec::decode(encoded);
    require(decoded.valid, "encoded WAL record should decode");
    require(decoded.record.sequence == original.sequence, "sequence mismatch");
    require(decoded.record.key == original.key, "key mismatch");
    require(decoded.record.value == original.value, "value mismatch");

    encoded[encoded.size() / 2] =
        encoded[encoded.size() / 2] == 'X' ? 'Y' : 'X';
    require(
        !WALRecordCodec::decode(encoded).valid,
        "corruption should be detected");
}

void testDurableRecovery() {
    TemporaryDirectory directory;
    const std::string walPath = directory.file("wal.log").string();
    std::ostringstream logs;
    Logger logger(logs);

    {
        Storage storage(directory.file("db"));
        WALManager wal(walPath, logger);
        DurableStore store(storage, wal, logger);
        wal.open();
        wal.recover([&store](const WALRecord& record) {
            store.recover(record);
        });

        store.put("user1", "Rahul");
        store.put("user2", "Alice");
        require(store.remove("user1"), "DELETE should find user1");
        wal.close();
    }

    {
        Storage recoveredStorage(directory.file("db"));
        WALManager wal(walPath, logger);
        DurableStore recoveredStore(recoveredStorage, wal, logger);
        wal.open();
        const RecoveryResult result =
            wal.recover([&recoveredStore](const WALRecord& record) {
                recoveredStore.recover(record);
            });

        require(result.recordsReplayed == 3, "expected three replayed records");
        require(
            !recoveredStore.get("user1").has_value(),
            "deleted key should remain deleted");
        require(
            recoveredStore.get("user2") == std::optional<std::string>("Alice"),
            "user2 should recover");
        wal.close();
    }
}

void testIncompleteTailRepair() {
    TemporaryDirectory directory;
    const std::string walPath = directory.file("wal.log").string();
    std::ostringstream logs;
    Logger logger(logs);

    {
        Storage storage(directory.file("db"));
        WALManager wal(walPath, logger);
        DurableStore store(storage, wal, logger);
        wal.open();
        wal.recover([&store](const WALRecord& record) {
            store.recover(record);
        });
        store.put("stable", "value");
        wal.close();
    }

    const auto validSize = std::filesystem::file_size(walPath);
    {
        std::ofstream output(walPath, std::ios::binary | std::ios::app);
        output << "HDB1\t2\tPUT\tbroken";
    }

    Storage storage(directory.file("db"));
    WALManager wal(walPath, logger);
    DurableStore store(storage, wal, logger);
    wal.open();
    const RecoveryResult result =
        wal.recover([&store](const WALRecord& record) {
            store.recover(record);
        });

    require(result.recordsReplayed == 1, "valid record should replay");
    require(result.bytesTruncated > 0, "broken tail should be truncated");
    require(
        std::filesystem::file_size(walPath) == validSize,
        "WAL should return to valid size");
    wal.close();
}

void testMiddleCorruptionStopsRecovery() {
    TemporaryDirectory directory;
    const std::string walPath = directory.file("wal.log").string();
    std::ostringstream logs;
    Logger logger(logs);

    {
        Storage storage(directory.file("db"));
        WALManager wal(walPath, logger);
        DurableStore store(storage, wal, logger);
        wal.open();
        wal.recover([&store](const WALRecord& record) {
            store.recover(record);
        });
        store.put("one", "1");
        store.put("two", "2");
        wal.close();
    }

    {
        std::fstream file(walPath, std::ios::binary | std::ios::in |
                                      std::ios::out);
        file.seekp(0);
        file.put('X');
    }

    Storage storage(directory.file("db"));
    WALManager wal(walPath, logger);
    DurableStore store(storage, wal, logger);
    wal.open();

    bool corruptionDetected = false;
    try {
        wal.recover([&store](const WALRecord& record) {
            store.recover(record);
        });
    } catch (const WALError&) {
        corruptionDetected = true;
    }

    require(corruptionDetected, "middle corruption must stop recovery");
    wal.close();
}

void testConcurrentWrites() {
    TemporaryDirectory directory;
    const std::string walPath = directory.file("wal.log").string();
    std::ostringstream logs;
    Logger logger(logs);
    Storage storage(directory.file("db"));
    WALManager wal(walPath, logger);
    DurableStore store(storage, wal, logger);

    wal.open();
    wal.recover([&store](const WALRecord& record) {
        store.recover(record);
    });

    constexpr int threadCount = 4;
    constexpr int writesPerThread = 10;
    std::vector<std::thread> threads;

    for (int thread = 0; thread < threadCount; ++thread) {
        threads.emplace_back([thread, &store] {
            for (int write = 0; write < writesPerThread; ++write) {
                const std::string key =
                    "key-" + std::to_string(thread) + "-" +
                    std::to_string(write);
                store.put(key, std::to_string(write));
            }
        });
    }

    for (std::thread& thread : threads) {
        thread.join();
    }

    require(
        storage.size() ==
            static_cast<std::size_t>(threadCount * writesPerThread),
        "all concurrent writes should be visible");
    wal.close();

    Storage recoveredStorage(directory.file("db"));
    WALManager recoveredWal(walPath, logger);
    DurableStore recoveredStore(recoveredStorage, recoveredWal, logger);
    recoveredWal.open();
    const RecoveryResult result =
        recoveredWal.recover([&recoveredStore](const WALRecord& record) {
            recoveredStore.recover(record);
        });

    require(
        result.recordsReplayed ==
            static_cast<std::uint64_t>(threadCount * writesPerThread),
        "all concurrent writes should be recoverable");
    require(
        recoveredStorage.size() ==
            static_cast<std::size_t>(threadCount * writesPerThread),
        "recovered state should include every concurrent write");
    recoveredWal.close();
}

void testTombstoneHidesOlderSSTableValue() {
    TemporaryDirectory directory;
    Storage storage(directory.file("db"), 1, 0);

    storage.put("user1", "Rahul", 1);
    storage.waitForFlushes();
    require(
        storage.get("user1") == std::optional<std::string>("Rahul"),
        "flushed PUT should be readable");

    require(storage.remove("user1", 2), "DELETE should observe old value");
    storage.waitForFlushes();

    require(!storage.get("user1").has_value(), "tombstone should hide value");
    require(storage.sstableCount() == 2, "PUT and DELETE should both flush");
}

void testSSTableManifestReload() {
    TemporaryDirectory directory;

    {
        Storage storage(directory.file("db"), 2, 0);
        storage.put("apple", "red", 1);
        storage.put("zebra", "black-white", 2);
        storage.waitForFlushes();
        require(storage.sstableCount() == 1, "expected one flushed SSTable");
    }

    {
        Storage recovered(directory.file("db"), 100, 0);
        require(
            recovered.get("apple") == std::optional<std::string>("red"),
            "manifest reload should expose apple");
        require(
            recovered.get("zebra") ==
                std::optional<std::string>("black-white"),
            "manifest reload should expose zebra");
        require(recovered.sstableCount() == 1, "manifest should load SSTable");
    }
}

void testSparseIndexLookup() {
    TemporaryDirectory directory;
    Storage storage(directory.file("db"), 300, 0);

    for (int index = 0; index < 300; ++index) {
        std::ostringstream key;
        key << "key-" << std::setw(4) << std::setfill('0') << index;
        storage.put(
            key.str(),
            "value-" + std::to_string(index),
            static_cast<std::uint64_t>(index + 1));
    }

    storage.waitForFlushes();

    require(storage.sstableCount() == 1, "large MemTable should flush once");
    require(
        storage.get("key-0256") == std::optional<std::string>("value-256"),
        "sparse index lookup should find key near indexed offset");
    require(
        !storage.get("key-9999").has_value(),
        "sparse index lookup should miss absent key");
}

void testSSTableRecordsAreSorted() {
    TemporaryDirectory directory;
    Storage storage(directory.file("db"), 3, 0);

    storage.put("zebra", "last", 1);
    storage.put("apple", "first", 2);
    storage.put("middle", "center", 3);
    storage.waitForFlushes();

    SSTable table(directory.file("db") / "sst_000001.dat");
    table.open();
    const auto records = table.records();

    require(records.size() == 3, "expected three SSTable records");
    require(records[0].first == "apple", "SSTable record 0 should be sorted");
    require(records[1].first == "middle", "SSTable record 1 should be sorted");
    require(records[2].first == "zebra", "SSTable record 2 should be sorted");
}

void testSequenceNumberWinsAcrossTables() {
    TemporaryDirectory directory;
    Storage storage(directory.file("db"), 1, 0);

    storage.put("conflict", "newer", 10);
    storage.waitForFlushes();
    storage.put("conflict", "older", 5);
    storage.waitForFlushes();

    require(
        storage.get("conflict") == std::optional<std::string>("newer"),
        "highest sequence number should win across SSTables");
}

void testExclusiveWALLock() {
    TemporaryDirectory directory;
    const std::string walPath = directory.file("wal.log").string();
    std::ostringstream logs;
    Logger logger(logs);
    WALManager owner(walPath, logger);

    owner.open();
    owner.recover([](const WALRecord&) {});

    const pid_t child = ::fork();
    require(child >= 0, "fork failed");

    if (child == 0) {
        std::ostringstream childLogs;
        Logger childLogger(childLogs);
        WALManager contender(walPath, childLogger);

        try {
            contender.open();
        } catch (const WALError&) {
            std::_Exit(EXIT_SUCCESS);
        }
        std::_Exit(EXIT_FAILURE);
    }

    int status = 0;
    require(::waitpid(child, &status, 0) == child, "waitpid failed");
    require(
        WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS,
        "second process should not acquire the same WAL");
    owner.close();
}

}  // namespace

int main() {
    try {
        testProtocolParser();
        testWALRecordCodec();
        testDurableRecovery();
        testIncompleteTailRepair();
        testMiddleCorruptionStopsRecovery();
        testConcurrentWrites();
        testTombstoneHidesOlderSSTableValue();
        testSSTableManifestReload();
        testSparseIndexLookup();
        testSSTableRecordsAreSorted();
        testSequenceNumberWinsAcrossTables();
        testExclusiveWALLock();
    } catch (const std::exception& error) {
        std::cerr << "TEST FAILURE: " << error.what() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << "All HyperDB tests passed\n";
    return EXIT_SUCCESS;
}
