/**
 * @file compio.hpp
 * @brief C++ API wrapper for the compression library.
 *
 * This header provides a modern C++ interface with RAII resource management,
 * stream-style I/O operators, and type-safe operations.
 */

#ifndef COMPIO_HPP
#define COMPIO_HPP

#include "compio.h"
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>

namespace compio {

/**
 * @brief Exception thrown on compio errors
 */
class Exception : public std::runtime_error {
public:
    explicit Exception(const std::string& msg, int code = 0)
        : std::runtime_error(code == 0 ? msg : msg + ": " + std::generic_category().message(code)), code_(code) {}

    /**
     * @brief The errno value of the failed call, 0 if it gave none
     */
    int code() const noexcept { return code_; }

private:
    int code_;
};

namespace detail {
    // errno is cleared first, so that a failure never reports the code of an earlier one
    template<typename Call>
    void check(Call&& call, const char* message) {
        errno = 0;
        if (call() != COMPIO_SUCCESS) {
            const int code = errno;
            throw Exception(message, code);
        }
    }
}

/**
 * @brief RAII wrapper for compio_config
 */
class Config {
public:
    Config() {
        compio_build_default_config(&config_);
    }

    Config& set_compressor(const compio_compressor& comp) {
        config_.compressor = comp;
        return *this;
    }

    Config& set_compression_goal(compio_compression_goal goal) {
        config_.compression_goal = goal;
        return *this;
    }

    Config& set_byte_shuffle(bool enable) {
        config_.byte_shuffle = enable;
        return *this;
    }

    Config& set_deduplicate(bool deduplicate) {
        config_.deduplicate = deduplicate;
        return *this;
    }

    Config& set_allow_compressor_change(bool allow) {
        config_.allow_compressor_change = allow;
        return *this;
    }

    Config& set_btree_degree(int degree) {
        config_.b_tree_degree = degree;
        return *this;
    }

    Config& set_block_size(int size) {
        config_.block_size = size;
        return *this;
    }

    Config& set_cache_nodes(int size) {
        config_.cache_size__nodes = size;
        return *this;
    }

    Config& set_cache_blocks(int size) {
        config_.cache_size__blocks = size;
        return *this;
    }

    Config& set_allocation_strategy(compio_allocation_strategy strategy) {
        config_.allocation_strategy = strategy;
        return *this;
    }

    Config& set_fill_holes(bool fill) {
        config_.fill_holes_with_zeros = fill;
        return *this;
    }

    Config& set_reserved_space_threshold(uint8_t threshold) {
        config_.reserved_space_threshold = threshold;
        return *this;
    }

    Config& set_fragmentation_threshold(uint8_t threshold) {
        config_.fragmentation_threshold = threshold;
        return *this;
    }

    /**
     * @brief Smallest and largest uncompressed block; the largest is at least twice the block size
     */
    Config& set_block_size_limits(int minimum, int maximum) {
        config_.block_size__minimum = minimum;
        config_.block_size__maximum = maximum;
        return *this;
    }

    Config& set_compression_threads(int threads) {
        config_.compression_threads = threads;
        return *this;
    }

    Config& set_defrag_step_bytes(uint64_t bytes) {
        config_.defrag_step_bytes = bytes;
        return *this;
    }

    Config& set_max_files(int files) {
        config_.max_files = files;
        return *this;
    }

    Config& set_checksum_type(compio_checksum_type type) {
        config_.checksum_type = type;
        return *this;
    }

    /**
     * @brief Without the journal a crash can lose the archive
     */
    Config& set_enable_wal(bool enable) {
        config_.enable_wal = enable;
        return *this;
    }

    Config& set_wal_sync_mode(compio_wal_sync_mode mode) {
        config_.wal_sync_mode = mode;
        return *this;
    }

    Config& set_wal_max_size(uint64_t bytes) {
        config_.wal_max_size_bytes = bytes;
        return *this;
    }

    Config& set_auto_batch_size(int operations) {
        config_.auto_batch_size = operations;
        return *this;
    }

    const compio_config* get() const { return &config_; }

private:
    compio_config config_;
};

// Forward declaration
class Archive;

/**
 * @brief RAII wrapper for compio_file with stream-like interface
 */
class File {
public:
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    File(File&& other) noexcept : file_(other.file_) {
        other.file_ = nullptr;
    }

    File& operator=(File&& other) noexcept {
        if (this != &other) {
            close();
            file_ = other.file_;
            other.file_ = nullptr;
        }
        return *this;
    }

