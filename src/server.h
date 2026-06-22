#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

class DurableStore;
class Logger;
class ProtocolParser;

class Server {
public:
    Server(
        std::uint16_t port,
        DurableStore& store,
        const ProtocolParser& parser,
        Logger& logger,
        int backlog = 128);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    void start();
    void run(const std::function<bool()>& shouldStop = {});
    void stop();

private:
    void acceptClient();
    void handleClient(int clientSocket, std::string clientAddress);
    void registerClient(int clientSocket);
    void unregisterClient(int clientSocket);
    void closeActiveClients();
    void joinClientThreads();
    static std::string peerAddress(const struct sockaddr_storage& address);

    std::uint16_t port_;
    int backlog_;
    int listener_ = -1;
    std::atomic<bool> running_{false};

    DurableStore& store_;
    const ProtocolParser& parser_;
    Logger& logger_;

    std::mutex clientsMutex_;
    std::unordered_set<int> activeClients_;
    std::vector<std::thread> clientThreads_;
};
