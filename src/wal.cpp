#include "compio/wal.hpp"
#include "compio/compio_file.hpp"
#include <algorithm>
#include <cerrno>
#include <iterator>
#include <vector>
#include <iostream>
#include <cinttypes> // for PRIu64

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

// Use existing utils if possible, but FNV-1a is simple enough to include here
// Or use utils.hpp
#include "compio/utils.hpp"

namespace compio {

// Helper for Little-Endian I/O
static bool write_u32_le(FILE* f, uint32_t v) {
    if (is_big_endian()) swap_uint32(&v);
    return fwrite(&v, sizeof(v), 1, f) == 1;
}

static bool read_u32_le(FILE* f, uint32_t* v) {
    if (fread(v, sizeof(*v), 1, f) != 1) return false;
    if (is_big_endian()) swap_uint32(v);
    return true;
}

// Record: [type u8][epoch u64][addr u64][size u64][checksum u32][payload]. The
// checksum covers the 25 header bytes before it and the payload, so a torn or
// bit-rotted header can never redirect a valid payload to another address. It is
// CRC32C; journals of earlier versions carry FNV-1a, which recovery still accepts
// so that a journal left by a crash survives an upgrade.
static constexpr size_t kRecordFieldsBytes = 1 + 8 + 8 + 8;
static constexpr uint64_t kRecordHeaderBytes = kRecordFieldsBytes + 4;
static constexpr uint64_t kMaxRecordPayload = 64ULL * 1024 * 1024;
static constexpr uint64_t kMaxOperationData = kMaxRecordPayload / 2;
// Not a seekable offset, so a version that does not know operation records fails to
// apply one as a block image and leaves the journal alone.
static constexpr uint64_t kNoAddress = UINT64_MAX;

static void put_u64_le(uint8_t* out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
}

static uint64_t get_u64_le(const uint8_t* in) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(in[i]) << (8 * i);
    return v;
}

static void encode_record_fields(uint8_t* out, WalRecordType type, uint64_t epoch, uint64_t addr, uint64_t size) {
    out[0] = static_cast<uint8_t>(type);
    put_u64_le(out + 1, epoch);
    put_u64_le(out + 9, addr);
    put_u64_le(out + 17, size);
}

namespace {

struct ParsedRecord {
    uint8_t type = 0;
    uint64_t epoch = 0;
    uint64_t addr = 0;
    std::vector<uint8_t> payload;
};

// Reads the record at the current position. False when it is truncated, claims
// more than the file holds, or fails its checksum.
bool read_record(FILE* f, int64_t file_size, ParsedRecord* rec) {
    uint8_t fields[kRecordFieldsBytes];
    if (fread(fields, 1, sizeof(fields), f) != sizeof(fields)) return false;
    uint32_t expected;
    if (!read_u32_le(f, &expected)) return false;

    const uint64_t size = get_u64_le(fields + 17);
    const int64_t pos = ftell64(f);
    if (pos < 0 || size > static_cast<uint64_t>(file_size - pos) || size > kMaxRecordPayload) return false;

    rec->payload.assign(size, 0);
    if (size > 0 && fread(rec->payload.data(), 1, size, f) != size) return false;

    uint32_t computed = crc32c(fields, sizeof(fields));
    if (size > 0) computed = crc32c_continue(computed, rec->payload.data(), size);
    if (computed != expected) {
        uint32_t legacy = fnv1a_32(fields, sizeof(fields));
        if (size > 0) legacy = fnv1a_32_continue(legacy, rec->payload.data(), size);
        if (legacy != expected) return false;
    }

    rec->type = fields[0];
    rec->epoch = get_u64_le(fields + 1);
    rec->addr = get_u64_le(fields + 9);
    return true;
}

bool is_operation(uint8_t type) {
    return type >= static_cast<uint8_t>(WalRecordType::CREATE) && type <= static_cast<uint8_t>(WalRecordType::ERASE);
}

// Payload: [name length u16][name][pos u64][size u64][data]
bool parse_operation(ParsedRecord& rec, WalOp* op) {
    const std::vector<uint8_t>& in = rec.payload;
    if (in.size() < 2) return false;
    const size_t name_len = static_cast<size_t>(in[0]) | static_cast<size_t>(in[1]) << 8;
    const size_t fixed = 2 + name_len + 16;
    if (in.size() < fixed) return false;
    op->type = static_cast<WalRecordType>(rec.type);
    op->name.assign(reinterpret_cast<const char*>(in.data()) + 2, name_len);
    op->pos = get_u64_le(in.data() + 2 + name_len);
    op->size = get_u64_le(in.data() + 10 + name_len);
    const bool carries_data = op->type == WalRecordType::WRITE || op->type == WalRecordType::INSERT;
    if (in.size() - fixed != (carries_data ? op->size : 0)) return false;
    rec.payload.erase(rec.payload.begin(), rec.payload.begin() + static_cast<std::ptrdiff_t>(fixed));
    op->data = std::move(rec.payload);
    return true;
}

bool truncate_stream(FILE* f, uint64_t size) {
#ifdef _WIN32
    return _chsize_s(_fileno(f), static_cast<int64_t>(size)) == 0;
#else
    return ftruncate(fileno(f), static_cast<off_t>(size)) == 0;
#endif
}

}  // namespace

