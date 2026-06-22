#include "wal_manager.h"

#include "logger.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string systemError(const std::string& operation) {
    return operation + ": " + std::strerror(errno);
}

std::uint64_t fileSizeOf(int descriptor) {
    struct stat metadata {};
    if (::fstat(descriptor, &metadata) < 0) {
        throw WALError(systemError("fstat WAL"));
    }
    return static_cast<std::uint64_t>(metadata.st_size);
}

}  // namespace

WALError::WALError(const std::string& message)
    : std::runtime_error(message) {}

WALManager::WALManager(
    std::string path,
    Logger& logger,
    std::size_t maximumRecordSize)
    : path_(std::move(path)),
      logger_(logger),
      maximumRecordSize_(maximumRecordSize) {
    if (path_.empty()) {
        throw std::invalid_argument("WAL path cannot be empty");
    }
    if (maximumRecordSize_ == 0) {
        throw std::invalid_argument("maximum WAL record size must be positive");
    }
}

WALManager::~WALManager() {
    close();
}

void WALManager::open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (descriptor_ >= 0) {
        throw std::logic_error("WAL is already open");
    }

    const bool fileExisted = std::filesystem::exists(path_);
    descriptor_ = ::open(
        path_.c_str(),
        O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC,
        S_IRUSR | S_IWUSR | S_IRGRP);

    if (descriptor_ < 0) {
        throw WALError(systemError("open WAL " + path_));
    }

    try {
        acquireFileLock();
        syncParentDirectoryIfCreated(fileExisted);
        healthy_.store(true);
        recoveryCompleted_ = false;
        nextSequence_ = 1;
        logger_.info("Opened WAL: " + path_);
    } catch (...) {
        ::close(descriptor_);
        descriptor_ = -1;
        throw;
    }
}

RecoveryResult WALManager::recover(
    const std::function<void(const WALRecord&)>& applyRecord) {
    std::lock_guard<std::mutex> lock(mutex_);
    ensureOpen();

    if (recoveryCompleted_) {
        throw std::logic_error("WAL recovery has already completed");
    }

    const std::uint64_t fileSize = fileSizeOf(descriptor_);
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw WALError("could not open WAL for recovery: " + path_);
    }

    RecoveryResult result;
    std::uint64_t offset = 0;
    std::uint64_t expectedSequence = 1;
    std::string line;

    while (offset < fileSize && std::getline(input, line)) {
        const std::uint64_t lineStart = offset;
        const std::uint64_t remaining = fileSize - lineStart;
        const bool hasNewline =
            static_cast<std::uint64_t>(line.size()) < remaining;
        offset += static_cast<std::uint64_t>(line.size());
        if (hasNewline) {
            ++offset;
        }

        if (!hasNewline) {
            logger_.warning(
                "Discarding incomplete WAL tail at byte " +
                std::to_string(lineStart));
            truncateTail(lineStart, fileSize);
            result.bytesTruncated = fileSize - lineStart;
            offset = fileSize;
            break;
        }

        WALDecodeResult decoded;
        if (line.size() > maximumRecordSize_) {
            decoded.error = "record exceeds maximum size";
        } else {
            decoded = WALRecordCodec::decode(line);
        }

        const bool sequenceValid =
            decoded.valid &&
            decoded.record.sequence == expectedSequence;

        if (!decoded.valid || !sequenceValid) {
            const std::string reason = decoded.valid
                ? "expected sequence " + std::to_string(expectedSequence) +
                      ", found " + std::to_string(decoded.record.sequence)
                : decoded.error;

            if (offset == fileSize) {
                logger_.warning(
                    "Discarding corrupt final WAL record at byte " +
                    std::to_string(lineStart) + ": " + reason);
                truncateTail(lineStart, fileSize);
                result.bytesTruncated = fileSize - lineStart;
                offset = fileSize;
                break;
            }

            throw WALError(
                "WAL corruption at byte " + std::to_string(lineStart) +
                ": " + reason);
        }

        applyRecord(decoded.record);
        ++result.recordsReplayed;

        if (expectedSequence ==
            std::numeric_limits<std::uint64_t>::max()) {
            throw WALError("WAL sequence number space exhausted");
        }
        ++expectedSequence;
    }

    if (offset < fileSize) {
        throw WALError(
            "failed to read WAL at byte " + std::to_string(offset));
    }

    nextSequence_ = expectedSequence;
    recoveryCompleted_ = true;
    logger_.info(
        "WAL recovery complete: " +
        std::to_string(result.recordsReplayed) + " records replayed");
    return result;
}

