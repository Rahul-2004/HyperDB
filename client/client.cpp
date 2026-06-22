#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <netdb.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr std::size_t kReadBufferSize = 4096;
constexpr std::size_t kMaxResponseSize = 64 * 1024;

std::uint16_t parsePort(const char *text) {
  char *end = nullptr;
  errno = 0;
  const unsigned long value = std::strtoul(text, &end, 10);

  if (errno != 0 || end == text || *end != '\0' || value == 0 ||
      value > std::numeric_limits<std::uint16_t>::max()) {
    throw std::invalid_argument("port must be between 1 and 65535");
  }

  return static_cast<std::uint16_t>(value);
}

int connectToServer(const std::string &host, std::uint16_t port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo *results = nullptr;
  const std::string service = std::to_string(port);
  const int lookupResult =
      ::getaddrinfo(host.c_str(), service.c_str(), &hints, &results);

  if (lookupResult != 0) {
    throw std::runtime_error("address lookup failed: " +
                             std::string(::gai_strerror(lookupResult)));
  }

  int connectedSocket = -1;

  for (addrinfo *candidate = results; candidate != nullptr;
       candidate = candidate->ai_next) {
    const int socketFd = ::socket(candidate->ai_family, candidate->ai_socktype,
                                  candidate->ai_protocol);

    if (socketFd < 0) {
      continue;
    }

#ifdef SO_NOSIGPIPE
    int noSignal = 1;
    ::setsockopt(socketFd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal,
                 sizeof(noSignal));
#endif

    if (::connect(socketFd, candidate->ai_addr, candidate->ai_addrlen) == 0) {
      connectedSocket = socketFd;
      break;
    }

    ::close(socketFd);
  }

  ::freeaddrinfo(results);

  if (connectedSocket < 0) {
    throw std::runtime_error("could not connect to " + host + ":" +
                             std::to_string(port));
  }

  return connectedSocket;
}

bool sendAll(int socketFd, const std::string &data) {
  std::size_t totalSent = 0;

  while (totalSent < data.size()) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif

    const ssize_t sent = ::send(socketFd, data.data() + totalSent,
                                data.size() - totalSent, flags);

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

bool receiveLine(int socketFd, std::string &pending, std::string &line) {
  while (true) {
    const std::size_t newlinePosition = pending.find('\n');
    if (newlinePosition != std::string::npos) {
      line = pending.substr(0, newlinePosition);
      pending.erase(0, newlinePosition + 1);

      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      return true;
    }

    char buffer[kReadBufferSize];
    const ssize_t bytesRead = ::recv(socketFd, buffer, sizeof(buffer), 0);

    if (bytesRead == 0) {
      return false;
    }

    if (bytesRead < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::runtime_error("receive failed: " +
                               std::string(std::strerror(errno)));
    }

    pending.append(buffer, static_cast<std::size_t>(bytesRead));
    if (pending.size() > kMaxResponseSize) {
      throw std::runtime_error("server response is too large");
    }
  }
}

} // namespace

int main(int argc, char *argv[]) {
  int socketFd = -1;

  try {
    if (argc > 3) {
      std::cerr << "Usage: " << argv[0] << " [host] [port]\n";
      return 1;
    }

    const std::string host = argc >= 2 ? argv[1] : "127.0.0.1";
    const std::uint16_t port = argc == 3 ? parsePort(argv[2]) : 5050;

    std::signal(SIGPIPE, SIG_IGN);
    socketFd = connectToServer(host, port);
    std::cout << "Connected to " << host << ':' << port << '\n';
    std::cout << "Commands: PUT <key> <value>, GET <key>, DELETE <key>\n";
    std::cout << "Type QUIT or press Ctrl-D to exit.\n";

    std::string pending;
    std::string input;

    while (true) {
      std::cout << "hyperdb> " << std::flush;

      if (!std::getline(std::cin, input)) {
        std::cout << '\n';
        break;
      }

      if (input == "QUIT" || input == "quit" || input == "EXIT" ||
          input == "exit") {
        break;
      }

      if (input.empty()) {
        continue;
      }

      if (!sendAll(socketFd, input + "\n")) {
        std::cerr << "Connection closed while sending request\n";
        break;
      }

      std::string response;
      if (!receiveLine(socketFd, pending, response)) {
        std::cerr << "Server disconnected\n";
        break;
      }

      std::cout << response << '\n';
    }

    ::shutdown(socketFd, SHUT_RDWR);
    ::close(socketFd);
  } catch (const std::exception &error) {
    if (socketFd >= 0) {
      ::close(socketFd);
    }
    std::cerr << "Client error: " << error.what() << '\n';
    return 1;
  }

  return 0;
}
