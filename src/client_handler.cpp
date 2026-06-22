#include "client_handler.h"

#include "durable_store.h"
#include "logger.h"
#include "protocol.h"
#include "wal_manager.h"

#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

ClientHandler::ClientHandler(
    int socket,
    std::string clientAddress,
    DurableStore& store,
    const ProtocolParser& parser,
    Logger& logger,
    const std::atomic<bool>& serverRunning)
    : socket_(socket),
      clientAddress_(std::move(clientAddress)),
      store_(store),
      parser_(parser),
      logger_(logger),
      serverRunning_(serverRunning) {}

ClientHandler::~ClientHandler() {
    closeSocket();
}

void ClientHandler::run() {
    std::string pending;
    pending.reserve(kReadBufferSize);
    char buffer[kReadBufferSize];
    bool connectionOpen = true;

    while (serverRunning_.load() && connectionOpen) {
        const ssize_t bytesRead =
            ::recv(socket_, buffer, sizeof(buffer), 0);

        if (bytesRead == 0) {
            logger_.info("Client disconnected: " + clientAddress_);
            break;
        }

        if (bytesRead < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (serverRunning_.load()) {
                logger_.warning(
                    "Receive failed for " + clientAddress_ + ": " +
                    std::strerror(errno));
            }
            break;
        }

        pending.append(buffer, static_cast<std::size_t>(bytesRead));

        if (pending.size() > kMaxRequestSize &&
            pending.find('\n') == std::string::npos) {
            sendResponse("ERROR request too large");
            logger_.warning("Request too large from " + clientAddress_);
            break;
        }

        std::size_t newlinePosition = 0;
        while ((newlinePosition = pending.find('\n')) != std::string::npos) {
            if (newlinePosition > kMaxRequestSize) {
                sendResponse("ERROR request too large");
                logger_.warning("Request too large from " + clientAddress_);
                connectionOpen = false;
                break;
            }

            std::string line = pending.substr(0, newlinePosition);
            pending.erase(0, newlinePosition + 1);

            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            const Request request = parser_.parse(line);
            const std::string response = request.isValid()
                ? processRequest(request)
                : "ERROR " + request.error;

            if (!sendResponse(response)) {
                if (serverRunning_.load()) {
                    logger_.warning("Send failed for " + clientAddress_);
                }
                connectionOpen = false;
                break;
            }
        }
    }
}

std::string ClientHandler::processRequest(const Request& request) {
    try {
        switch (request.command) {
            case Command::Put:
                store_.put(request.key, request.value);
                return "OK";

            case Command::Get: {
                const auto value = store_.get(request.key);
                return value.has_value() ? *value : "NOT_FOUND";
            }

            case Command::Delete:
                return store_.remove(request.key) ? "OK" : "NOT_FOUND";

            case Command::Invalid:
                return "ERROR invalid command";
        }
    } catch (const WALError& error) {
        logger_.error(
            "Durability failure for " + clientAddress_ + ": " +
            error.what());
        return "ERROR database is read-only";
    } catch (const DurableStoreError& error) {
        logger_.error(
            "Storage failure for " + clientAddress_ + ": " +
            error.what());
        return "ERROR database is unavailable";
    } catch (const std::exception& error) {
        logger_.error(
            "Unexpected request failure for " + clientAddress_ + ": " +
            error.what());
        return "ERROR internal server error";
    }

    return "ERROR invalid command";
}

bool ClientHandler::sendResponse(const std::string& response) {
    return sendAll(socket_, response + "\n");
}

bool ClientHandler::sendAll(int socket, const std::string& data) {
    std::size_t totalSent = 0;

    while (totalSent < data.size()) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif

        const ssize_t sent = ::send(
            socket,
            data.data() + totalSent,
            data.size() - totalSent,
            flags);

        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (sent == 0) {
            return false;
        }

        totalSent += static_cast<std::size_t>(sent);
    }

    return true;
}

void ClientHandler::closeSocket() {
    if (socket_ < 0) {
        return;
    }

    ::shutdown(socket_, SHUT_RDWR);
    ::close(socket_);
    socket_ = -1;
}
