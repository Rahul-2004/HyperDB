#include "wal_record.h"

#include <array>
#include <cctype>
#include <iomanip>
#include <limits>
#include <sstream>
#include <vector>

namespace {

constexpr const char* kMagic = "HDB1";

std::vector<std::string> splitTabs(const std::string& input) {
    std::vector<std::string> fields;
    std::size_t start = 0;

    while (true) {
        const std::size_t separator = input.find('\t', start);
        if (separator == std::string::npos) {
            fields.push_back(input.substr(start));
            return fields;
        }

        fields.push_back(input.substr(start, separator - start));
        start = separator + 1;
    }
}

bool parseHexDigit(char character, unsigned int& value) {
    if (character >= '0' && character <= '9') {
        value = static_cast<unsigned int>(character - '0');
        return true;
    }
    if (character >= 'A' && character <= 'F') {
        value = static_cast<unsigned int>(character - 'A' + 10);
        return true;
    }
    if (character >= 'a' && character <= 'f') {
        value = static_cast<unsigned int>(character - 'a' + 10);
        return true;
    }
    return false;
}

}  // namespace

std::string WALRecordCodec::encode(const WALRecord& record) {
    const std::string operation =
        record.operation == WALOperation::Put ? "PUT" : "DELETE";
    const std::string value =
        record.operation == WALOperation::Put ? escape(record.value) : "-";

    std::ostringstream body;
    body << kMagic << '\t' << record.sequence << '\t' << operation << '\t'
         << escape(record.key) << '\t' << value;

    std::ostringstream encoded;
    encoded << body.str() << '\t' << std::uppercase << std::hex
            << std::setw(8) << std::setfill('0') << crc32(body.str()) << '\n';
    return encoded.str();
}

WALDecodeResult WALRecordCodec::decode(const std::string& line) {
    WALDecodeResult result;
    const std::vector<std::string> fields = splitTabs(line);

    if (fields.size() != 6) {
        result.error = "expected 6 fields";
        return result;
    }

    if (fields[0] != kMagic) {
        result.error = "unsupported WAL format";
        return result;
    }

    std::size_t parsedCharacters = 0;
    try {
        result.record.sequence =
            std::stoull(fields[1], &parsedCharacters, 10);
    } catch (const std::exception&) {
        result.error = "invalid sequence number";
        return result;
    }

    if (parsedCharacters != fields[1].size() ||
        result.record.sequence == 0) {
        result.error = "invalid sequence number";
        return result;
    }

    if (fields[2] == "PUT") {
        result.record.operation = WALOperation::Put;
    } else if (fields[2] == "DELETE") {
        result.record.operation = WALOperation::Delete;
    } else {
        result.error = "invalid operation";
        return result;
    }

    if (!unescape(fields[3], result.record.key, result.error)) {
        return result;
    }

    if (result.record.key.empty()) {
        result.error = "empty key";
        return result;
    }

    if (result.record.operation == WALOperation::Put) {
        if (!unescape(fields[4], result.record.value, result.error)) {
            return result;
        }
        if (result.record.value.empty()) {
            result.error = "empty PUT value";
            return result;
        }
    } else if (fields[4] != "-") {
        result.error = "DELETE record has a value";
        return result;
    }

    if (fields[5].size() != 8) {
        result.error = "invalid checksum";
        return result;
    }

    std::uint32_t expectedChecksum = 0;
    for (char character : fields[5]) {
        unsigned int digit = 0;
        if (!parseHexDigit(character, digit)) {
            result.error = "invalid checksum";
            return result;
        }
        expectedChecksum =
            static_cast<std::uint32_t>((expectedChecksum << 4U) | digit);
    }

    const std::size_t checksumSeparator = line.rfind('\t');
    const std::string body = line.substr(0, checksumSeparator);
    if (crc32(body) != expectedChecksum) {
        result.error = "checksum mismatch";
        return result;
    }

    result.valid = true;
    return result;
}

std::string WALRecordCodec::escape(const std::string& input) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(input.size());

    for (char rawCharacter : input) {
        const auto character =
            static_cast<unsigned char>(rawCharacter);
        const bool mustEscape =
            character == '%' || character == '\t' || character == '\r' ||
            character == '\n' || character < 0x20U || character == 0x7FU;

        if (!mustEscape) {
            output.push_back(static_cast<char>(character));
            continue;
        }

        output.push_back('%');
        output.push_back(hex[(character >> 4U) & 0x0FU]);
        output.push_back(hex[character & 0x0FU]);
    }

    return output;
}

bool WALRecordCodec::unescape(
    const std::string& input,
    std::string& output,
    std::string& error) {
    output.clear();
    output.reserve(input.size());

    for (std::size_t index = 0; index < input.size(); ++index) {
        if (input[index] != '%') {
            output.push_back(input[index]);
            continue;
        }

        if (index + 2 >= input.size()) {
            error = "invalid percent escape";
            return false;
        }

        unsigned int high = 0;
        unsigned int low = 0;
        if (!parseHexDigit(input[index + 1], high) ||
            !parseHexDigit(input[index + 2], low)) {
            error = "invalid percent escape";
            return false;
        }

        output.push_back(static_cast<char>((high << 4U) | low));
        index += 2;
    }

    return true;
}

std::uint32_t WALRecordCodec::crc32(const std::string& input) {
    std::uint32_t crc = 0xFFFFFFFFU;

    for (char rawCharacter : input) {
        const auto character =
            static_cast<unsigned char>(rawCharacter);
        crc ^= character;
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask =
                static_cast<std::uint32_t>(-(crc & 1U));
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }

    return ~crc;
}
