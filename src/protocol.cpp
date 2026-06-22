#include "protocol.h"

#include <algorithm>
#include <cctype>
#include <sstream>

bool Request::isValid() const {
    return command != Command::Invalid && error.empty();
}

Request ProtocolParser::parse(const std::string& line) const {
    Request request;
    const std::string input = trim(line);

    if (input.empty()) {
        request.error = "empty request";
        return request;
    }

    std::istringstream stream(input);
    std::string commandText;
    stream >> commandText;
    commandText = uppercase(commandText);

    if (commandText == "PUT") {
        request.command = Command::Put;
    } else if (commandText == "GET") {
        request.command = Command::Get;
    } else if (commandText == "DELETE") {
        request.command = Command::Delete;
    } else {
        request.error = "unknown command";
        return request;
    }

    if (!(stream >> request.key)) {
        request.command = Command::Invalid;
        request.error = "missing key";
        return request;
    }

    std::string remainder;
    std::getline(stream, remainder);
    remainder = trim(remainder);

    if (request.command == Command::Put) {
        if (remainder.empty()) {
            request.command = Command::Invalid;
            request.error = "PUT requires a value";
            return request;
        }
        request.value = remainder;
        return request;
    }

    if (!remainder.empty()) {
        request.command = Command::Invalid;
        request.error = "unexpected arguments";
    }

    return request;
}

std::string ProtocolParser::trim(const std::string& text) {
    const auto first = std::find_if_not(
        text.begin(),
        text.end(),
        [](unsigned char character) { return std::isspace(character); });

    if (first == text.end()) {
        return {};
    }

    const auto last = std::find_if_not(
        text.rbegin(),
        text.rend(),
        [](unsigned char character) { return std::isspace(character); })
                          .base();

    return std::string(first, last);
}

std::string ProtocolParser::uppercase(std::string text) {
    std::transform(
        text.begin(),
        text.end(),
        text.begin(),
        [](unsigned char character) {
            return static_cast<char>(std::toupper(character));
        });

    return text;
}
