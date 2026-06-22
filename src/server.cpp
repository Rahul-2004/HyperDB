#include "server.h"

#include "client_handler.h"
#include "logger.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace {

std::string socketError(const std::string& operation) {
    return operation + ": " + std::strerror(errno);
}

}  // namespace

Server::Server(
    std::uint16_t port,
    DurableStore& store,
    const ProtocolParser& parser,
    Logger& logger,
    int backlog)
    : port_(port),
      backlog_(backlog),
      store_(store),
      parser_(parser),
      logger_(logger) {
    if (port_ == 0) {
        throw std::invalid_argument("port must be greater than zero");
    }
    if (backlog_ <= 0) {
        throw std::invalid_argument("backlog must be greater than zero");
    }
}

Server::~Server() {
    stop();
}

void Server::start() {
    if (running_.load()) {
        throw std::logic_error("server is already running");
    }

    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener_ < 0) {
        throw std::runtime_error(socketError("socket"));
    }

    int reuseAddress = 1;
    if (::setsockopt(
            listener_,
            SOL_SOCKET,
            SO_REUSEADDR,
            &reuseAddress,
            sizeof(reuseAddress)) < 0) {
        const std::string error = socketError("setsockopt");
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error(error);
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port_);

    if (::bind(
            listener_,
            reinterpret_cast<sockaddr*>(&address),
            sizeof(address)) < 0) {
        const std::string error = socketError("bind");
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error(error);
    }

    if (::listen(listener_, backlog_) < 0) {
        const std::string error = socketError("listen");
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error(error);
    }

    running_.store(true);
    logger_.info("Listening on port " + std::to_string(port_));
}

void Server::run(const std::function<bool()>& shouldStop) {
    if (!running_.load() || listener_ < 0) {
        throw std::logic_error("start must be called before run");
    }

    while (running_.load()) {
        if (shouldStop && shouldStop()) {
            break;
        }

        pollfd descriptor{};
        descriptor.fd = listener_;
        descriptor.events = POLLIN;

        const int result = ::poll(&descriptor, 1, 250);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(socketError("poll"));
        }
        if (result == 0) {
            continue;
        }

        if ((descriptor.revents & POLLIN) != 0) {
            acceptClient();
        }
        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
    }

    stop();
}

void Server::stop() {
    const bool wasRunning = running_.exchange(false);

    if (listener_ >= 0) {
        ::shutdown(listener_, SHUT_RDWR);
        ::close(listener_);
        listener_ = -1;
    }

    closeActiveClients();
    joinClientThreads();

    if (wasRunning) {
        logger_.info("Server stopped");
    }
}

void Server::acceptClient() {
    sockaddr_storage clientAddress{};
    socklen_t addressLength = sizeof(clientAddress);

    const int clientSocket = ::accept(
        listener_,
        reinterpret_cast<sockaddr*>(&clientAddress),
        &addressLength);

    if (clientSocket < 0) {
        if (errno == EINTR || errno == ECONNABORTED) {
            return;
        }
        throw std::runtime_error(socketError("accept"));
    }

#ifdef SO_NOSIGPIPE
    int noSignal = 1;
    ::setsockopt(
        clientSocket,
        SOL_SOCKET,
        SO_NOSIGPIPE,
        &noSignal,
        sizeof(noSignal));
#endif

    const std::string address = peerAddress(clientAddress);
    registerClient(clientSocket);
    logger_.info("Client connected: " + address);

    try {
        clientThreads_.emplace_back(
            &Server::handleClient,
            this,
            clientSocket,
            address);
    } catch (...) {
        unregisterClient(clientSocket);
        ::close(clientSocket);
        throw;
    }
}

void Server::handleClient(
    int clientSocket,
    std::string clientAddress) {
    ClientHandler handler(
        clientSocket,
        std::move(clientAddress),
        store_,
        parser_,
        logger_,
        running_);
    handler.run();
    unregisterClient(clientSocket);
}

void Server::registerClient(int clientSocket) {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    activeClients_.insert(clientSocket);
}

void Server::unregisterClient(int clientSocket) {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    activeClients_.erase(clientSocket);
}

void Server::closeActiveClients() {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (const int clientSocket : activeClients_) {
        ::shutdown(clientSocket, SHUT_RDWR);
    }
}

void Server::joinClientThreads() {
    for (std::thread& thread : clientThreads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    clientThreads_.clear();
}

std::string Server::peerAddress(const sockaddr_storage& address) {
    char host[INET6_ADDRSTRLEN] = {};
    std::uint16_t port = 0;

    if (address.ss_family == AF_INET) {
        const auto* ipv4 =
            reinterpret_cast<const sockaddr_in*>(&address);
        ::inet_ntop(AF_INET, &ipv4->sin_addr, host, sizeof(host));
        port = ntohs(ipv4->sin_port);
    } else if (address.ss_family == AF_INET6) {
        const auto* ipv6 =
            reinterpret_cast<const sockaddr_in6*>(&address);
        ::inet_ntop(AF_INET6, &ipv6->sin6_addr, host, sizeof(host));
        port = ntohs(ipv6->sin6_port);
    } else {
        return "unknown";
    }

    return std::string(host) + ":" + std::to_string(port);
}