    ~File() {
        close();
    }

    /**
     * @brief Write binary data to file
     */
    uint64_t write(const void* data, uint64_t size) {
        if (!file_) throw Exception("File is not open");
        return compio_write(data, size, file_);
    }

    /**
     * @brief Read binary data from file
     */
    uint64_t read(void* data, uint64_t size) {
        if (!file_) throw Exception("File is not open");
        return compio_read(data, size, file_);
    }

    /**
     * @brief Insert data at the current position, shifting the rest of the file forward
     */
    uint64_t insert(const void* data, uint64_t size) {
        if (!file_) throw Exception("File is not open");
        return compio_insert(data, size, file_);
    }

    /**
     * @brief Remove size bytes at the current position, shifting the rest of the file backward
     */
    uint64_t erase(uint64_t size) {
        if (!file_) throw Exception("File is not open");
        return compio_erase(size, file_);
    }

    /**
     * @brief Write typed data (binary)
     */
    template<typename T>
    typename std::enable_if<std::is_trivially_copyable<T>::value, File&>::type
    write_binary(const T& value) {
        uint64_t written = write(&value, sizeof(T));
        if (written != sizeof(T)) {
            throw Exception("Failed to write complete data");
        }
        return *this;
    }

    /**
     * @brief Read typed data (binary)
     */
    template<typename T>
    typename std::enable_if<std::is_trivially_copyable<T>::value, File&>::type
    read_binary(T& value) {
        uint64_t bytes_read = read(&value, sizeof(T));
        if (bytes_read != sizeof(T)) {
            throw Exception("Failed to read complete data");
        }
        return *this;
    }

    /**
     * @brief Stream output operator for trivially copyable types (binary write)
     */
    template<typename T>
    typename std::enable_if<std::is_trivially_copyable<T>::value, File&>::type
    operator<<(const T& value) {
        return write_binary(value);
    }

    /**
     * @brief Stream input operator for trivially copyable types (binary read)
     */
    template<typename T>
    typename std::enable_if<std::is_trivially_copyable<T>::value, File&>::type
    operator>>(T& value) {
        return read_binary(value);
    }

    /**
     * @brief Seek to position in file
     */
    void seek(int64_t offset, uint8_t origin = COMPIO_SEEK_SET) {
        if (!file_) throw Exception("File is not open");
        detail::check([&] { return compio_seek(file_, offset, origin); }, "Seek failed");
    }

    /**
     * @brief Get current position in file
     */
    uint64_t tell() const {
        if (!file_) throw Exception("File is not open");
        return compio_tell(file_);
    }

    /**
     * @brief Get current size of file
     */
    uint64_t get_size() const {
        if (!file_) throw Exception("File is not open");
        return compio_get_size(file_);
    }

    /**
     * @brief Check if sequential operations are being grouped into one journal transaction
     */
    bool is_auto_batching() const {
        if (!file_) throw Exception("File is not open");
        return compio_is_auto_batching(file_) != 0;
    }

    /**
     * @brief Operation counter of the automatic batching (see compio_get_auto_batch_count)
     */
    int auto_batch_count() const {
        if (!file_) throw Exception("File is not open");
        return compio_get_auto_batch_count(file_);
    }

    /**
     * @brief Handle for the C API; stays owned by this object
     */
    compio_file* get() const { return file_; }

    /**
     * @brief Check if file is open
     */
    bool is_open() const {
        return file_ != nullptr;
    }

    /**
     * @brief Close the file explicitly
     */
    void close() {
        if (file_) {
            compio_close_file(file_);
            file_ = nullptr;
        }
    }

private:
    friend class Archive;

    explicit File(compio_file* file) : file_(file) {}

    compio_file* file_;
};

/**
 * @brief Feature flags of the archive header (see compio_get_features)
 */
struct Features {
    uint64_t compat;
    uint64_t ro_compat;
    uint64_t incompat;
};

/**
 * @brief RAII wrapper for compio_archive
 */
class Archive {
public:
    /**
     * @brief Open archive with default config
     */
    Archive(const std::string& filepath, const std::string& mode) : Archive(filepath, mode, Config()) {}

    /**
     * @brief Open archive with custom config
     */
    Archive(const std::string& filepath, const std::string& mode, const Config& config) {
        errno = 0;
        archive_ = compio_open_archive(filepath.c_str(), mode.c_str(), config.get());
        if (!archive_) {
            const int code = errno;
            throw Exception("Failed to open archive: " + filepath, code);
        }
    }

    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;

