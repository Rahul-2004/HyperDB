#include "durable_store.h"
#include "logger.h"
#include "protocol.h"
#include "server.h"
#include "storage.h"
#include "wal_manager.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>

namespace {

volatile std::sig_atomic_t shutdownRequested = 0;

void handleSignal(int) {
    shutdownRequested = 1;
}

std::uint16_t parsePort(const char* text) {
    char* end = nullptr;
    errno = 0;
    const unsigned long value = std::strtoul(text, &end, 10);

    if (errno != 0 || end == text || *end != '\0' || value == 0 ||
        value > std::numeric_limits<std::uint16_t>::max()) {
        throw std::invalid_argument("port must be between 1 and 65535");
    }

    return static_cast<std::uint16_t>(value);
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc > 3) {
            std::cerr
                << "Usage: " << argv[0] << " [port] [wal-path]\n";
            return 1;
        }

        const std::uint16_t port =
            argc >= 2 ? parsePort(argv[1]) : 5050;
        const std::string walPath =
            argc == 3 ? argv[2] : "wal.log";

        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);
        std::signal(SIGPIPE, SIG_IGN);

        Logger logger(std::cout);
        Storage storage(std::filesystem::path(walPath).string() + ".sstables");
        WALManager wal(walPath, logger);
        DurableStore durableStore(storage, wal, logger);
        ProtocolParser parser;

        wal.open();
        wal.recover([&durableStore](const WALRecord& record) {
            durableStore.recover(record);
        });

        Server server(port, durableStore, parser, logger);
        server.start();
        server.run([&durableStore] {
            return shutdownRequested != 0 ||
                durableStore.requiresShutdown();
        });

        wal.close();
    } catch (const std::exception& error) {
        std::cerr << "Server error: " << error.what() << '\n';
        return 1;
    }

    return 0;
}
