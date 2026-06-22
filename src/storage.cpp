#include "storage.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <chrono>
#include <type_traits>
#include <unistd.h>

namespace {

constexpr const char* kManifestFileName = "manifest.dat";
constexpr const char* kSSTablePrefix = "sst_";
constexpr const char* kSSTableSuffix = ".dat";

std::string systemError(const std::string& operation) {
    return operation + ": " + std::strerror(errno);
}

void writeAll(int descriptor, const char* data, std::size_t size) {
    std::size_t written = 0;

    while (written < size) {
        const ssize_t result =
            ::write(descriptor, data + written, size - written);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(systemError("write"));
        }
        if (result == 0) {
            throw std::runtime_error("write returned zero bytes");
        }
        written += static_cast<std::size_t>(result);
    }
}

void syncFile(int descriptor) {
    while (::fsync(descriptor) < 0) {
        if (errno == EINTR) {
            continue;
        }
        throw std::runtime_error(systemError("fsync"));
    }
}

void syncDirectory(const std::filesystem::path& directory) {
    const int descriptor =
        ::open(directory.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        throw std::runtime_error(systemError("open directory"));
    }

    const int result = ::fsync(descriptor);
    const int savedErrno = errno;
    ::close(descriptor);

    if (result < 0) {
        errno = savedErrno;
        throw std::runtime_error(systemError("fsync directory"));
    }
}

template <typename T>
void writeInteger(int descriptor, T value) {
    static_assert(std::is_unsigned<T>::value, "integer must be unsigned");
    char buffer[sizeof(T)] = {};
    for (std::size_t index = 0; index < sizeof(T); ++index) {
        buffer[index] =
            static_cast<char>((value >> (index * 8U)) & 0xFFU);
    }
    writeAll(descriptor, buffer, sizeof(buffer));
}

template <typename T>
bool readInteger(std::istream& input, T& value) {
    static_assert(std::is_unsigned<T>::value, "integer must be unsigned");
    char buffer[sizeof(T)] = {};
    input.read(buffer, sizeof(buffer));
    if (!input) {
        return false;
    }

    value = 0;
    for (std::size_t index = 0; index < sizeof(T); ++index) {
        value |= static_cast<T>(
            static_cast<unsigned char>(buffer[index])) << (index * 8U);
    }
    return true;
}

bool readBytes(std::istream& input, std::string& output, std::uint32_t size) {
    output.assign(size, '\0');
    if (size == 0) {
        return true;
    }

    input.read(&output[0], size);
    return static_cast<bool>(input);
}

bool hasSSTableNameShape(const std::string& fileName) {
    return fileName.size() ==
               std::strlen(kSSTablePrefix) + 6 + std::strlen(kSSTableSuffix) &&
           fileName.rfind(kSSTablePrefix, 0) == 0 &&
           fileName.substr(fileName.size() - std::strlen(kSSTableSuffix)) ==
               kSSTableSuffix &&
           std::all_of(
               fileName.begin() + static_cast<std::ptrdiff_t>(
                                      std::strlen(kSSTablePrefix)),
               fileName.begin() + static_cast<std::ptrdiff_t>(
                                      std::strlen(kSSTablePrefix) + 6),
               [](char character) {
                   return character >= '0' && character <= '9';
               });
}

std::uint64_t generationFromFileName(const std::string& fileName) {
    if (!hasSSTableNameShape(fileName)) {
        return 0;
    }

    const std::string digits = fileName.substr(std::strlen(kSSTablePrefix), 6);
    return static_cast<std::uint64_t>(std::stoull(digits));
}

std::uint64_t nowSeconds() {
    return static_cast<std::uint64_t>(std::time(nullptr));
}

}  // namespace

SSTable::SSTable(std::filesystem::path path)
    : path_(std::move(path)) {
    metadata_.fileName = path_.filename().string();
}

void SSTable::open() {
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw std::runtime_error("could not open SSTable: " + path_.string());
    }

    metadata_.minKey.clear();
    metadata_.maxKey.clear();
    metadata_.entryCount = 0;
    metadata_.creationTime = nowSeconds();
    metadata_.fileSize = std::filesystem::file_size(path_);
    sparseIndex_.clear();

    while (input.peek() != std::ifstream::traits_type::eof()) {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(input.tellg());
        std::string key;
        ValueEntry entry;
        if (!readRecord(input, key, entry)) {
            throw std::runtime_error(
                "corrupt SSTable record in " + path_.string());
        }

        if (metadata_.entryCount == 0) {
            metadata_.minKey = key;
        }
        metadata_.maxKey = key;

        if (metadata_.entryCount % kSparseIndexInterval == 0) {
            sparseIndex_.push_back({key, offset});
        }
        ++metadata_.entryCount;
    }
}