bool WalManager::sync_wal() {
    if (failed_) return false;
    // A flush that fails midway leaves an unknown part of the buffer in the file.
    if (fflush(wal_file_) != 0) {
        failed_ = true;
        return false;
    }
    if (!compio::sync_file(wal_file_)) {
        failed_ = true;
        return false;
    }
    return true;
}

// A record that fails midway leaves a fragment in the file, and later records would land
// behind it, where recovery cannot get past. Cut the journal back to where the record began.
// If that is not possible the journal can no longer be trusted: nothing is logged after.
bool WalManager::abandon_record(uint64_t start) {
    fclose(wal_file_); // may write out what was buffered; the file is measured afterwards
    wal_file_ = nullptr;
    current_wal_size_ = start;

    bool cut = false;
    if (FILE* f = fopen(wal_path_.c_str(), "rb+")) {
        if (fseek64(f, 0, SEEK_END) == 0) {
            const int64_t size = ftell64(f);
            if (size >= 0 && static_cast<uint64_t>(size) >= start) {
#ifdef _WIN32
                cut = _chsize_s(_fileno(f), static_cast<int64_t>(start)) == 0;
#else
                cut = ftruncate(fileno(f), static_cast<off_t>(start)) == 0;
#endif
            }
        }
        fclose(f);
    }
    if (cut) wal_file_ = fopen(wal_path_.c_str(), "ab+");
    if (!wal_file_) failed_ = true;
    return false;
}

bool WalManager::write_record(WalRecordType type, uint64_t addr, const iovec_buf* buffers, size_t count) {
    if (failed_) return false;
    const uint64_t start = current_wal_size_;
    uint64_t size = 0;
    for (size_t i = 0; i < count; ++i) size += buffers[i].size;

    uint8_t fields[kRecordFieldsBytes];
    encode_record_fields(fields, type, epoch_, addr, size);
    uint32_t checksum = crc32c(fields, sizeof(fields));
    for (size_t i = 0; i < count; ++i) {
        if (buffers[i].size > 0) {
            checksum = crc32c_continue(checksum, static_cast<const uint8_t*>(buffers[i].data), buffers[i].size);
        }
    }

    if (fwrite(fields, 1, sizeof(fields), wal_file_) != sizeof(fields)) return abandon_record(start);
    if (!write_u32_le(wal_file_, checksum)) return abandon_record(start);
    for (size_t i = 0; i < count; ++i) {
        if (buffers[i].size > 0 && fwrite(buffers[i].data, 1, buffers[i].size, wal_file_) != buffers[i].size) {
            return abandon_record(start);
        }
    }
    current_wal_size_ += kRecordHeaderBytes + size;
    return true;
}

WalManager::WalManager(const std::string& archive_path)
    : wal_path_(archive_path + ".wal"),
      wal_file_(nullptr),
      current_transaction_id_(0),
      current_wal_size_(0) {}

WalManager::~WalManager() {
    close();
}

bool WalManager::open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (wal_file_) return true;

    // An empty journal may come from a process that died before it had synced the directory:
    // without the entry a power cut takes every operation logged here.
    struct stat existing;
    const bool existed = stat(wal_path_.c_str(), &existing) == 0 && existing.st_size > 0;

    // Open for append/update, binary
    wal_file_ = fopen(wal_path_.c_str(), "ab+");
    if (!wal_file_) {
        // Maybe try to create it? "ab+" should create if not exists.
        return false;
    }
    if (!existed && !compio::sync_parent_directory(wal_path_)) {
        fclose(wal_file_);
        wal_file_ = nullptr;
        return false;
    }
    
    // Initialize current WAL size
    if (fseek64(wal_file_, 0, SEEK_END) != 0) {
        fclose(wal_file_);
        wal_file_ = nullptr;
        return false;
    }
    int64_t size = ftell64(wal_file_);
    if (size < 0) {
        fclose(wal_file_);
        wal_file_ = nullptr;
        return false;
    }
    current_wal_size_ = static_cast<uint64_t>(size);
    
    return true;
}