    Archive(Archive&& other) noexcept : archive_(other.archive_) {
        other.archive_ = nullptr;
    }

    Archive& operator=(Archive&& other) noexcept {
        if (this != &other) {
            release();
            archive_ = other.archive_;
            other.archive_ = nullptr;
        }
        return *this;
    }

    ~Archive() {
        release();
    }

    /**
     * @brief Open file within archive
     */
    File open_file(const std::string& name) {
        if (!archive_) throw Exception("Archive is not open");
        errno = 0;
        compio_file* file = compio_open_file(name.c_str(), archive_);
        if (!file) {
            const int code = errno;
            throw Exception("Failed to open file: " + name, code);
        }
        return File(file);
    }

    /**
     * @brief Remove file from archive
     */
    void remove_file(const std::string& name) {
        if (!archive_) throw Exception("Archive is not open");
        errno = 0;
        if (compio_remove_file(archive_, name.c_str()) != COMPIO_SUCCESS) {
            const int code = errno;
            throw Exception("Failed to remove file: " + name, code);
        }
    }

    /**
     * @brief Flush all cached data to filesystem
     */
    void flush() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_flush(archive_); }, "Failed to flush archive");
    }

    /**
     * @brief Compact the archive; open files stay usable, no batch may be active
     */
    void defragment() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_defragment(archive_); }, "Defragmentation failed");
    }

    /**
     * @brief Pack new blocks with another compressor; stored blocks keep their codec
     */
    void set_compressor(const compio_compressor &compressor) {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_set_compressor(archive_, &compressor); }, "Setting the compressor failed");
    }

    /**
     * @brief Make blocks written by an external compressor readable
     */
    void register_compressor(const compio_compressor &compressor) {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_register_compressor(archive_, &compressor); }, "Registering the compressor failed");
    }

    /**
     * @brief Rewrite blocks of other codecs with the current compressor
     * @return number of rewritten blocks
     */
    uint64_t recompress() {
        if (!archive_) throw Exception("Archive is not open");
        uint64_t rewritten = 0;
        detail::check([&] { return compio_recompress(archive_, &rewritten); }, "Recompression failed");
        return rewritten;
    }

    /**
     * @brief Start a transaction over the whole archive (see compio_begin_transaction)
     */
    void begin_transaction() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_begin_transaction(archive_); }, "Starting the transaction failed");
    }

    /**
     * @brief Make the transaction durable
     */
    void commit_transaction() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_commit_transaction(archive_); }, "Committing the transaction failed");
    }

    /**
     * @brief Drop the changes of the transaction
     */
    void abort_transaction() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_abort_transaction(archive_); }, "Aborting the transaction failed");
    }

    /**
     * @brief Start a batch of operations that is committed as a whole (see compio_begin_batch)
     */
    void begin_batch() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_begin_batch(archive_); }, "Starting the batch failed");
    }

    /**
     * @brief Commit the batch; nested batches are committed with the outermost one
     */
    void end_batch() {
        if (!archive_) throw Exception("Archive is not open");
        detail::check([&] { return compio_end_batch(archive_); }, "Ending the batch failed");
    }

    /**
     * @brief How much of the container is free and how it is split
     */
    compio_fragmentation_stats fragmentation_stats() const {
        if (!archive_) throw Exception("Archive is not open");
        compio_fragmentation_stats stats{};
        detail::check([&] { return compio_get_fragmentation_stats(archive_, &stats); },
                      "Reading the fragmentation statistics failed");
        return stats;
    }

    /**
     * @brief Feature flags recorded in the archive header
     */
    Features features() const {
        if (!archive_) throw Exception("Archive is not open");
        Features f{};
        detail::check([&] { return compio_get_features(archive_, &f.compat, &f.ro_compat, &f.incompat); },
                      "Reading the feature flags failed");
        return f;
    }

    /**
     * @brief Handle for the C API; stays owned by this object
     */
    compio_archive* get() const { return archive_; }

    /**
     * @brief Check if archive is open
     */
    bool is_open() const {
        return archive_ != nullptr;
    }

    /**
     * @brief Close the archive explicitly; throws if the last changes could not be written
     *
     * The destructor closes it as well, but cannot report a failure.
     */
    void close() {
        errno = 0;
        if (!release()) {
            const int code = errno;
            throw Exception("Failed to close archive", code);
        }
    }