std::optional<ValueEntry> SSTable::get(const std::string& key) const {
    if (metadata_.entryCount == 0 || key < metadata_.minKey ||
        key > metadata_.maxKey) {
        return std::nullopt;
    }

    std::uint64_t offset = 0;
    const auto upper = std::upper_bound(
        sparseIndex_.begin(),
        sparseIndex_.end(),
        key,
        [](const std::string& sought, const IndexEntry& indexed) {
            return sought < indexed.key;
        });

    if (upper == sparseIndex_.begin()) {
        offset = sparseIndex_.front().offset;
    } else {
        offset = std::prev(upper)->offset;
    }

    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw std::runtime_error("could not open SSTable: " + path_.string());
    }
    input.seekg(static_cast<std::streamoff>(offset));

    while (input.peek() != std::ifstream::traits_type::eof()) {
        std::string currentKey;
        ValueEntry entry;
        if (!readRecord(input, currentKey, entry)) {
            throw std::runtime_error(
                "corrupt SSTable record in " + path_.string());
        }

        if (currentKey == key) {
            return entry;
        }
        if (currentKey > key) {
            return std::nullopt;
        }
    }

    return std::nullopt;
}

const SSTableMetadata& SSTable::metadata() const {
    return metadata_;
}

const std::string& SSTable::fileName() const {
    return metadata_.fileName;
}

std::vector<std::pair<std::string, ValueEntry>> SSTable::records() const {
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw std::runtime_error("could not open SSTable: " + path_.string());
    }

    std::vector<std::pair<std::string, ValueEntry>> result;
    while (input.peek() != std::ifstream::traits_type::eof()) {
        std::string key;
        ValueEntry entry;
        if (!readRecord(input, key, entry)) {
            throw std::runtime_error(
                "corrupt SSTable record in " + path_.string());
        }
        result.emplace_back(std::move(key), std::move(entry));
    }
    return result;
}

bool SSTable::readRecord(
    std::istream& input,
    std::string& key,
    ValueEntry& entry) {
    std::uint64_t sequence = 0;
    std::uint8_t tombstone = 0;
    std::uint32_t keySize = 0;
    std::uint32_t valueSize = 0;

    if (!readInteger(input, sequence)) {
        return false;
    }
    if (!readInteger(input, tombstone)) {
        return false;
    }
    if (!readInteger(input, keySize)) {
        return false;
    }
    if (!readInteger(input, valueSize)) {
        return false;
    }
    if (!readBytes(input, key, keySize)) {
        return false;
    }

    std::string value;
    if (!readBytes(input, value, valueSize)) {
        return false;
    }

    entry.sequenceNumber = sequence;
    entry.tombstone = tombstone != 0;
    entry.value = std::move(value);
    return true;
}

std::shared_ptr<SSTable> SSTableWriter::write(
    const std::filesystem::path& directory,
    std::uint64_t generation,
    const std::map<std::string, ValueEntry>& entries) {
    if (entries.empty()) {
        throw std::invalid_argument("cannot flush an empty MemTable");
    }

    std::filesystem::create_directories(directory);

    const std::string fileName = fileNameForGeneration(generation);
    const std::filesystem::path finalPath = directory / fileName;
    const std::filesystem::path temporaryPath =
        directory / (fileName + ".tmp");

    const int descriptor = ::open(
        temporaryPath.c_str(),
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
        S_IRUSR | S_IWUSR | S_IRGRP);
    if (descriptor < 0) {
        throw std::runtime_error(
            systemError("open SSTable " + temporaryPath.string()));
    }

    try {
        for (const auto& [key, entry] : entries) {
            if (key.size() > std::numeric_limits<std::uint32_t>::max() ||
                entry.value.size() >
                    std::numeric_limits<std::uint32_t>::max()) {
                throw std::runtime_error("SSTable record is too large");
            }

            writeInteger<std::uint64_t>(descriptor, entry.sequenceNumber);
            writeInteger<std::uint8_t>(
                descriptor,
                entry.tombstone ? 1U : 0U);
            writeInteger<std::uint32_t>(
                descriptor,
                static_cast<std::uint32_t>(key.size()));
            writeInteger<std::uint32_t>(
                descriptor,
                static_cast<std::uint32_t>(entry.value.size()));
            writeAll(descriptor, key.data(), key.size());
            writeAll(descriptor, entry.value.data(), entry.value.size());
        }

        syncFile(descriptor);
    } catch (...) {
        ::close(descriptor);
        std::error_code ignored;
        std::filesystem::remove(temporaryPath, ignored);
        throw;
    }

    if (::close(descriptor) < 0) {
        std::error_code ignored;
        std::filesystem::remove(temporaryPath, ignored);
        throw std::runtime_error(systemError("close SSTable"));
    }

    std::filesystem::rename(temporaryPath, finalPath);
    syncDirectory(directory);

    auto sstable = std::make_shared<SSTable>(finalPath);
    sstable->open();
    return sstable;
}

