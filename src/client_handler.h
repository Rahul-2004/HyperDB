#pragma once

#include <atomic>
#include <cstddef>
#include <string>

class DurableStore;
class Logger;
class ProtocolParser;
struct Request;

class ClientHandler {
public:
    ClientHandler(
        int socket,
        std::string clientAddress,
        DurableStore& store,
        const ProtocolParser& parser,
        Logger& logger,
        const std::atomic<bool>& serverRunning);
    ~ClientHandler();

    ClientHandler(const ClientHandler&) = delete;
    ClientHandler& operator=(const ClientHandler&) = delete;

    void run();

private:
    static constexpr std::size_t kReadBufferSize = 4096;
    static constexpr std::size_t kMaxRequestSize = 64 * 1024;

    std::string processRequest(const Request& request);
    bool sendResponse(const std::string& response);
    static bool sendAll(int socket, const std::string& data);
    void closeSocket();

    int socket_;
    std::string clientAddress_;
    DurableStore& store_;
    const ProtocolParser& parser_;
    Logger& logger_;
    const std::atomic<bool>& serverRunning_;
};