std::uint64_t WALManager::appendAndSync(
    WALOperation operation,
    const std::string& key,
    const std::string& value) {
    std::lock_guard<std::mutex> lock(mutex_);
    ensureOpen();

    if (!recoveryCompleted_) {
        throw WALError("cannot append before WAL recovery");
    }
    if (!healthy_.load()) {
        throw WALError("WAL is unhealthy; writes are disabled");
    }

    const WALRecord record{nextSequence_, operation, key, value};
    const std::string encoded = WALRecordCodec::encode(record);
    if (encoded.size() > maximumRecordSize_ + 1) {
        throw WALError("serialized WAL record exceeds maximum size");
    }

    try {
        writeAll(descriptor_, encoded);
        syncFile(descriptor_);
    } catch (const std::exception& error) {
        markUnhealthy(error.what());
        throw;
    }

    ++nextSequence_;
    return record.sequence;
}

void WALManager::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (descriptor_ < 0) {
        return;
    }

    if (::close(descriptor_) < 0) {
        logger_.error(systemError("close WAL"));
    }
    descriptor_ = -1;
    recoveryCompleted_ = false;
}

bool WALManager::isHealthy() const {
    return healthy_.load();
}

const std::string& WALManager::path() const {
    return path_;
}

void WALManager::ensureOpen() const {
    if (descriptor_ < 0) {
        throw WALError("WAL is not open");
    }
}

void WALManager::acquireFileLock() {
    if (::flock(descriptor_, LOCK_EX | LOCK_NB) < 0) {
        throw WALError(
            systemError("lock WAL; another HyperDB process may be using it"));
    }
}

void WALManager::syncParentDirectoryIfCreated(bool fileExisted) {
    if (fileExisted) {
        return;
    }

    std::filesystem::path parent =
        std::filesystem::path(path_).parent_path();
    if (parent.empty()) {
        parent = ".";
    }

    const int directory = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC);
    if (directory < 0) {
        throw WALError(systemError("open WAL parent directory"));
    }

    const int result = ::fsync(directory);
    const int savedErrno = errno;
    ::close(directory);

    if (result < 0) {
        errno = savedErrno;
        throw WALError(systemError("fsync WAL parent directory"));
    }
}

void WALManager::truncateTail(
    std::uint64_t validBytes,
    std::uint64_t fileSize) {
    if (::ftruncate(descriptor_, static_cast<off_t>(validBytes)) < 0) {
        throw WALError(systemError("truncate WAL tail"));
    }
    syncFile(descriptor_);

    logger_.warning(
        "Truncated " + std::to_string(fileSize - validBytes) +
        " bytes from WAL tail");
}

void WALManager::markUnhealthy(const std::string& message) {
    healthy_.store(false);
    logger_.error("WAL entered read-only failure state: " + message);
}

void WALManager::writeAll(int descriptor, const std::string& data) {
    std::size_t written = 0;

    while (written < data.size()) {
        const ssize_t result = ::write(
            descriptor,
            data.data() + written,
            data.size() - written);

        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw WALError(systemError("write WAL"));
        }
        if (result == 0) {
            throw WALError("write WAL returned zero bytes");
        }

        written += static_cast<std::size_t>(result);
    }
}

void WALManager::syncFile(int descriptor) {
    while (::fsync(descriptor) < 0) {
        if (errno == EINTR) {
            continue;
        }
        throw WALError(systemError("fsync WAL"));
    }
}