std::string SSTableWriter::fileNameForGeneration(std::uint64_t generation) {
    std::ostringstream output;
    output << kSSTablePrefix << std::setw(6) << std::setfill('0')
           << generation << kSSTableSuffix;
    return output.str();
}

ManifestManager::ManifestManager(std::filesystem::path directory)
    : directory_(std::move(directory)) {}

std::vector<std::string> ManifestManager::load() const {
    std::ifstream input(path(), std::ios::binary);
    if (!input) {
        return {};
    }

    std::vector<std::string> files;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            files.push_back(line);
        }
    }
    return files;
}

void ManifestManager::save(
    const std::vector<std::string>& sstableFiles) const {
    std::filesystem::create_directories(directory_);

    const std::filesystem::path finalPath = path();
    const std::filesystem::path temporaryPath = finalPath.string() + ".tmp";
    const int descriptor = ::open(
        temporaryPath.c_str(),
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
        S_IRUSR | S_IWUSR | S_IRGRP);
    if (descriptor < 0) {
        throw std::runtime_error(
            systemError("open manifest " + temporaryPath.string()));
    }

    try {
        for (const std::string& file : sstableFiles) {
            writeAll(descriptor, file.data(), file.size());
            writeAll(descriptor, "\n", 1);
        }
        syncFile(descriptor);
    } catch (...) {
        ::close(descriptor);
        std::error_code ignored;
        std::filesystem::remove(temporaryPath, ignored);
        throw;
    }

    if (::close(descriptor) < 0) {
        std::error_code ignored;
        std::filesystem::remove(temporaryPath, ignored);
        throw std::runtime_error(systemError("close manifest"));
    }

    std::filesystem::rename(temporaryPath, finalPath);
    syncDirectory(directory_);
}

void ManifestManager::removeOrphanedSSTables(
    const std::vector<std::string>& manifestFiles) const {
    if (!std::filesystem::exists(directory_)) {
        return;
    }

    const std::set<std::string> live(
        manifestFiles.begin(),
        manifestFiles.end());

    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(directory_)) {
        if (!entry.is_regular_file()) {
            continue;
        }

        const std::string fileName = entry.path().filename().string();
        if (hasSSTableNameShape(fileName) && live.count(fileName) == 0) {
            std::error_code ignored;
            std::filesystem::remove(entry.path(), ignored);
        }
    }
}

std::filesystem::path ManifestManager::path() const {
    return directory_ / kManifestFileName;
}

Storage::Storage(
    std::filesystem::path directory,
    std::size_t memtableMaxEntries,
    std::size_t memtableMaxBytes)
    : directory_(std::move(directory)),
      manifest_(directory_),
      memtableMaxEntries_(memtableMaxEntries),
      memtableMaxBytes_(memtableMaxBytes) {
    if (directory_.empty()) {
        throw std::invalid_argument("storage directory cannot be empty");
    }
    if (memtableMaxEntries_ == 0 && memtableMaxBytes_ == 0) {
        throw std::invalid_argument(
            "at least one MemTable threshold must be positive");
    }

    std::filesystem::create_directories(directory_);
    loadSSTables();
    flushThread_ = std::thread(&Storage::flushWorkerLoop, this);
}

Storage::~Storage() {
    {
        std::lock_guard<std::mutex> lock(flushMutex_);
        stopFlushThread_ = true;
    }
    flushCondition_.notify_all();

    if (flushThread_.joinable()) {
        flushThread_.join();
    }
}

