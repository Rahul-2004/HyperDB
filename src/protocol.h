#pragma once

#include <string>

enum class Command {
    Put,
    Get,
    Delete,
    Invalid
};

struct Request {
    Command command = Command::Invalid;
    std::string key;
    std::string value;
    std::string error;

    [[nodiscard]] bool isValid() const;
};

class ProtocolParser {
public:
    Request parse(const std::string& line) const;

private:
    static std::string trim(const std::string& text);
    static std::string uppercase(std::string text);
};
