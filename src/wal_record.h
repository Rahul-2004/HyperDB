#pragma once

#include <cstdint>
#include <string>

enum class WALOperation {
    Put,
    Delete
};

struct WALRecord {
    std::uint64_t sequence = 0;
    WALOperation operation = WALOperation::Put;
    std::string key;
    std::string value;
};

struct WALDecodeResult {
    bool valid = false;
    WALRecord record;
    std::string error;
};

class WALRecordCodec {
public:
    static std::string encode(const WALRecord& record);
    static WALDecodeResult decode(const std::string& line);

private:
    static std::string escape(const std::string& input);
    static bool unescape(
        const std::string& input,
        std::string& output,
        std::string& error);
    static std::uint32_t crc32(const std::string& input);
};