void Storage::put(const std::string& key, const std::string& value) {
    put(key, value, allocateLocalSequence());
}

void Storage::put(
    const std::string& key,
    const std::string& value,
    std::uint64_t sequenceNumber) {
    applyMutation(key, ValueEntry{sequenceNumber, value, false});
}

std::optional<std::string> Storage::get(const std::string& key) const {
    std::vector<std::shared_ptr<SSTable>> sstables;
    std::optional<ValueEntry> newest;

    {
        std::shared_lock<std::shared_mutex> lock(mutex_);

        const auto active = activeMemTable_.find(key);
        if (active != activeMemTable_.end()) {
            newest = active->second;
        }

        for (auto it = immutableMemTables_.rbegin();
             it != immutableMemTables_.rend();
             ++it) {
            const auto immutable = (*it)->entries.find(key);
            if (immutable != (*it)->entries.end() &&
                (!newest.has_value() ||
                 immutable->second.sequenceNumber >
                     newest->sequenceNumber)) {
                newest = immutable->second;
            }
        }

        sstables = sstablesNewestFirst_;
    }

    for (const std::shared_ptr<SSTable>& sstable : sstables) {
        const std::optional<ValueEntry> entry = sstable->get(key);
        if (entry.has_value() &&
            (!newest.has_value() ||
             entry->sequenceNumber > newest->sequenceNumber)) {
            newest = *entry;
        }
    }

    if (!newest.has_value() || newest->tombstone) {
        return std::nullopt;
    }

    return newest->value;
}

bool Storage::remove(const std::string& key) {
    return remove(key, allocateLocalSequence());
}

bool Storage::remove(
    const std::string& key,
    std::uint64_t sequenceNumber) {
    const bool existed = get(key).has_value();
    applyMutation(key, ValueEntry{sequenceNumber, {}, true});
    return existed;
}

void Storage::apply(const WALRecord& record) {
    if (record.operation == WALOperation::Put) {
        put(record.key, record.value, record.sequence);
    } else {
        static_cast<void>(remove(record.key, record.sequence));
    }
}

std::size_t Storage::size() const {
    std::map<std::string, ValueEntry> newest;
    std::vector<std::shared_ptr<SSTable>> sstables;

    {
        std::shared_lock<std::shared_mutex> lock(mutex_);

        for (const auto& [key, entry] : activeMemTable_) {
            newest[key] = entry;
        }

        for (const std::shared_ptr<FrozenMemTable>& table :
             immutableMemTables_) {
            for (const auto& [key, entry] : table->entries) {
                const auto current = newest.find(key);
                if (current == newest.end() ||
                    entry.sequenceNumber > current->second.sequenceNumber) {
                    newest[key] = entry;
                }
            }
        }

        sstables = sstablesNewestFirst_;
    }

    for (const std::shared_ptr<SSTable>& sstable : sstables) {
        for (const auto& [key, entry] : sstable->records()) {
            const auto current = newest.find(key);
            if (current == newest.end() ||
                entry.sequenceNumber > current->second.sequenceNumber) {
                newest[key] = entry;
            }
        }
    }

    return static_cast<std::size_t>(std::count_if(
        newest.begin(),
        newest.end(),
        [](const auto& item) {
            return !item.second.tombstone;
        }));
}

std::size_t Storage::sstableCount() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return sstablesNewestFirst_.size();
}