void WalManager::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (wal_file_) {
        fclose(wal_file_);
        wal_file_ = nullptr;
    }
}

bool WalManager::log_write(WalRecordType type, uint64_t addr, const void* data, uint64_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!wal_file_) return false;
    const iovec_buf buffer{data, size};
    // Flush to the OS is deferred until commit or sync: batched writes stay cheap.
    return write_record(type, addr, &buffer, 1);
}

bool WalManager::log_op(WalRecordType type, const std::string& name, uint64_t pos, uint64_t size, const void* data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (gap_) return false;
    if (!wal_file_ || name.size() > UINT16_MAX) {
        gap_ = true;
        return false;
    }
    const uint8_t name_len[2] = {static_cast<uint8_t>(name.size()), static_cast<uint8_t>(name.size() >> 8)};
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint64_t done = 0;
    do {
        const uint64_t part = bytes ? std::min(size - done, kMaxOperationData) : size;
        uint8_t range[16];
        put_u64_le(range, pos + done);
        put_u64_le(range + 8, part);
        const iovec_buf buffers[] = {{name_len, sizeof(name_len)},
                                     {name.data(), name.size()},
                                     {range, sizeof(range)},
                                     {bytes ? bytes + done : nullptr, bytes ? part : 0}};
        if (!write_record(type, kNoAddress, buffers, 4)) {
            gap_ = true;
            return false;
        }
        done += part;
    } while (done < size && bytes);
    return true;
}

void WalManager::begin_transaction() {
    std::unique_lock<std::mutex> lock(mutex_);
    begin_transaction_impl();
}

void WalManager::begin_transaction_impl() {
    if (!wal_file_) {
        // We allow begin_transaction on unopened WAL to support read-only archives 
        // that might call it via guards but never write.
        // But if we intend to write, log_write will fail.
        // We should track depth anyway to balance with commit/rollback.
        transaction_depth_++;
        return;
    }

    if (transaction_depth_ == 0) {
        current_transaction_id_++;
    }
    transaction_depth_++;
}

void WalManager::set_sync_mode(compio_wal_sync_mode mode) {
    std::unique_lock<std::mutex> lock(mutex_);
    sync_mode_ = mode;
}

bool WalManager::commit_transaction() {
    std::unique_lock<std::mutex> lock(mutex_);
    return commit_transaction_impl(sync_mode_);
}

bool WalManager::commit_transaction_impl(compio_wal_sync_mode sync_mode) {
    if (transaction_depth_ > 0) {
        transaction_depth_--;
    } else {
        return false;
    }

    if (!wal_file_) return true; // No-op success for read-only scenario

    if (transaction_depth_ > 0) return true; // Nested commit, defer actual commit
    if (gap_) return false;

    if (!write_record(WalRecordType::COMMIT, 0, nullptr, 0)) return false;

    // Based on sync_mode, decide whether to fsync, fflush, or nothing
    if (sync_mode == COMPIO_WAL_SYNC_ALWAYS) {
        if (!sync_wal()) return false;
    } else if (sync_mode != COMPIO_WAL_SYNC_OFF) {
        if (fflush(wal_file_) != 0) {
            failed_ = true;
            return false;
        }
    }

    return true;
}

void WalManager::rollback_transaction() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transaction_depth_ > 0) {
        transaction_depth_--;
    }
}

bool WalManager::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!wal_file_) return false;
    
    if (transaction_depth_ > 0) {
        // Defer sync until outermost commit
        return true;
    }
    
    return sync_wal();
}

bool WalManager::checkpoint() {
    std::unique_lock<std::mutex> lock(mutex_);
    
    // Can only checkpoint if no active transaction
    if (transaction_depth_ > 0) return false;
    
    if (!wal_file_) return true; // Nothing to truncate
    if (failed_) return false;   // The journal may hold the only copy of lost pages

    // The header this journal extends may already be replaced: records of the next epoch
    // must not land behind the old ones, so a checkpoint that fails ends all logging.
    if (fflush(wal_file_) != 0) {
        failed_ = true;
        return false;
    }

#ifdef _WIN32
    int fd = _fileno(wal_file_);
    if (_chsize_s(fd, 0) != 0 || _lseek(fd, 0, SEEK_SET) == -1) {
        failed_ = true;
        return false;
    }
#else
    int fd = fileno(wal_file_);
    if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) < 0) {
        failed_ = true;
        return false;
    }
