#include "durable_store.h"
#include "logger.h"
#include "protocol.h"
#include "server.h"
#include "storage.h"
#include "wal_manager.h"
#include "wal_record.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct TemporaryDirectory {
    TemporaryDirectory() {
        path = std::filesystem::temp_directory_path() /
            ("hyperdb-bench-" + std::to_string(::getpid()) + "-" +
             std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    std::filesystem::path file(const std::string& name) const {
        return path / name;
    }

    std::filesystem::path path;
    static std::atomic<unsigned int> counter;
};

std::atomic<unsigned int> TemporaryDirectory::counter{0};

struct Stats {
    std::string name;
    std::size_t operations = 0;
    double seconds = 0.0;
    double averageMs = 0.0;
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
};

std::string keyFor(std::size_t index) {
    std::ostringstream output;
    output << "key-" << std::setw(8) << std::setfill('0') << index;
    return output.str();
}

std::string valueFor(std::size_t index) {
    return "value-" + std::to_string(index) + "-payload";
}

double elapsedSeconds(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double>(end - start).count();
}

double elapsedMs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

double percentile(std::vector<double>& samples, double fraction) {
    if (samples.empty()) {
        return 0.0;
    }

    std::sort(samples.begin(), samples.end());
    const std::size_t index = std::min(
        samples.size() - 1,
        static_cast<std::size_t>(
            fraction * static_cast<double>(samples.size() - 1)));
    return samples[index];
}

Stats makeStats(
    const std::string& name,
    std::size_t operations,
    double seconds,
    std::vector<double> latenciesMs) {
    Stats stats;
    stats.name = name;
    stats.operations = operations;
    stats.seconds = seconds;

    if (!latenciesMs.empty()) {
        stats.averageMs = std::accumulate(
            latenciesMs.begin(),
            latenciesMs.end(),
            0.0) / static_cast<double>(latenciesMs.size());
        stats.maxMs = *std::max_element(latenciesMs.begin(), latenciesMs.end());
        stats.p50Ms = percentile(latenciesMs, 0.50);
        stats.p95Ms = percentile(latenciesMs, 0.95);
        stats.p99Ms = percentile(latenciesMs, 0.99);
    } else if (operations > 0) {
        stats.averageMs =
            (seconds * 1000.0) / static_cast<double>(operations);
    }

    return stats;
}

template <typename Operation>
Stats measure(
    const std::string& name,
    std::size_t operations,
    Operation operation) {
    std::vector<double> latencies;
    latencies.reserve(operations);

    const auto start = Clock::now();
    for (std::size_t index = 0; index < operations; ++index) {
        const auto opStart = Clock::now();
        operation(index);
        latencies.push_back(elapsedMs(opStart, Clock::now()));
    }
    const auto end = Clock::now();

    return makeStats(name, operations, elapsedSeconds(start, end), latencies);
}

void printStats(const Stats& stats) {
    const double throughput = stats.seconds > 0.0
        ? static_cast<double>(stats.operations) / stats.seconds
        : 0.0;

    std::cout << std::left << std::setw(38) << stats.name
              << std::right << std::setw(10) << stats.operations
              << std::setw(14) << std::fixed << std::setprecision(0)
              << throughput
              << std::setw(12) << std::setprecision(4) << stats.averageMs
              << std::setw(12) << stats.p50Ms
              << std::setw(12) << stats.p95Ms
              << std::setw(12) << stats.p99Ms
              << std::setw(12) << stats.maxMs << '\n';
}

void printHeader() {
    std::cout << std::left << std::setw(38) << "benchmark"
              << std::right << std::setw(10) << "ops"
              << std::setw(14) << "ops/sec"
              << std::setw(12) << "avg_ms"
              << std::setw(12) << "p50_ms"
              << std::setw(12) << "p95_ms"
              << std::setw(12) << "p99_ms"
              << std::setw(12) << "max_ms" << '\n';
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::size_t lookupIndex(std::size_t index, std::size_t modulo) {
    return (index * 2654435761ULL) % modulo;
}

std::vector<Stats> runStorageBenchmarks() {
    constexpr std::size_t kStorageOps = 50000;
    std::vector<Stats> results;

    {
        TemporaryDirectory directory;
        Storage storage(directory.file("phase2-style"), kStorageOps + 1, 0);

        results.push_back(measure(
            "phase2_style_memtable_put_no_wal",
            kStorageOps,
            [&storage](std::size_t index) {
                storage.put(
                    keyFor(index),
                    valueFor(index),
                    static_cast<std::uint64_t>(index + 1));
            }));

        results.push_back(measure(
            "phase2_style_memtable_get_hit",
            kStorageOps,
            [&storage](std::size_t index) {
                const auto value =
                    storage.get(keyFor(lookupIndex(index, kStorageOps)));
                require(value.has_value(), "expected memtable hit");
            }));

        results.push_back(measure(
            "phase2_style_memtable_get_miss",
            kStorageOps,
            [&storage](std::size_t index) {
                const auto value = storage.get(
                    "missing-" + keyFor(lookupIndex(index, kStorageOps)));
                require(!value.has_value(), "expected memtable miss");
            }));
    }

    {
        TemporaryDirectory directory;
        Storage storage(directory.file("phase3-lsm"), 2000, 0);

        const auto start = Clock::now();
        std::vector<double> latencies;
        latencies.reserve(kStorageOps);
        for (std::size_t index = 0; index < kStorageOps; ++index) {
            const auto opStart = Clock::now();
            storage.put(
                keyFor(index),
                valueFor(index),
                static_cast<std::uint64_t>(index + 1));
            latencies.push_back(elapsedMs(opStart, Clock::now()));
        }
        storage.waitForFlushes();
        results.push_back(makeStats(
            "phase3_lsm_put_no_wal_flush_complete",
            kStorageOps,
            elapsedSeconds(start, Clock::now()),
            std::move(latencies)));

        results.push_back(measure(
            "phase3_lsm_sstable_get_hit",
            kStorageOps,
            [&storage](std::size_t index) {
                const auto value =
                    storage.get(keyFor(lookupIndex(index, kStorageOps)));
                require(value.has_value(), "expected SSTable hit");
            }));

        results.push_back(measure(
            "phase3_lsm_sstable_get_miss",
            kStorageOps,
            [&storage](std::size_t index) {
                const auto value = storage.get(
                    "missing-" + keyFor(lookupIndex(index, kStorageOps)));
                require(!value.has_value(), "expected SSTable miss");
            }));
    }

    return results;
}

Stats runDurableBenchmark(
    const std::string& name,
    std::size_t operations,
    std::size_t memtableMaxEntries) {
    TemporaryDirectory directory;
    std::ostringstream logs;
    Logger logger(logs);
    Storage storage(directory.file("db"), memtableMaxEntries, 0);
    WALManager wal(directory.file("wal.log").string(), logger);
    DurableStore store(storage, wal, logger);

    wal.open();
    wal.recover([&store](const WALRecord& record) {
        store.recover(record);
    });

    Stats stats = measure(
        name,
        operations,
        [&store](std::size_t index) {
            store.put(keyFor(index), valueFor(index));
        });

    storage.waitForFlushes();
    wal.close();
    return stats;
}

Stats runRecoveryBenchmark() {
    constexpr std::size_t kRecoveryRecords = 50000;
    TemporaryDirectory directory;
    const std::filesystem::path walPath = directory.file("wal.log");

    {
        std::ofstream output(walPath, std::ios::binary);
        for (std::size_t index = 0; index < kRecoveryRecords; ++index) {
            output << WALRecordCodec::encode(WALRecord{
                static_cast<std::uint64_t>(index + 1),
                WALOperation::Put,
                keyFor(index),
                valueFor(index)});
        }
    }

    std::ostringstream logs;
    Logger logger(logs);
    Storage storage(directory.file("db"), kRecoveryRecords + 1, 0);
    WALManager wal(walPath.string(), logger);
    DurableStore store(storage, wal, logger);

    wal.open();
    const auto start = Clock::now();
    const RecoveryResult result = wal.recover([&store](const WALRecord& record) {
        store.recover(record);
    });
    const auto end = Clock::now();
    wal.close();

    require(
        result.recordsReplayed == kRecoveryRecords,
        "recovery replayed the wrong number of records");
    require(storage.size() == kRecoveryRecords, "recovered size mismatch");

    return makeStats(
        "wal_recovery_replay_50k",
        kRecoveryRecords,
        elapsedSeconds(start, end),
        {});
}

std::uint16_t findFreePort() {
    const int socketFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socketFd < 0) {
        throw std::runtime_error("socket failed");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;

    if (::bind(
            socketFd,
            reinterpret_cast<sockaddr*>(&address),
            sizeof(address)) < 0) {
        const std::string message =
            "bind failed: " + std::string(std::strerror(errno));
        ::close(socketFd);
        throw std::runtime_error(message);
    }

    socklen_t addressLength = sizeof(address);
    if (::getsockname(
            socketFd,
            reinterpret_cast<sockaddr*>(&address),
            &addressLength) < 0) {
        ::close(socketFd);
        throw std::runtime_error("getsockname failed");
    }

    const std::uint16_t port = ntohs(address.sin_port);
    ::close(socketFd);
    return port;
}

int connectLocal(std::uint16_t port) {
    const int socketFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socketFd < 0) {
        throw std::runtime_error("client socket failed");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);

    if (::connect(
            socketFd,
            reinterpret_cast<sockaddr*>(&address),
            sizeof(address)) < 0) {
        const std::string message =
            "connect failed: " + std::string(std::strerror(errno));
        ::close(socketFd);
        throw std::runtime_error(message);
    }

    return socketFd;
}

void sendAll(int socketFd, const std::string& data) {
    std::size_t sentTotal = 0;
    while (sentTotal < data.size()) {
        const ssize_t sent = ::send(
            socketFd,
            data.data() + sentTotal,
            data.size() - sentTotal,
            0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error("send failed");
        }
        if (sent == 0) {
            throw std::runtime_error("send returned zero");
        }
        sentTotal += static_cast<std::size_t>(sent);
    }
}

std::string receiveLine(int socketFd, std::string& pending) {
    while (true) {
        const std::size_t newline = pending.find('\n');
        if (newline != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return line;
        }

        char buffer[4096];
        const ssize_t received = ::recv(socketFd, buffer, sizeof(buffer), 0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error("recv failed");
        }
        if (received == 0) {
            throw std::runtime_error("server closed connection");
        }
        pending.append(buffer, static_cast<std::size_t>(received));
    }
}

class TcpBenchmarkServer {
public:
    TcpBenchmarkServer()
        : port(findFreePort()),
          logger(logs),
          storage(directory.file("db"), 1000000, 0),
          wal(directory.file("wal.log").string(), logger),
          store(storage, wal, logger),
          server(port, store, parser, logger) {
        wal.open();
        wal.recover([this](const WALRecord& record) {
            store.recover(record);
        });
        server.start();
        thread = std::thread([this] {
            server.run([this] {
                return stopRequested.load();
            });
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    ~TcpBenchmarkServer() {
        stopRequested.store(true);
        server.stop();
        if (thread.joinable()) {
            thread.join();
        }
        wal.close();
    }

    TemporaryDirectory directory;
    std::ostringstream logs;
    std::uint16_t port;
    Logger logger;
    Storage storage;
    WALManager wal;
    DurableStore store;
    ProtocolParser parser;
    Server server;
    std::atomic<bool> stopRequested{false};
    std::thread thread;
};

Stats runTcpSequentialPutBenchmark() {
    constexpr std::size_t kTcpOps = 1000;
    TcpBenchmarkServer benchServer;
    const int socketFd = connectLocal(benchServer.port);
    std::string pending;

    Stats stats = measure(
        "tcp_loopback_put_ack",
        kTcpOps,
        [socketFd, &pending](std::size_t index) {
            sendAll(socketFd, "PUT " + keyFor(index) + " " + valueFor(index) + "\n");
            const std::string response = receiveLine(socketFd, pending);
            require(response == "OK", "expected TCP PUT OK");
        });

    ::shutdown(socketFd, SHUT_RDWR);
    ::close(socketFd);
    return stats;
}

Stats runTcpSequentialGetBenchmark() {
    constexpr std::size_t kTcpOps = 1000;
    TcpBenchmarkServer benchServer;
    const int socketFd = connectLocal(benchServer.port);
    std::string pending;

    for (std::size_t index = 0; index < kTcpOps; ++index) {
        sendAll(socketFd, "PUT " + keyFor(index) + " " + valueFor(index) + "\n");
        require(receiveLine(socketFd, pending) == "OK", "expected preload OK");
    }

    Stats stats = measure(
        "tcp_loopback_get_hit",
        kTcpOps,
        [socketFd, &pending](std::size_t index) {
            sendAll(socketFd, "GET " + keyFor(lookupIndex(index, kTcpOps)) + "\n");
            const std::string response = receiveLine(socketFd, pending);
            require(!response.empty() && response != "NOT_FOUND", "expected GET hit");
        });

    ::shutdown(socketFd, SHUT_RDWR);
    ::close(socketFd);
    return stats;
}

Stats runTcpConcurrentPutBenchmark() {
    constexpr std::size_t kClients = 4;
    constexpr std::size_t kOpsPerClient = 250;
    TcpBenchmarkServer benchServer;
    std::vector<double> latencies;
    std::mutex latenciesMutex;

    const auto start = Clock::now();
    std::vector<std::thread> clients;
    for (std::size_t client = 0; client < kClients; ++client) {
        clients.emplace_back([client, &benchServer, &latencies, &latenciesMutex] {
            const int socketFd = connectLocal(benchServer.port);
            std::string pending;
            std::vector<double> localLatencies;
            localLatencies.reserve(kOpsPerClient);

            for (std::size_t index = 0; index < kOpsPerClient; ++index) {
                const std::size_t globalIndex = client * kOpsPerClient + index;
                const auto opStart = Clock::now();
                sendAll(
                    socketFd,
                    "PUT " + keyFor(globalIndex) + " " +
                        valueFor(globalIndex) + "\n");
                require(receiveLine(socketFd, pending) == "OK", "expected OK");
                localLatencies.push_back(elapsedMs(opStart, Clock::now()));
            }

            ::shutdown(socketFd, SHUT_RDWR);
            ::close(socketFd);

            std::lock_guard<std::mutex> lock(latenciesMutex);
            latencies.insert(
                latencies.end(),
                localLatencies.begin(),
                localLatencies.end());
        });
    }

    for (std::thread& client : clients) {
        client.join();
    }

    return makeStats(
        "tcp_loopback_put_4_clients",
        kClients * kOpsPerClient,
        elapsedSeconds(start, Clock::now()),
        std::move(latencies));
}

}  // namespace

int main() {
    try {
        std::cout
            << "HyperDB benchmark\n"
            << "Notes: phase2_style disables MemTable flushing in the current "
               "engine; phase3_lsm uses SSTable flushes. Durable and TCP "
               "write tests fsync every mutation.\n\n";

        printHeader();
        for (const Stats& stats : runStorageBenchmarks()) {
            printStats(stats);
        }

        printStats(runDurableBenchmark(
            "durable_put_fsync_phase2_style",
            1000,
            1000000));
        printStats(runDurableBenchmark(
            "durable_put_fsync_phase3_flush",
            1000,
            100));
        printStats(runRecoveryBenchmark());
        printStats(runTcpSequentialPutBenchmark());
        printStats(runTcpSequentialGetBenchmark());
        printStats(runTcpConcurrentPutBenchmark());
    } catch (const std::exception& error) {
        std::cerr << "benchmark failed: " << error.what() << '\n';
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