void Storage::waitForFlushes() {
    while (true) {
        if (!healthy_.load()) {
            throw std::runtime_error("storage background flush failed");
        }

        {
            std::lock_guard<std::mutex> lock(flushMutex_);
            if (flushQueue_.empty()) {
                std::shared_lock<std::shared_mutex> stateLock(mutex_);
                if (immutableMemTables_.empty()) {
                    return;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool Storage::isHealthy() const {
    return healthy_.load();
}

void Storage::applyMutation(
    const std::string& key,
    ValueEntry entry) {
    if (!healthy_.load()) {
        throw std::runtime_error("storage background flush failed");
    }
    if (entry.sequenceNumber != std::numeric_limits<std::uint64_t>::max()) {
        std::uint64_t current = nextLocalSequence_.load();
        const std::uint64_t desired = entry.sequenceNumber + 1;
        while (current < desired &&
               !nextLocalSequence_.compare_exchange_weak(current, desired)) {
        }
    }

    std::shared_ptr<FrozenMemTable> frozen;
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        const auto existing = activeMemTable_.find(key);
        if (existing != activeMemTable_.end()) {
            if (existing->second.sequenceNumber > entry.sequenceNumber) {
                return;
            }
            activeMemTableBytes_ -= entryBytes(existing->first, existing->second);
        }

        activeMemTableBytes_ += entryBytes(key, entry);
        activeMemTable_[key] = std::move(entry);
        maybeFreezeActiveLocked(frozen);
    }

    enqueueFlush(std::move(frozen));
}

void Storage::maybeFreezeActiveLocked(
    std::shared_ptr<FrozenMemTable>& frozen) {
    const bool entryLimitReached =
        memtableMaxEntries_ > 0 &&
        activeMemTable_.size() >= memtableMaxEntries_;
    const bool byteLimitReached =
        memtableMaxBytes_ > 0 &&
        activeMemTableBytes_ >= memtableMaxBytes_;

    if (!entryLimitReached && !byteLimitReached) {
        return;
    }

    frozen = std::make_shared<FrozenMemTable>();
    frozen->generation = nextSSTableGeneration_++;
    frozen->entries = std::move(activeMemTable_);
    activeMemTable_.clear();
    activeMemTableBytes_ = 0;
    immutableMemTables_.push_back(frozen);
}

void Storage::enqueueFlush(std::shared_ptr<FrozenMemTable> frozen) {
    if (!frozen) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(flushMutex_);
        flushQueue_.push_back(std::move(frozen));
    }
    flushCondition_.notify_one();
}

void Storage::flushWorkerLoop() {
    while (true) {
        std::shared_ptr<FrozenMemTable> frozen;
        {
            std::unique_lock<std::mutex> lock(flushMutex_);
            flushCondition_.wait(lock, [this] {
                return stopFlushThread_ || !flushQueue_.empty();
            });

            if (flushQueue_.empty()) {
                if (stopFlushThread_) {
                    return;
                }
                continue;
            }

            frozen = flushQueue_.front();
            flushQueue_.pop_front();
        }

        try {
            std::shared_ptr<SSTable> sstable = SSTableWriter::write(
                directory_,
                frozen->generation,
                frozen->entries);
            publishFlushedTable(frozen, std::move(sstable));
        } catch (...) {
            healthy_.store(false);
            return;
        }
    }
}

void Storage::publishFlushedTable(
    const std::shared_ptr<FrozenMemTable>& frozen,
    std::shared_ptr<SSTable> sstable) {
    std::vector<std::string> manifestFiles;

    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        sstablesNewestFirst_.insert(
            sstablesNewestFirst_.begin(),
            std::move(sstable));

        const auto immutable = std::find(
            immutableMemTables_.begin(),
            immutableMemTables_.end(),
            frozen);
        if (immutable != immutableMemTables_.end()) {
            immutableMemTables_.erase(immutable);
        }

        for (const std::shared_ptr<SSTable>& table : sstablesNewestFirst_) {
            manifestFiles.push_back(table->fileName());
        }
    }

    manifest_.save(manifestFiles);
}

void Storage::loadSSTables() {
    const std::vector<std::string> manifestFiles = manifest_.load();
    manifest_.removeOrphanedSSTables(manifestFiles);

    std::vector<std::shared_ptr<SSTable>> loaded;
    std::uint64_t maxGeneration = 0;

    for (const std::string& fileName : manifestFiles) {
        if (!hasSSTableNameShape(fileName)) {
            continue;
        }

        const std::filesystem::path path = directory_ / fileName;
        if (!std::filesystem::exists(path)) {
            continue;
        }

        auto sstable = std::make_shared<SSTable>(path);
        sstable->open();
        loaded.push_back(std::move(sstable));
        maxGeneration = std::max(maxGeneration, generationFromFileName(fileName));
    }

    std::sort(
        loaded.begin(),
        loaded.end(),
        [](const std::shared_ptr<SSTable>& left,
           const std::shared_ptr<SSTable>& right) {
            return generationFromFileName(left->fileName()) >
                generationFromFileName(right->fileName());
        });

    sstablesNewestFirst_ = std::move(loaded);
    nextSSTableGeneration_ = maxGeneration + 1;
}

std::uint64_t Storage::allocateLocalSequence() {
    return nextLocalSequence_.fetch_add(1);
}

std::size_t Storage::entryBytes(
    const std::string& key,
    const ValueEntry& entry) {
    return key.size() + entry.value.size() + sizeof(ValueEntry);
}