private:
    bool release() noexcept {
        compio_archive *archive = archive_;
        archive_ = nullptr;
        return !archive || compio_close_archive(archive) == COMPIO_SUCCESS;
    }

    compio_archive* archive_;
};

/**
 * @brief Transaction that is aborted unless commit() was called
 *
 * Covers the whole archive, like compio_begin_transaction(). Must not outlive the archive object;
 * closing the archive earlier aborts the transaction.
 */
class Transaction {
public:
    explicit Transaction(Archive& archive) : archive_(archive) {
        archive_.begin_transaction();
        open_ = true;
    }

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    ~Transaction() {
        if (open_ && archive_.is_open()) compio_abort_transaction(archive_.get());
    }

    /**
     * @brief Make the changes durable
     *
     * A failure with code() == EBUSY means that a batch is still open: end it and commit again.
     */
    void commit() {
        if (!open_) throw Exception("Transaction is over");
        // After a failure the transaction may still be open, then the destructor aborts it.
        archive_.commit_transaction();
        open_ = false;
    }

    /**
     * @brief Drop the changes now and learn whether that worked
     */
    void abort() {
        if (!open_) throw Exception("Transaction is over");
        open_ = false;
        archive_.abort_transaction();
    }

private:
    Archive& archive_;
    bool open_ = false;
};

/**
 * @brief Batch that ends with the scope
 *
 * A batch cannot be undone: leaving the scope with an exception commits what was done so far.
 * Use Transaction to drop it. Must not outlive the archive object.
 */
class Batch {
public:
    explicit Batch(Archive& archive) : archive_(archive) {
        archive_.begin_batch();
        open_ = true;
    }

    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;

    ~Batch() {
        if (open_ && archive_.is_open()) compio_end_batch(archive_.get());
    }

    /**
     * @brief Commit the batch; throws on a failure, which the destructor cannot report
     */
    void end() {
        if (!open_) throw Exception("Batch is over");
        open_ = false;
        archive_.end_batch();
    }

private:
    Archive& archive_;
    bool open_ = false;
};

/**
 * @brief Compression type recorded in the header of an archive
 */
inline compio_compression_type compression_type(const std::string& filepath) {
    compio_compression_type type{};
    detail::check([&] { return compio_get_compression_type(filepath.c_str(), &type); },
                  "Reading the compression type failed");
    return type;
}

/**
 * @brief Save what is left of a damaged archive into a directory (see compio_repair)
 * @return number of recovered files
 */
inline int repair(const std::string& filepath, const std::string& output_dir) {
    errno = 0;
    const int recovered = compio_repair(filepath.c_str(), output_dir.c_str());
    if (recovered < 0) {
        const int code = errno;
        throw Exception("Repair failed: " + filepath, code);
    }
    return recovered;
}

/**
 * @brief Helper functions for building compressors
 */
namespace compressors {
    inline compio_compressor dummy() {
        compio_compressor comp;
        compio_build_dummy_compressor(&comp);
        return comp;
    }

    inline compio_compressor zlib() {
        compio_compressor comp;
        compio_build_zlib_compressor(&comp);
        return comp;
    }

    inline compio_compressor zlib(int level) {
        compio_compressor comp;
        compio_build_zlib_compressor_with_level(&comp, level);
        return comp;
    }

    inline compio_compressor lz4() {
        compio_compressor comp;
        compio_build_lz4_compressor(&comp);
        return comp;
    }

    inline compio_compressor lz4(int level) {
        compio_compressor comp;
        compio_build_lz4_compressor_with_level(&comp, level);
        return comp;
    }

    inline compio_compressor zstd() {
        compio_compressor comp;
        compio_build_zstd_compressor(&comp);
        return comp;
    }

    inline compio_compressor zstd(int level) {
        compio_compressor comp;
        compio_build_zstd_compressor_with_level(&comp, level);
        return comp;
    }

    inline compio_compressor brotli() {
        compio_compressor comp;
        compio_build_brotli_compressor(&comp);
        return comp;
    }

    inline compio_compressor brotli(int level) {
        compio_compressor comp;
        compio_build_brotli_compressor_with_level(&comp, level);
        return comp;
    }

    /**
     * @brief Built-in compressor of a type, e.g. the one compression_type() returned
     */
    inline compio_compressor by_type(compio_compression_type type) {
        compio_compressor comp;
        detail::check([&] { return compio_build_compressor_by_type(&comp, type); }, "Not a built-in compressor");
        return comp;
    }
}

} // namespace compio

#endif // COMPIO_HPP