#endif
    if (!sync_wal()) return false;

    // Update stdio buffer position as well
    rewind(wal_file_);
    current_wal_size_ = 0;
    gap_ = false;

    return true;
}

bool WalManager::clear() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (wal_file_) {
        fclose(wal_file_);
        wal_file_ = nullptr;
    }
    
    // Truncate file. The truncation and a new directory entry must reach the disk, or a
    // journal of an earlier archive at this path can come back and be replayed.
    struct stat existing;
    const bool existed = stat(wal_path_.c_str(), &existing) == 0;
    const bool had_content = existed && existing.st_size > 0;
    FILE* truncated = fopen(wal_path_.c_str(), "wb"); // 'w' truncates
    if (!truncated) return false;
    const bool durable = (existed && !had_content) ||
                         (compio::sync_file(truncated) && (existed || compio::sync_parent_directory(wal_path_)));
    fclose(truncated);
    if (!durable) return false;
    
    gap_ = false;

    // Reopen in append mode
    lock.unlock();
    return open();
}

bool WalManager::has_pending_recovery() const {
    struct stat st;
    if (stat(wal_path_.c_str(), &st) == 0) {
        return st.st_size > 0;
    }
    return errno != ENOENT; // what cannot be examined is left to recover() to refuse
}

bool WalManager::recover(FILE* archive_file, uint64_t epoch, std::vector<uint8_t>* meta, std::vector<WalOp>* ops) {
    std::unique_lock<std::mutex> lock(mutex_);
    // Close current handle if open, to read from start
    if (wal_file_) {
        fclose(wal_file_);
        wal_file_ = nullptr;
    }

    FILE* wal_in = fopen(wal_path_.c_str(), "rb");
    if (!wal_in) return errno == ENOENT; // No WAL, nothing to recover

    // A journal that cannot be read is not an empty one.
    const int64_t size = fseek64(wal_in, 0, SEEK_END) == 0 ? ftell64(wal_in) : -1;
    if (size < 0 || fseek64(wal_in, 0, SEEK_SET) != 0) {
        fprintf(stderr, "[WAL] Failed to seek during recovery.\n");
        fclose(wal_in);
        return false;
    }

    if (size == 0) {
        fclose(wal_in);
        return true;
    }

    // Pass 1: the committed prefix is every record up to the last COMMIT, as long
    // as each record is intact and extends the header of the given epoch. A torn
    // tail, a corrupt record or a journal left over from an older publication ends
    // the scan; what follows is never replayed.
    uint64_t valid_limit = 0;
    ParsedRecord rec;
    bool readable = true;
    // A passing read error must not look like a torn tail, which is cut off below.
    auto read_next = [&] {
        const int64_t start = ftell64(wal_in);
        if (read_record(wal_in, size, &rec)) return true;
        clearerr(wal_in);
        readable = start >= 0 && fseek64(wal_in, start, SEEK_SET) == 0;
        if (!readable || read_record(wal_in, size, &rec)) return readable;
        readable = !ferror(wal_in);
        return false;
    };
    while (epoch != genesis_epoch && read_next()) {
        // The header this journal extends was published and is unreadable now. The previous one
        // refers to space that was free to be reused since.
        if (rec.epoch > epoch && valid_limit == 0) {
            fprintf(stderr, "[WAL] The journal belongs to a newer header than the archive has.\n");
            fclose(wal_in);
            return false;
        }
        if (rec.epoch != epoch) break;
        if (rec.type == static_cast<uint8_t>(WalRecordType::COMMIT)) {
            if (rec.addr != 0 || !rec.payload.empty()) break;
            valid_limit = ftell64(wal_in);
        }
    }

    // Pass 2: Replay up to valid_limit
    bool success = readable && fseek64(wal_in, 0, SEEK_SET) == 0;
    if (!success) fprintf(stderr, "[WAL] Failed to read the journal.\n");

    // Buffer of pending records for the current transaction. These are only
    // applied to the archive when a COMMIT record is encountered.
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> pending_records;
    std::vector<uint8_t> pending_meta;
    bool has_pending_meta = false;
    bool has_meta = false;
    std::vector<WalOp> pending_ops;
    if (ops) ops->clear();

    while (success) {
        int64_t pos = ftell64(wal_in);
        if (pos < 0) {
            fprintf(stderr, "[WAL] ftell64 failed during recovery.\n");
            success = false;
            break;
        }
        if (static_cast<uint64_t>(pos) >= valid_limit) {
            break;
        }
        if (!read_record(wal_in, size, &rec)) {
            fprintf(stderr, "[WAL] Record changed between recovery passes at offset %" PRId64 ".\n", pos);
            success = false;
            break;
        }

        // On COMMIT, apply all buffered records atomically to the archive.
        if (rec.type == static_cast<uint8_t>(WalRecordType::COMMIT)) {
            for (const auto &pending : pending_records) {
                const std::vector<uint8_t> &rec_data = pending.second;
                if (fseek64(archive_file, pending.first, SEEK_SET) != 0) {
                    fprintf(stderr, "[WAL] Failed to seek during recovery.\n");
                    success = false;
                    break;
                }
                if (!rec_data.empty() &&
                    fwrite(rec_data.data(), 1, rec_data.size(), archive_file) != rec_data.size()) {
                    fprintf(stderr, "[WAL] Failed to write recovered data to archive.\n");
                    success = false;
                    break;
                }
            }
            if (!success) {
                break;
            }
            // Successfully applied this transaction; clear buffer for next one.
            pending_records.clear();
            if (has_pending_meta && meta) {
                *meta = std::move(pending_meta);
                has_meta = true;
            }
            has_pending_meta = false;
            if (ops) {
                std::move(pending_ops.begin(), pending_ops.end(), std::back_inserter(*ops));
                pending_ops.clear();
            }
            continue;
        }

        if (is_operation(rec.type)) {
            WalOp op;
            if (!ops || !parse_operation(rec, &op)) {
                fprintf(stderr, "[WAL] Operation record cannot be recovered at offset %" PRId64 ".\n", pos);
                success = false;
                break;
            }
            pending_ops.push_back(std::move(op));
            continue;
        }

        // Non-COMMIT records are buffered until we see a COMMIT.
        if (rec.type == static_cast<uint8_t>(WalRecordType::META)) {
            pending_meta = std::move(rec.payload);
            has_pending_meta = true;
            continue;
        }
        pending_records.emplace_back(rec.addr, std::move(rec.payload));
    }

    fclose(wal_in);
    
    if (!success) {
        fprintf(stderr, "[WAL] Recovery failed or incomplete. WAL file preserved.\n");
        // Reopen for append? Or leave closed?
        // Open logic usually expects WAL to be ready if we return true.
        // Return false to signal failure.
        return false;
    }

    // Clear WAL after successful recovery
    // Sync archive first
    if (!compio::sync_file(archive_file)) return false;

    // META and operations are applied by the caller, which truncates the WAL once the
    // result is published. The uncommitted tail goes now: a later COMMIT must not reach it.
    if (has_meta || (ops && !ops->empty())) {
        FILE* kept = fopen(wal_path_.c_str(), "rb+");
        if (!kept) return false;
        const bool cut = truncate_stream(kept, valid_limit) && compio::sync_file(kept);
        fclose(kept);
        if (!cut) return false;
        lock.unlock();
        return open();
    }

    // Now clear WAL (durable truncation)
    FILE* wal_trunc = fopen(wal_path_.c_str(), "wb");
    if (wal_trunc) {
        compio::sync_file(wal_trunc);
        fclose(wal_trunc);
    }

    // Reopen for append
    lock.unlock();
    return open();
}

void WalManager::set_epoch(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    epoch_ = epoch;
}

void WalManager::begin_batch() {
    std::lock_guard<std::mutex> lock(mutex_);
    batch_depth_++;
}

bool WalManager::discard_batch() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        batch_depth_ = 0;
        transaction_depth_ = 0;
    }
    return checkpoint();
}

bool WalManager::end_batch() {
    std::unique_lock<std::mutex> lock(mutex_);
    
    if (batch_depth_ <= 0) {
        return false;
    }
    
    batch_depth_--;
    
    if (batch_depth_ > 0) {
        return true;
    }
    
    if (failed_) return false;
    // Nothing to commit past a gap; the publication that follows ends it.
    if (!wal_file_ || gap_) return true;
    
    if (transaction_depth_ != 0) {
        return true;
    }
    
    compio_wal_sync_mode mode = sync_mode_;
    
    // Call internal version without lock to avoid deadlock
    begin_transaction_impl();
    return commit_transaction_impl(mode);
}
} // namespace compio
