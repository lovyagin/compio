#include "compio.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cinttypes>
#include <memory>
#include <utility>
#include <cerrno>
#include <filesystem>
#include <limits>
#include <map>
#include <vector>
#include <set>
#include <unordered_map>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "compio/allocator.hpp"
#include "compio/compio_file.hpp"
#include "compio/debug_print.hpp"
#include "compio/file.hpp"
#include "compio/utils.hpp"
#include "compio/btree.hpp"
#include "compio/compressor_set.hpp"

#include <thread>

using namespace compio;
namespace fs = std::filesystem;

void compio_build_default_config(compio_config *result) {
    result->b_tree_degree = 16;
    compio_build_lz4_compressor(&result->compressor);
    result->compression_goal = COMPIO_GOAL_NONE;
    result->byte_shuffle = false;
    result->allow_compressor_change = false;
    result->deduplicate = false;
    result->fill_holes_with_zeros = false;
    result->block_size = 1 << 14;        // 16KB - balanced for performance and fragmentation
    result->block_size__minimum = 1 << 9;   // 512B min (compatible with test overrides)
    result->block_size__maximum = 1 << 18;  // 256KB max
    result->cache_size__nodes = 1024;
    result->cache_size__blocks = 8192;
    result->compression_threads = 0;
    result->allocation_strategy = COMPIO_ALLOC_BEST_FIT;
    result->fragmentation_threshold = 30;
    result->reserved_space_threshold = 0;
    result->defrag_step_bytes = 0;
    result->max_files = COMPIO_MAX_FILES;
    result->wal_max_size_bytes = 64 * 1024 * 1024; // 64 MB
    result->checksum_type = COMPIO_CHECKSUM_CRC32C;
    result->wal_sync_mode = COMPIO_WAL_SYNC_NORMAL;
    result->auto_batch_size = 8; // Conservative default for performance
    result->enable_wal = true;
}

int compio_get_compression_type(const char *fp, compio_compression_type *t) {
    if (!fp || !t) {
        return -1;
    }
    FILE *file = fopen(fp, "rb");
    if (file == nullptr) {
        return -1;
    }

    if (is_file_empty(file)) {
        fclose(file);
        return -2;
    }

    header h;
    if (!h.load_and_validate(file, 0)) {
        // Slot 1 is not consulted here; fail gracefully instead of asserting.
        WARNING_PRINT("warning: compio_get_compression_type: header at slot 0 is invalid/corrupted.\n");
        fclose(file);
        return -3; // Corruption error
    }
    *t = (compio_compression_type)h.compression_type;

    fclose(file);
    return 0;
}

static bool flush_header_double_buffered(compio_archive *archive);
static bool flush_impl(compio_archive *archive, bool *stale_space_over_threshold = nullptr);

// Exclusive access to the archive, counted as a change for compio_flush.
struct change_lock {
    std::unique_lock<std::shared_mutex> lock;
    explicit change_lock(compio_archive *archive) : lock(archive->mutex) { ++archive->changes; }
};

static uint64_t read_le(const uint8_t *p, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= static_cast<uint64_t>(p[i]) << (8 * i);
    return value;
}

// Adopt the state of the last committed operation found in the journal. The record
// holds only the files table entries changed since the header was published, so it
// is applied on top of the table that header references.
static bool apply_wal_meta(smart_infile_object<compio::header> &header_obj, const std::vector<uint8_t> &meta) {
    constexpr size_t fixed_size = 4 * sizeof(uint64_t) + sizeof(uint32_t);
    if (meta.size() < fixed_size) return false;
    const uint64_t index_root = read_le(meta.data(), 8);
    const uint64_t file_size = read_le(meta.data() + 8, 8);
    const uint64_t file_count = read_le(meta.data() + 16, 8);
    const uint64_t next_file_id = read_le(meta.data() + 24, 8);
    const uint32_t changes = static_cast<uint32_t>(read_le(meta.data() + 32, 4));

    compio::files_table table = header_obj->ftable;
    size_t pos = fixed_size;
    for (uint32_t i = 0; i < changes; ++i) {
        if (meta.size() - pos < 1 + sizeof(uint16_t)) return false;
        const bool present = meta[pos++] != 0;
        const size_t name_len = static_cast<size_t>(read_le(meta.data() + pos, 2));
        pos += 2;
        const size_t body = present ? 2 * sizeof(uint64_t) : 0;
        if (meta.size() - pos < body + name_len) return false;
        const std::string name(reinterpret_cast<const char *>(meta.data() + pos + body), name_len);
        if (present) {
            compio::files_table::file *entry = table.add(name.c_str());
            if (!entry) return false;
            entry->size = read_le(meta.data() + pos, 8);
            entry->file_id = read_le(meta.data() + pos + 8, 8);
        } else {
            table.remove(name.c_str());
        }
        pos += body + name_len;
    }
    if (pos != meta.size() || table.files.size() != file_count) return false;
    table.next_file_id = std::max(table.next_file_id, next_file_id);

    header_obj->index_root = index_root;
    header_obj->file_size = std::max(header_obj->file_size, file_size);
    header_obj->ftable = std::move(table);
    return true;
}

// Re-executes the committed operations of the journal on the published state.
static bool replay_wal_ops(compio_archive *archive, const std::vector<compio::WalOp> &ops) {
    std::unordered_map<std::string, compio_file *> files;
    bool ok = true;
    for (const compio::WalOp &op : ops) {
        const char *name = op.name.c_str();
        if (op.type == compio::WalRecordType::REMOVE) {
            if (const auto open = files.find(op.name); open != files.end()) {
                compio_close_file(open->second);
                files.erase(open);
            }
            ok = compio_remove_file(archive, name) == 0;
        } else if (op.type != compio::WalRecordType::CREATE &&
                   !readonly(archive->header, header)->ftable.find(name)) {
            ok = false;
        } else {
            compio_file *file = files[op.name];
            if (!file) file = files[op.name] = compio_open_file(name, archive);
            if (!file) {
                ok = false;
            } else {
                file->cursor = op.pos;
                if (op.type == compio::WalRecordType::WRITE) {
                    ok = compio_write(op.data.data(), op.size, file) == op.size;
                } else if (op.type == compio::WalRecordType::INSERT) {
                    ok = compio_insert(op.data.data(), op.size, file) == op.size;
                } else if (op.type == compio::WalRecordType::ERASE) {
                    ok = compio_erase(op.size, file) == op.size;
                }
            }
        }
        if (!ok) break;
    }
    for (const auto &entry : files) {
        if (entry.second) compio_close_file(entry.second);
    }
    return ok;
}

// The valid header slot with the higher sequence id. Returns its index, or -1 when neither
// slot is valid (the reasons are printed unless `quiet`).
static int select_header_slot(FILE *file, header &out, bool quiet) {
    header hA, hB;
    // Without the newest slot the older one is used, which is only right if the newest was torn by
    // a crash. A passing read error must not look like that, so a slot is given up on the second try.
    auto load = [file](header &h, uint64_t addr) {
        if (h.load_and_validate(file, addr, true)) return true;
        clearerr(file);
        h = header();
        return h.load_and_validate(file, addr, true);
    };
    const bool validA = load(hA, 0);
    const bool validB = load(hB, hA.disk_size());

    if (validA && (!validB || hA.sequence_id >= hB.sequence_id)) {
        out = std::move(hA);
        return 0;
    }
    if (validB) {
        out = std::move(hB);
        return 1;
    }
    if (!quiet) {
        hA.load_and_validate(file, 0);
        hB.load_and_validate(file, hA.disk_size());
    }
    return -1;
}

static smart_infile_object<compio::header> load_header_double_buffered(FILE *file, std::mutex *io_mutex, int &out_slot) {
    if (is_file_empty(file)) {
         out_slot = 0;
         return smart_infile_object<header>(file, 0, new compio::header(), io_mutex);
    }

    auto *chosen = new compio::header();
    out_slot = select_header_slot(file, *chosen, false);
    if (out_slot < 0) {
        delete chosen;
        WARNING_PRINT("CRITICAL: Both archive headers are corrupted. Unable to open archive.\n");
        throw std::runtime_error("Both archive headers are corrupted");
    }

    // Return smart object marked as 'loaded_from_disk' (clean)
    return smart_infile_object<compio::header>(file, out_slot == 0 ? 0 : chosen->disk_size(), chosen, io_mutex, true);
}

// A header whose publication failed may be on the disk all the same. The next open would take it,
// so it has to go before anything reuses the space it refers to or relies on the previous one.
static bool remove_failed_header(compio_archive *archive) {
    if (!archive->failed_header) return true;
    std::lock_guard<std::mutex> io_lock(archive->io_mutex);
    clearerr(archive->file);
    const uint64_t slot = archive->current_header_slot == 0 ? readonly(archive->header, compio::header)->disk_size() : 0;
    if (!compio::header::erase_slot(archive->file, slot) || !archive->sync_data()) return false;
    archive->failed_header = false;
    return true;
}

// The free list cannot be read. It only speeds up allocation, so the archive stays usable: the list
// is derived from the index, or else everything new is appended.
static void restore_free_space(compio_archive *archive) {
    WARNING_PRINT("warning: allocator state unreadable; reconstructing the free list\n");
    archive->header->allocator_state_offset = 0;
    archive->header->allocator_state_size = 0;
    if (archive->is_readonly() || archive->allocator->rebuild_from_index()) return;

    // The file may end before the container does: an index node writes only the part it uses.
    std::lock_guard<std::mutex> io_lock(archive->io_mutex);
    if (fseek64(archive->file, 0, SEEK_END) != 0) return;
    const int64_t end = ftell64(archive->file);
    const uint64_t size = readonly(archive->header, compio::header)->file_size;
    if (end > 0 && static_cast<uint64_t>(end) > size) archive->header->file_size = static_cast<uint64_t>(end);
}

// Refuse an archive that uses features this version does not know. Sets errno.
static bool features_usable(const header &h, bool writable) {
    const int err = h.unsupported_features(writable);
    if (err == 0) return true;
    WARNING_PRINT("warning: archive uses features this version does not support "
                  "(compat=%" PRIx64 " ro_compat=%" PRIx64 " incompat=%" PRIx64 ")%s\n",
                  h.compat_flags, h.ro_compat_flags, h.incompat_flags,
                  err == EROFS ? "; it can be opened read-only" : "");
    errno = err;
    return false;
}

bool compio_archive::sync_data() {
    if (is_broken()) return false;
    // A failed write is reported at once and can be retried; only a failed sync loses
    // the report with the pages.
    if (fflush(file) != 0) return false;
    if (!compio::sync_file(file)) {
        broken = true;
        return false;
    }
    return true;
}

bool compio_archive::is_broken() const {
    return broken || half_changed || (wal && wal->failed()) || (index && index->is_damaged());
}

compio_archive::compio_archive(std::unique_ptr<compio::WalManager> wal, FILE *file, uint8_t mode_b, const compio_config *config)
    : current_header_slot(is_file_empty(file) ? 1 : 0),
      file(file),
      config(*config),
      header(is_file_empty(file)
                 ? smart_infile_object<compio::header>(file, 0,
                                                       new compio::header(static_cast<uint32_t>(config->max_files)),
                                                       &io_mutex)
                 : load_header_double_buffered(file, &io_mutex, current_header_slot)),
      index(nullptr),
      block_reader(nullptr),
      allocator(nullptr),
      wal(std::move(wal)),
      mode_b(mode_b) {
    published_allocator_state_offset = readonly(header, compio::header)->allocator_state_offset;
    published_allocator_state_size = readonly(header, compio::header)->allocator_state_size;
    published_file_size = readonly(header, compio::header)->file_size;
    // btree constructor is called in compio_open_archive to break
    // the dependence cycle (archive -> index -> allocator -> archive)
    //
    // so if you use compio_archive constructor directly (without compio_open_archive),
    // you should call archive->index = new btree(archive) after this constructor call
    //
    // index = new btree(this);
}

bool compio_archive::is_readonly() const {
    if (mode_b & mode_bit::plus) return false;
    return mode_b & mode_bit::r;
}

static uint32_t files_table_crc(const compio::header &hdr) {
    const std::vector<uint8_t> table = hdr.ftable.serialize();
    return crc32c(table.data(), table.size());
}

static unsigned compression_threads(const compio_config &config) {
    if (config.compression_threads > 0) return static_cast<unsigned>(config.compression_threads);
    const unsigned hardware = std::thread::hardware_concurrency();
    return hardware == 0 ? 1 : hardware;
}

static bool valid_compression_type(compio_compression_type t) {
    return (t >= COMPIO_COMPRESS_DUMMY && t <= COMPIO_COMPRESS_BROTLI) || t >= COMPIO_COMPRESS_CUSTOM;
}

static bool validate_config(const compio_config *c, bool allow_zeros = false) {
    if (!valid_compression_type(c->compressor.compression_type)) {
        WARNING_PRINT("warning: compression_type=%d is neither built-in nor >= COMPIO_COMPRESS_CUSTOM\n",
                      (int)c->compressor.compression_type);
        return false;
    }
    if (!c->compressor.compress || !c->compressor.decompress || !c->compressor.get_bufsize) {
        WARNING_PRINT("warning: compressor has null function pointers\n");
        return false;
    }
    if (c->block_size <= 0 && !allow_zeros) {
        WARNING_PRINT("warning: block_size=%d <= 0\n", c->block_size);
        return false;
    }
    if (c->block_size__minimum < 0) {
        WARNING_PRINT("warning: block_size__minimum=%d < 0\n", c->block_size__minimum);
        return false;
    }
    if (c->block_size__maximum > 0 && static_cast<uint64_t>(c->block_size__maximum) > storage_block::max_size) {
        WARNING_PRINT("warning: block_size__maximum=%d is more than a block can hold\n", c->block_size__maximum);
        return false;
    }
    if (c->compression_threads < 0) {
        WARNING_PRINT("warning: compression_threads=%d < 0\n", c->compression_threads);
        return false;
    }
    if (!allow_zeros) {
        if (c->block_size__minimum > c->block_size) {
            WARNING_PRINT("warning: block_size__minimum=%d > block_size=%d\n", c->block_size__minimum,
                        c->block_size);
            return false;
        }
        if (c->block_size__maximum / 2 < c->block_size) {
            WARNING_PRINT("warning: block_size__maximum=%d < 2 * block_size=%d\n", c->block_size__maximum,
                        c->block_size);
            return false;
        }
    }
    if (c->compression_goal < COMPIO_GOAL_NONE || c->compression_goal > COMPIO_GOAL_SMALL) {
        WARNING_PRINT("warning: unknown compression_goal=%d\n", static_cast<int>(c->compression_goal));
        return false;
    }
    if (c->byte_shuffle && c->compression_goal == COMPIO_GOAL_NONE) {
        WARNING_PRINT("warning: byte_shuffle needs a compression_goal\n");
        return false;
    }
    if (c->b_tree_degree <= 0 && !allow_zeros) {
        WARNING_PRINT("warning: b_tree_degree=%d <= 0\n", c->b_tree_degree);
        return false;
    }
    if (c->cache_size__blocks < 0) {
        WARNING_PRINT("warning: cache_size__blocks=%d < 0\n", c->cache_size__blocks);
        return false;
    }
    if (c->cache_size__nodes < 4) {
        // with too small cache_size__nodes a bug appears, when nodes get evicted from cache, 
        // but still exist in local variables of some function, and if that function modifies 
        // that node, but some other function will try to read that node from file, it would get it's old version
        WARNING_PRINT("warning: cache_size__nodes=%d < 4\nplease use cache_size__nodes >= 4 ", c->cache_size__nodes);
        return false;
    }
    if (c->max_files <= 0 && !allow_zeros) {
        WARNING_PRINT("warning: max_files=%d <= 0\n", c->max_files);
        return false;
    }
    if (c->max_files > COMPIO_MAX_FILES_LIMIT) {
        WARNING_PRINT("warning: max_files=%d exceeds hard limit %d\n", c->max_files,
                      COMPIO_MAX_FILES_LIMIT);
        return false;
    }
    return true;
}

compio_archive *compio_open_archive(const char *fp, const char *mode, const compio_config *c) {
    compio_config default_config;
    if (!c) {
        compio_build_default_config(&default_config);
        c = &default_config;
    }
    if (!fp || !mode || !validate_config(c, true)) {
        errno = EINVAL;
        return NULL;
    }

    uint8_t mode_b;
    mode_b = parse_mode(mode);
    if (!mode_b) {
        errno = EINVAL;
        return NULL;
    }

    // The library manages file positions itself via fseek+fread/fwrite, so the
    // underlying FILE* must NOT have POSIX O_APPEND semantics (which would force
    // every write to EOF regardless of fseek). That rules out fopen("a"/"a+").
    //
    // Mapping to fopen modes:
    //   'r'      -> "rb"   (read-only)
    //   'r+'     -> "rb+"  (read/write, file must exist)
    //   'w'/'w+' -> "wb+"  (truncate or create, read/write)
    //   'a'/'a+' -> "rb+"  (read/write, no truncate); create-if-missing
    //              fallback to "wb+". Append semantics are enforced at the
    //              logical level by compio_open_file (cursor = file->size).
    const char *archive_open_mode;
    if (mode_b & mode_bit::w) {
        archive_open_mode = "wb+";
    } else if (mode_b & mode_bit::a) {
        archive_open_mode = "rb+";
    } else if (mode_b & mode_bit::plus) {
        archive_open_mode = "rb+";
    } else {
        archive_open_mode = "rb";
    }

    FILE *file = fopen(fp, archive_open_mode);
    bool may_have_created = (mode_b & mode_bit::w) != 0;
    if (file == nullptr && (mode_b & mode_bit::a)) {
        // 'a'/'a+' must create the file if it does not exist.
        file = fopen(fp, "wb+");
        may_have_created = true;
    }
    if (file == nullptr) {
        return NULL;
    }
    // Almost every access seeks first; a buffered stream refills its buffer after
    // each seek to an unaligned address, reading more than the access needs.
    setvbuf(file, nullptr, _IONBF, 0);
    // A new directory entry must reach the disk too, or a power cut can take the
    // whole archive with it. An empty file may come from a process that died before that.
    // A header it had written but not synced looks published, yet a power cut would bring
    // back the previous one: sync it before anything reuses the space it released.
    const bool can_write_file = (mode_b & (mode_bit::w | mode_bit::a | mode_bit::plus)) != 0;
    if (can_write_file && !(may_have_created || is_file_empty(file) ? compio::sync_parent_directory(fp) : compio::sync_file(file))) {
        fclose(file);
        errno = EIO;
        return NULL;
    }

    // Initialize WAL Manager. When journaling is disabled the archive carries no
    // WalManager at all: writers receive a null wal pointer and skip logging.
    std::unique_ptr<compio::WalManager> wal;
    std::vector<uint8_t> wal_meta;
    std::vector<compio::WalOp> wal_ops;
    if (!c || c->enable_wal) {
        wal = std::make_unique<compio::WalManager>(fp);
        if (c) {
            wal->set_sync_mode(c->wal_sync_mode);
        }

        // Check for recovery (only if we are not creating a new file from scratch with "w")
        if (!(mode_b & mode_bit::w)) {
            if (wal->has_pending_recovery()) {
                // Recovery needs read-write access to the archive file. 'r' alone is
                // read-only; everything else (r+, a, a+, w, w+) can write.
                bool can_write = !((mode_b & mode_bit::r) && !(mode_b & mode_bit::plus));

                if (!can_write) {
                     WARNING_PRINT("error: WAL file exists but opening in read-only mode. Cannot recover pending transactions.\n");
                     fclose(file);
                     errno = EROFS; // Read-only file system (or similar)
                     return NULL;
                } else {
                    // Replaying the journal writes into the archive: do not do that to one
                    // whose format this version does not fully know.
                    header current;
                    uint64_t epoch = compio::WalManager::genesis_epoch;
                    if (!is_file_empty(file)) {
                        // Without a readable header there is nothing the journal can be matched
                        // to, and it may hold the only copy of recent writes: leave it alone.
                        if (select_header_slot(file, current, true) < 0) {
                            WARNING_PRINT("CRITICAL: Both archive headers are corrupted. Unable to open archive.\n");
                            fclose(file);
                            errno = EINVAL;
                            return NULL;
                        }
                        if (!features_usable(current, true)) {
                            fclose(file);
                            return NULL;
                        }
                        epoch = current.sequence_id;
                    }
                    if (!wal->recover(file, epoch, &wal_meta, &wal_ops)) {
                        WARNING_PRINT("warning: WAL recovery failed\n");
                        // Continue anyway? Or fail?
                        // Fail seems safer.
                        fclose(file);
                        errno = EIO;
                        return NULL;
                    }
                }
            }
        } else {
            // "w" mode: truncate file. We should also clear any existing WAL.
            if (!wal->clear()) {
                WARNING_PRINT("warning: failed to clear existing WAL file in 'w' mode\n");
                fclose(file);
                errno = EIO;
                return NULL;
            }
        }

        // Open WAL for writing if we are in write mode
        // We can write if w, a, or + is set.
        bool can_write_archive = (mode_b & mode_bit::w) || (mode_b & mode_bit::a) || (mode_b & mode_bit::plus);
        if (can_write_archive) {
            if (!wal->open()) {
                 WARNING_PRINT("warning: failed to open WAL file\n");
                 // Fail?
                 fclose(file);
                 errno = EIO;
                 return NULL;
            }
        }
    }

    compio_config local_config = *c;
    bool is_new_file = is_file_empty(file);
    bool publish_at_creation = false;
    if (is_new_file) {
        if (local_config.max_files == 0) {
            local_config.max_files = COMPIO_MAX_FILES;
        }
    }

    compio_archive *archive = nullptr;
    try {
        archive = new compio_archive(std::move(wal), file, mode_b, &local_config);
    } catch (const std::exception& e) {
        WARNING_PRINT("warning: failed to initialize compio_archive: %s\n", e.what());
        fclose(file);
        errno = EINVAL;
        return NULL;
    }

    if (!archive) {
        WARNING_PRINT("warning: failed to allocate memory for compio_archive\n");
        goto no_archive;
    }

    archive->publish_header = [archive]() {
        if (!archive->sync_data()) return false;
        return flush_header_double_buffered(archive);
    };
    archive->checkpoint = [archive]() { return flush_impl(archive); };

    // is_new_file already computed above

    if (is_new_file) {
        // For new files, we must have valid configuration (no zeros allowed)
        if (!validate_config(&local_config, false)) {
            errno = EINVAL;
            WARNING_PRINT("warning: cannot create new archive with zero parameters (auto-detect requires existing file)\n");
            goto no_allocator;
        }
    }

    if (!is_new_file && !features_usable(*readonly(archive->header, header), !archive->is_readonly())) {
        goto no_allocator;
    }

    if (!is_new_file) {
        // Validate that file is large enough to contain a complete header
        fseek64(file, 0, SEEK_END);
        int64_t actual_size = ftell64(file);
        if (actual_size < static_cast<int64_t>(sizeof(compio::header))) {
            WARNING_PRINT("warning: archive file truncated (size=%lld, need>=%" PRIu64 ")\n",
                          (long long)actual_size, (uint64_t)sizeof(compio::header));
            errno = EINVAL;
            goto no_allocator;
        }
    }
    if (is_new_file) {
        archive->header->compression_type = local_config.compressor.compression_type;
        archive->header->block_size = local_config.block_size;
        archive->header->b_tree_degree = local_config.b_tree_degree;
    } else {
        // "Smart Open" logic:
        // If config specifies 0 for a parameter, we use the value from the file.
        // Otherwise, we enforce the config value (validation).

        const auto& hdr = *readonly(archive->header, header);
        
        // 1. Compression Type
        // The compressor cannot be adopted from the file: only the caller has its code.
        // Each block records its codec, so the caller may name a new one for new blocks.
        const bool compressor_changed = hdr.compression_type != static_cast<uint32_t>(c->compressor.compression_type);
        if (compressor_changed && c->allow_compressor_change) {
            if (!archive->is_readonly()) {
                archive->header->compression_type = static_cast<uint32_t>(c->compressor.compression_type);
            }
        } else if (compressor_changed) {
            errno = EINVAL;
            WARNING_PRINT("warning: compression type mismatch while opening archive (file=%u, config=%d)\n",
                          hdr.compression_type, (int)c->compressor.compression_type);
            goto no_allocator;
        }

        // 2. Block Size
        if (c->block_size == 0) {
             // Auto-detect
             // We cast away constness because compio_archive stores a local copy of config,
             // and we need to update that copy to reflect the file's reality.
             const_cast<compio_config&>(archive->config).block_size = hdr.block_size;
        } else if (hdr.block_size != static_cast<uint32_t>(c->block_size)) {
            errno = EINVAL;
            WARNING_PRINT("warning: block_size mismatch while opening archive (file=%u, config=%d)\n",
                          hdr.block_size, c->block_size);
            goto no_allocator;
        }

        // 3. B-Tree Degree
        if (c->b_tree_degree == 0) {
             // Auto-detect: adopt the degree from the file and update both the archive
             // config and the local config pointer used later in this function.
             const_cast<compio_config&>(archive->config).b_tree_degree = hdr.b_tree_degree;
             const_cast<compio_config*>(c)->b_tree_degree = static_cast<int>(hdr.b_tree_degree);
        } else if (hdr.b_tree_degree != static_cast<uint32_t>(c->b_tree_degree)) {
            errno = EINVAL;
            WARNING_PRINT("warning: b_tree_degree mismatch while opening archive (file=%u, config=%d)\n",
                          hdr.b_tree_degree, c->b_tree_degree);
            goto no_allocator;
        }
    }

    archive->stored_table_crc = files_table_crc(*readonly(archive->header, header));
    if (archive->wal && !is_new_file) archive->wal->set_epoch(archive->header->sequence_id);

    // A replayed journal carries the state its last committed operation left: adopt it
    // before the index reads its root.
    if (!wal_meta.empty() && !apply_wal_meta(archive->header, wal_meta)) {
        WARNING_PRINT("warning: WAL state record is malformed\n");
        errno = EIO;
        archive->header.unmodify();
        goto no_allocator;
    }

    // initialize allocator before btree, because btree uses allocator for creating root node
    archive->allocator = new compio::block_allocator(archive, archive->wal.get());
    if (!archive->allocator) {
        WARNING_PRINT("warning: failed to allocate memory for allocator\n");
        goto no_allocator;
    }

    // is_readonly=true only for pure 'r' (no '+', 'w', or 'a' bits).
    // 'r+' sets both r and plus bits → it must be read-write so btree nodes are persisted.
    {
        bool btree_readonly = (mode_b & mode_bit::r) &&
                              !(mode_b & mode_bit::plus) &&
                              !(mode_b & mode_bit::w) &&
                              !(mode_b & mode_bit::a);
    archive->index = new btree(c->b_tree_degree, btree_readonly, archive->header,
                               archive->allocator, file, c->cache_size__nodes, &archive->io_mutex);
    }
    if (!archive->index) {
        WARNING_PRINT("warning: failed to allocate memory for btree\n");
        goto no_index;
    }

    if (!archive->compressors.activate(archive->config.compressor)) goto no_block_reader;
    archive->compression_goal = archive->config.compression_goal;
    archive->block_reader = new compio::storage_block_reader(
        file, archive->allocator, archive->index,
        &archive->compressors, archive->config.cache_size__blocks, &archive->io_mutex,
        archive->config.checksum_type, archive->compression_goal, compression_threads(archive->config),
        archive->config.byte_shuffle);
    if (!archive->block_reader) {
        WARNING_PRINT("warning: failed to allocate memory for storage_block_reader\n");
        goto no_block_reader;
    }
    archive->block_reader->set_deduplicate(archive->config.deduplicate);
    if (!archive->allocator->count_references()) {
        WARNING_PRINT("warning: failed to count the references to shared blocks\n");
        archive->header.unmodify();
        goto no_recovery;
    }

    if (!wal_meta.empty()) {
        // The saved allocator state describes the last published header, not the
        // replayed one, so the free list is derived from the index instead.
        archive->header->allocator_state_offset = 0;
        archive->header->allocator_state_size = 0;
        if (!archive->allocator->rebuild_from_index() || !flush_impl(archive)) {
            WARNING_PRINT("warning: failed to publish the state recovered from the WAL\n");
            if (errno == 0) errno = EIO;
            archive->header.unmodify();
            goto no_recovery;
        }
    } else if (!is_new_file && !archive->allocator->load_state(archive)) {
        restore_free_space(archive);
    }

    if (!wal_ops.empty()) {
        archive->replaying = true;
        const bool replayed = replay_wal_ops(archive, wal_ops);
        archive->replaying = false;
        if (!replayed || !flush_impl(archive)) {
            WARNING_PRINT("warning: failed to replay the operations of the WAL\n");
            if (errno == 0) errno = EIO;
            archive->index->discard_cache();
            archive->header.unmodify();
            goto no_recovery;
        }
    }

    // A new archive has no header on disk yet, so a kill before its first flush leaves
    // nothing to open. ALWAYS promises every committed operation: publish the empty header
    // now, so the journal of every later operation has one to extend. The other modes keep
    // the cheaper creation and gain the header with the first flush or close.
    publish_at_creation =
        is_new_file && !archive->is_readonly() && archive->wal && local_config.wal_sync_mode == COMPIO_WAL_SYNC_ALWAYS;
    if (publish_at_creation && !flush_impl(archive)) {
        WARNING_PRINT("warning: failed to publish the header of a new archive\n");
        if (errno == 0) errno = EIO;
        archive->header.unmodify();
        goto no_recovery;
    }
    if (publish_at_creation) {
        // The published header is a copy; the table's reserve is the caller's sizing hint.
        archive->header->ftable.files.reserve(static_cast<size_t>(local_config.max_files));
    }

    return archive;

no_recovery:
    delete archive->block_reader;
    archive->block_reader = nullptr;
no_block_reader:
    delete archive->index;
no_index:
    delete archive->allocator;
no_allocator:
    // A refused open must not rewrite the live header slot when the object is destroyed.
    archive->header.unmodify();
    delete archive;
no_archive:
    fclose(file);
    return NULL;
}

int compio_get_features(compio_archive *archive, uint64_t *compat, uint64_t *ro_compat, uint64_t *incompat) {
    if (!archive) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    std::shared_lock<std::shared_mutex> lock(archive->mutex);
    const auto &h = *readonly(archive->header, header);
    if (compat) *compat = h.compat_flags;
    if (ro_compat) *ro_compat = h.ro_compat_flags;
    if (incompat) *incompat = h.incompat_flags;
    return COMPIO_SUCCESS;
}

// A lost operation cannot be journaled later, so nothing may change until a flush
// has published the archive and emptied the journal.
static bool journal_has_gap(const compio_archive *archive) {
    return archive->wal && archive->wal->has_gap();
}

static bool accepts_changes(compio_archive *archive) {
    return !archive->is_broken() && !journal_has_gap(archive) && remove_failed_header(archive);
}

// Records a finished change. The bytes of a write or an insert are in data.
static bool journal_op(compio_archive *archive, compio::WalRecordType type, const std::string &name,
                       uint64_t pos, uint64_t size, const void *data) {
    if (archive->index && archive->index->is_damaged()) return false;
    if (!archive->wal || archive->replaying || archive->is_readonly()) return true;
    return archive->wal->log_op(type, name, pos, size, data);
}

compio_file *compio_open_file(const char *name, compio_archive *archive) {
    if (!archive) {
        return NULL;
    }
    if (!name) {
        errno = EINVAL;
        return NULL;
    }
    change_lock lock(archive);
    const size_t name_len = strlen(name);
    if (name_len == 0) {
        errno = EINVAL;
        return NULL;
    }
    if (name_len >= COMPIO_FNAME_MAX_SIZE) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    auto file_table_item = readonly(archive->header, header)->ftable.find(name);
    if (file_table_item == nullptr) {
        if (!archive->is_readonly()) {
            if (journal_has_gap(archive)) {
                errno = EIO;
                return NULL;
            }
            file_table_item = archive->header->ftable.add(name);
            if (file_table_item == NULL) {
                errno = ENFILE;
                return NULL;
            }
            // Committed with the first operation that follows.
            if (!journal_op(archive, compio::WalRecordType::CREATE, name, 0, 0, nullptr)) {
                archive->header->ftable.remove(name);
                errno = EIO;
                return NULL;
            }
            archive->table_dirty.insert(name);
        } else {
            errno = EROFS;
            return NULL;
        }
    }

    auto file = new compio_file();

    file->size = file_table_item->size;

    if (archive->mode_b & mode_bit::a)
        file->cursor = file->size;
    else
        file->cursor = 0;

    file->archive = archive;
    file->name = name;

    file->hash = file_table_item->file_id;

    // Initialize auto-batching state
    file->auto_batch_count = 0;
    file->last_operation_end = UINT64_MAX; // Invalid end to start
    file->is_auto_batching = false;

    // Initialize range cache state
    file->cached_range.clear();
    file->cached_range_min = 0;
    file->cached_range_max = 0;

    archive->open_files.insert(file);

    return file;
}

// RAII guard for WAL transactions when not in batch mode
struct WalTransactionGuard {
    compio::WalManager* wal;
    bool active;

    explicit WalTransactionGuard(compio::WalManager* w)
        : wal(w), active(false) {
        if (wal && wal->get_batch_depth() == 0) {
            wal->begin_transaction();
            active = true;
        }
    }

    bool commit() {
        if (!active || !wal) return true;
        const bool result = wal->commit_transaction();
        active = false;
        return result;
    }

    void dismiss() noexcept {
        active = false;
    }

    ~WalTransactionGuard() {
        if (active && wal) {
            wal->rollback_transaction();
        }
    }
};

int compio_remove_file(compio_archive *archive, const char *name) {
    if (!archive) {
        return -1;
    }
    if (!name) {
        errno = EINVAL;
        return -1;
    }
    change_lock lock(archive);
    if (!accepts_changes(archive)) {
        errno = EIO;
        return -1;
    }
    size_t name_len = strlen(name);
    if (name_len >= COMPIO_FNAME_MAX_SIZE) {
        errno = ENAMETOOLONG;
        return -2;
    }

    // Find file in file table
    auto file_table_item = readonly(archive->header, compio::header)->ftable.find(name);
    if (file_table_item == nullptr) {
        errno = ENOENT;
        return -1;
    }

    // Get all blocks belonging to this file
    const uint64_t file_size = file_table_item->size;
    const uint64_t hash = file_table_item->file_id;

    const bool can_write = archive->mode_b & (mode_bit::w | mode_bit::a | mode_bit::plus);
    WalTransactionGuard wal_tx_guard((archive->wal && can_write && !archive->replaying) ? archive->wal.get() : nullptr);

    if (file_size > 0) {
        tree_key key_min = {hash, 0};
        tree_key key_max = {hash, UINT64_MAX}; // Get all blocks for this file
        auto all_blocks_opt = archive->index->get_range(key_min, key_max);
        if (!all_blocks_opt) {
            errno = EIO;
            return -1;
        }
        const auto& all_blocks = *all_blocks_opt;

        // Suspend maintenance to avoid re-entry during block removal.
        struct MaintenanceGuard {
            block_allocator* alloc;
            MaintenanceGuard(block_allocator* a) : alloc(a) { if(alloc) alloc->suspend_maintenance(); }
            ~MaintenanceGuard() { if(alloc) alloc->resume_maintenance(); }
        } maintenance_guard(archive->allocator);

        const int64_t saved_pos = ftell64(archive->file);
        const uint64_t seekable_end = std::min(readonly(archive->header, header)->file_size,
                                               static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
        struct removal_block {
            std::shared_ptr<block> cached;
            uint64_t disk_size = 0;
        };
        std::vector<removal_block> blocks(all_blocks.size());

        // A later unreadable block must not leave earlier blocks deleted.
        for (size_t i = 0; i < all_blocks.size(); ++i) {
            const auto &[key, val] = all_blocks[i];
            bool valid = true;
            if (archive->block_reader && archive->block_reader->cache_contains(key)) {
                blocks[i].cached = archive->block_reader->read_block(val.addr, key);
                valid = static_cast<bool>(blocks[i].cached);
            } else if (val.addr != 0) {
                // Freeing the block needs only its size: the header has it.
                valid = archive->allocator->block_footprint(val.addr, seekable_end, blocks[i].disk_size);
            }
            if (!valid) {
                WARNING_PRINT("warning: failed to read block at %" PRIu64 " during removal\n", val.addr);
                if (saved_pos >= 0) fseek64(archive->file, saved_pos, SEEK_SET);
                errno = EIO;
                return -1;
            }
        }

        for (size_t i = 0; i < all_blocks.size(); ++i) {
            const auto &[key, val] = all_blocks[i];
            if (blocks[i].cached) {
                archive->block_reader->remove_block(blocks[i].cached);
            } else {
                archive->index->remove(key);
                if (blocks[i].disk_size != 0) {
                    archive->allocator->deallocate(val.addr, blocks[i].disk_size, false);
                }
            }
        }

        // Restore file position
        if (saved_pos >= 0) {
            fseek64(archive->file, saved_pos, SEEK_SET);
        }
    }
    
    // Remove file from file table
    archive->table_dirty.insert(name);
    const int removed = archive->header->ftable.remove(name);
    if (!journal_op(archive, compio::WalRecordType::REMOVE, name, 0, 0, nullptr) || !wal_tx_guard.commit()) {
        errno = EIO;
        return -1;
    }
    return removed;
}

int compio_get_fragmentation_stats(compio_archive *archive, compio_fragmentation_stats *stats) {
    if (!archive || !stats) {
        return COMPIO_ERROR;
    }
    std::shared_lock<std::shared_mutex> lock(archive->mutex);

    if (!archive->allocator) {
        return COMPIO_ERROR;
    }

    // Get stats from allocator
    auto internal_stats = archive->allocator->get_fragmentation_stats();

    // Copy to C structure
    stats->num_free_regions = internal_stats.num_free_regions;
    stats->total_free_bytes = internal_stats.total_free_bytes;
    stats->largest_free_region = internal_stats.largest_free_region;
    stats->smallest_free_region = internal_stats.smallest_free_region;
    stats->avg_free_region_size = internal_stats.avg_free_region_size;
    stats->fragmentation_percent = internal_stats.fragmentation_percent;

    return COMPIO_SUCCESS;
}

// Auto-batching helper functions

// Forward declarations
static void end_auto_batch_if_active(compio_file *file);
static bool flush_header_double_buffered(compio_archive *archive);
static bool flush_archive_impl(compio_archive *archive, bool skip_unchanged = false);
static void begin_batch_impl(compio_archive *archive);

// A compaction leaves the physical file longer than the container. The tail is
// cut only once a header describing the compacted layout is durable: until then
// the previous header may still reference data in it.
static void truncate_after_header_publish(compio_archive *archive) {
    if (!archive->truncate_after_publish) return;
    if (!archive->sync_data()) return;

    const uint64_t container_end = readonly(archive->header, header)->file_size;
#ifdef _WIN32
    const bool ok = _chsize_s(_fileno(archive->file), static_cast<__int64>(container_end)) == 0;
#else
    const bool ok = ftruncate(fileno(archive->file), static_cast<off_t>(container_end)) == 0;
#endif
    if (!ok) {
        WARNING_PRINT("warning: failed to truncate archive after compaction\n");
    }
    archive->truncate_after_publish = false;
}

/**
 * Check if current operation is sequential and should be auto-batched
 */
static bool should_auto_batch(compio_file *file, uint64_t current_offset) {
    if (!file || file->archive->config.auto_batch_size <= 0 || file->archive->replaying) {
        return false;
    }
    
    // If this is the first operation, it's sequential
    if (file->last_operation_end == UINT64_MAX) {
        return true;
    }
    
    // Treat operations as sequential as long as we do not seek past the last end.
    // This allows non-growing operations (e.g., erase) at the same offset to batch.
    return current_offset <= file->last_operation_end;
}

/**
 * Start auto-batching if conditions are met
 */
static void start_auto_batch_if_needed(compio_file *file, uint64_t current_offset, uint64_t size) {
    if (!should_auto_batch(file, current_offset)) {
        // Break existing auto-batch if pattern breaks
        end_auto_batch_if_active(file);
        file->auto_batch_count = 1; // Reset counter for new sequence
        file->last_operation_end = current_offset + size;
        return;
    }
    
    file->auto_batch_count++;
    file->last_operation_end = current_offset + size;
    
    // An explicit batch already groups these operations; nesting inside it would
    // leave that batch's publication to a commit that does not publish.
    const bool explicit_batch = !file->is_auto_batching && file->archive->wal &&
                                file->archive->wal->get_batch_depth() > 0;

    // Start auto-batch when we reach the threshold
    if (!file->is_auto_batching && !explicit_batch && file->auto_batch_count >= 3) {
        begin_batch_impl(file->archive); // Archive lock already held
        file->is_auto_batching = true;
        file->auto_batch_count = 1; // Reset counter to count batched operations
        file->archive->auto_batching_files.push_back(file);
    }
}

// An automatic batch only groups WAL commits. Publishing the header here would
// cost a full flush and two fsyncs every auto_batch_size operations.
static bool end_auto_batch(compio_file *file) {
    compio::WalManager *wal = file->archive->wal.get();
    const bool committed = !wal || wal->end_batch();
    file->is_auto_batching = false;
    file->auto_batch_count = 0;
    auto &batching = file->archive->auto_batching_files;
    batching.erase(std::remove(batching.begin(), batching.end(), file), batching.end());
    return committed;
}

static bool end_auto_batches(compio_archive *archive) {
    bool committed = true;
    while (!archive->auto_batching_files.empty()) {
        if (!end_auto_batch(archive->auto_batching_files.back())) committed = false;
    }
    return committed;
}

/**
 * End auto-batch if active and threshold reached
 */
static void end_auto_batch_if_needed(compio_file *file) {
    if (file->is_auto_batching &&
        file->auto_batch_count >= file->archive->config.auto_batch_size) {
        end_auto_batch(file);
    }
}

/**
 * Force end auto-batch if currently active
 */
static void end_auto_batch_if_active(compio_file *file) {
    if (file->is_auto_batching) {
        end_auto_batch(file);
    }
}

/**
 * Invalidate range cache (called on write/insert/erase operations)
 */
static void invalidate_range_cache(compio_file *file) {
    file->cached_range.clear();
    file->cached_range_min = 0;
    file->cached_range_max = 0;
}

static void drop_file_caches(compio_archive *archive) {
    for (compio_file *file : archive->open_files) {
        file->cached_leaf = {};
        invalidate_range_cache(file);
    }
}

// A batch or a transaction is open: the header is published at its end.
static bool publication_deferred(const compio_archive *archive) {
    return archive->in_transaction || archive->replaying || (archive->wal && archive->wal->get_batch_depth() > 0);
}

// Before work that needs a publication. Batches opened for sequential writes end here; one
// that the caller opened, or a transaction, is in the way.
static bool close_batches(compio_archive *archive) {
    if (!end_auto_batches(archive)) {
        if (errno == 0) errno = EIO;
        return false;
    }
    if (publication_deferred(archive)) {
        WARNING_PRINT("warning: a batch or a transaction is open\n");
        errno = EBUSY;
        return false;
    }
    return true;
}

// Space freed since the last publication stays reserved until the next one,
// and overwrites reuse it in the interval after that. Only space that stayed
// unused over a whole interval counts: compacting freshly freed space would
// move data that the next writes displace again.
static bool publish(compio_archive *archive) {
    bool compact = false;
    if (!flush_impl(archive, &compact)) return false;
    if ((!compact && !archive->allocator->compaction_unfinished()) || archive->is_readonly() || !archive->index || !archive->file ||
        publication_deferred(archive)) {
        if (!publication_deferred(archive)) archive->published_changes = archive->changes;
        return true;
    }
    drop_file_caches(archive);
    if (!archive->allocator->force_defragmentation(archive->config.defrag_step_bytes) || !flush_impl(archive)) return false;
    archive->published_changes = archive->changes;
    return true;
}

// The last publication holds every change: no exclusive section ran since,
// nothing it started is still open, and no freed space waits for a publication
// to be released or compacted.
static bool unchanged_since_publication(compio_archive *archive) {
    return archive->changes == archive->published_changes && !archive->is_broken() && !publication_deferred(archive) &&
           archive->auto_batching_files.empty() &&
           (!archive->allocator || archive->allocator->settled()) &&
           (!archive->block_reader || (!archive->block_reader->has_dirty_blocks() && !archive->block_reader->has_write_error()));
}

// Below this much, old copies are not worth a publication.
constexpr uint64_t min_reserved_checkpoint = 1 << 20;

static bool reserved_space_over_threshold(compio_archive *archive) {
    const uint64_t threshold = archive->config.reserved_space_threshold;
    if (threshold == 0 || !archive->allocator) return false;
    const uint64_t reserved = archive->allocator->reserved_bytes();
    if (reserved < min_reserved_checkpoint) return false;
    std::lock_guard<std::mutex> lock(archive->header_mutex);
    return reserved > readonly(archive->header, compio::header)->file_size / 100 * threshold;
}

// The journal can only be truncated by a checkpoint over a published header, and
// the space of replaced blocks is only released by one, so a full journal or too
// much reserved space triggers a flush. Inside a batch the flush waits for its end.
// A pending write error is left for the caller's next flush to report.
static void checkpoint_if_due(compio_archive *archive) {
    compio::WalManager *wal = archive->wal.get();
    const uint64_t wal_limit = archive->config.wal_max_size_bytes;
    if (publication_deferred(archive)) return;
    if (!(wal && wal_limit != 0 && wal->get_size() >= wal_limit) && !reserved_space_over_threshold(archive)) return;
    if (archive->block_reader->has_write_error() || archive->index->has_write_error()) return;
    publish(archive);
}

/**
 * Check if a range is covered by the cached range
 */
static bool is_range_cached(compio_file *file, uint64_t offset_min, uint64_t offset_max) {
    return !file->cached_range.empty() && 
           offset_min >= file->cached_range_min && 
           offset_max <= file->cached_range_max;
}

/**
 * Get blocks from cache for the given range
 */
static std::vector<std::pair<compio::tree_key, compio::tree_val>> get_cached_range_blocks(
    compio_file *file, uint64_t offset_min, uint64_t offset_max) {
    
    std::vector<std::pair<compio::tree_key, compio::tree_val>> result;
    
    for (const auto& kv : file->cached_range) {
        const auto& key = kv.first;
        const auto& val = kv.second;
        
        // Skip blocks from other files
        if (key.hash != file->hash) continue;
        
        // Check if block overlaps with requested range
        uint64_t block_start = key.pos;
        uint64_t block_end = key.pos + val.size;
        
        if (block_start < offset_max && block_end > offset_min) {
            result.push_back(kv);
        }
    }
    
    return result;
}

/**
 * Cache range results and update cache bounds
 */
static void cache_range_results(compio_file *file, 
                               const std::vector<std::pair<compio::tree_key, compio::tree_val>>& range_results,
                               uint64_t /*offset_min*/, uint64_t /*offset_max*/) {
    
    file->cached_range = range_results;

    if (range_results.empty()) {
        file->cached_range_min = 0;
        file->cached_range_max = 0;
        return;
    }

    uint64_t min_pos = range_results.front().first.pos;
    uint64_t max_pos = range_results.front().first.pos + range_results.front().second.size;

    for (const auto &kv : range_results) {
        const auto &key = kv.first;
        const auto &val = kv.second;

        uint64_t block_start = key.pos;
        uint64_t block_end = key.pos + val.size;

        if (block_start < min_pos) {
            min_pos = block_start;
        }
        if (block_end > max_pos) {
            max_pos = block_end;
        }
    }

    file->cached_range_min = min_pos;
    file->cached_range_max = max_pos;
}

// Caller must hold archive->mutex so a batch cannot start during publication.
static void begin_batch_impl(compio_archive *archive) {
    if (archive->wal) archive->wal->begin_batch();
}

int compio_begin_batch(compio_archive *archive) {
    if (archive == nullptr) {
        WARNING_PRINT("warning: passed nullptr into compio_begin_batch\n");
        errno = EINVAL;
        return COMPIO_ERROR;
    }

    if (archive->is_readonly()) {
        WARNING_PRINT("warning: compio_begin_batch called on read-only archive\n");
        errno = EACCES;
        return COMPIO_ERROR;
    }

    change_lock lock(archive);
    // An explicit batch must be outermost, so that its end publishes the header.
    if (!end_auto_batches(archive)) {
        if (errno == 0) errno = EIO;
        return COMPIO_ERROR;
    }
    begin_batch_impl(archive);
    return COMPIO_SUCCESS;
}

// Commit a batch and, once the outermost batch closes, publish the header over
// the now-durable data. Caller must hold archive->mutex. Header publication is
// safe here because flush_header_double_buffered re-syncs the btree's header copy.
static bool end_batch_impl(compio_archive *archive) {
    if (archive->wal) {
        // flush_impl checkpoints only after all writes and header publication succeed.
        if (!archive->wal->end_batch()) {
            if (errno == 0) {
                errno = EIO;
            }
            return false;
        }
        if (archive->wal->get_batch_depth() > 0) {
            return true;
        }
    }

    // Publish an up-to-date allocator snapshot together with the batch's data.
    return publish(archive);
}

int compio_end_batch(compio_archive *archive) {
    if (archive == nullptr) {
        WARNING_PRINT("warning: passed nullptr into compio_end_batch\n");
        errno = EINVAL;
        return COMPIO_ERROR;
    }

    if (archive->is_readonly()) {
        WARNING_PRINT("warning: compio_end_batch called on read-only archive\n");
        errno = EACCES;
        return COMPIO_ERROR;
    }

    change_lock lock(archive);
    // The outermost level of a transaction is closed by its commit or abort.
    if (archive->in_transaction && archive->wal && archive->wal->get_batch_depth() <= 1) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    return end_batch_impl(archive) ? COMPIO_SUCCESS : COMPIO_ERROR;
}

// Rebuild the in-memory state from the published header, as an open does, and
// forget every change made since. Caller must hold archive->mutex.
static bool reload_published_state(compio_archive *archive) {
    if (!remove_failed_header(archive)) return false;
    int slot = 0;
    compio::header published;
    try {
        const auto loaded = load_header_double_buffered(archive->file, &archive->io_mutex, slot);
        published = *readonly(loaded, header);
        // Falling back to the older slot would go further back than the start of the transaction.
        if (slot != archive->current_header_slot || published.sequence_id != readonly(archive->header, header)->sequence_id) {
            errno = EIO;
            return false;
        }
    } catch (const std::exception &) {
        errno = EIO;
        return false;
    }

    for (compio_file *file : archive->auto_batching_files) {
        file->is_auto_batching = false;
        file->auto_batch_count = 0;
    }
    archive->auto_batching_files.clear();
    drop_file_caches(archive);

    // Blocks are written only by an explicit write-back, so dropping the reader
    // discards their changes; modified nodes would be written when released.
    delete archive->block_reader;
    archive->block_reader = nullptr;
    archive->index->discard_cache();
    delete archive->index;
    archive->index = nullptr;
    delete archive->allocator;
    archive->allocator = nullptr;

    *archive->header = std::move(published);
    archive->header.unmodify();
    archive->current_header_slot = slot;
    archive->stored_table_crc = files_table_crc(*readonly(archive->header, header));
    archive->table_dirty.clear();
    archive->half_changed = false;
    // Space the abandoned changes appended past the container end is cut off.
    archive->truncate_after_publish = true;

    archive->allocator = new compio::block_allocator(archive, archive->wal.get());
    const bool state_loaded = archive->allocator->load_state(archive);
    archive->index = new compio::btree(archive->config.b_tree_degree, false, archive->header, archive->allocator,
                                       archive->file, archive->config.cache_size__nodes, &archive->io_mutex);
    if (!state_loaded) restore_free_space(archive);
    const compio_compressor *active =
        archive->compressors.find(static_cast<compio_compression_type>(readonly(archive->header, header)->compression_type));
    if (active) archive->compressors.activate(*active);
    archive->compression_goal = archive->goal_before_transaction;
    archive->block_reader = new compio::storage_block_reader(
        archive->file, archive->allocator, archive->index, &archive->compressors, archive->config.cache_size__blocks,
        &archive->io_mutex, archive->config.checksum_type, archive->compression_goal,
        compression_threads(archive->config), archive->config.byte_shuffle);
    archive->block_reader->set_deduplicate(archive->config.deduplicate);
    if (!archive->allocator->count_references()) return false;

    const auto &table = readonly(archive->header, header)->ftable;
    for (compio_file *file : archive->open_files) {
        const auto *entry = table.find(file->name.c_str());
        file->size = entry ? entry->size : 0;
        if (entry) file->hash = entry->file_id;
        file->cursor = std::min(file->cursor, file->size.load());
        file->last_operation_end = 0;
    }

    // What the journal holds belongs to the abandoned changes.
    return !archive->wal || archive->wal->discard_batch();
}

static int check_transaction_archive(compio_archive *archive) {
    if (archive == nullptr) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    if (archive->is_readonly()) {
        errno = EACCES;
        return COMPIO_ERROR;
    }
    return COMPIO_SUCCESS;
}

int compio_begin_transaction(compio_archive *archive) {
    if (check_transaction_archive(archive) != COMPIO_SUCCESS) return COMPIO_ERROR;
    change_lock lock(archive);
    if (!close_batches(archive)) return COMPIO_ERROR;
    // An abort returns to the published state, so everything before the
    // transaction is published first.
    if (!publish(archive)) {
        if (errno == 0) errno = EIO;
        return COMPIO_ERROR;
    }
    begin_batch_impl(archive);
    archive->in_transaction = true;
    archive->goal_before_transaction = archive->compression_goal;
    return COMPIO_SUCCESS;
}

int compio_commit_transaction(compio_archive *archive) {
    if (check_transaction_archive(archive) != COMPIO_SUCCESS) return COMPIO_ERROR;
    change_lock lock(archive);
    if (!archive->in_transaction) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    // A batch opened inside the transaction must be closed first.
    if (archive->wal && archive->wal->get_batch_depth() != 1) {
        errno = EBUSY;
        return COMPIO_ERROR;
    }
    if (!end_auto_batches(archive)) {
        if (errno == 0) errno = EIO;
        return COMPIO_ERROR;
    }
    archive->in_transaction = false;
    return end_batch_impl(archive) ? COMPIO_SUCCESS : COMPIO_ERROR;
}

int compio_abort_transaction(compio_archive *archive) {
    if (check_transaction_archive(archive) != COMPIO_SUCCESS) return COMPIO_ERROR;
    change_lock lock(archive);
    if (!archive->in_transaction) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    const bool reloaded = reload_published_state(archive);
    archive->in_transaction = false;
    if (!reloaded) {
        archive->half_changed = true;
        if (errno == 0) errno = EIO;
        return COMPIO_ERROR;
    }
    return COMPIO_SUCCESS;
}

int compio_defragment(compio_archive *archive) {
    if (!archive) {
        WARNING_PRINT("warning: passed nullptr into compio_defragment\n");
        return COMPIO_ERROR;
    }
    change_lock lock(archive);

    if (archive->is_readonly()) {
        WARNING_PRINT("warning: compio_defragment called on read-only archive\n");
        return COMPIO_ERROR;
    }

    if (!archive->allocator || !archive->index || !archive->file) {
        return COMPIO_ERROR;
    }

    if (!close_batches(archive)) return COMPIO_ERROR;

    // Write out pending changes first, so that the compaction works on the
    // final layout and the files table is not rewritten behind it afterwards.
    if (!flush_impl(archive)) return COMPIO_ERROR;
    drop_file_caches(archive);
    if (!archive->allocator->force_defragmentation()) return COMPIO_ERROR;
    // Publish the compacted layout right away: the file is only cut down to
    // its new size once a header describing that layout is durable.
    return flush_impl(archive) ? COMPIO_SUCCESS : COMPIO_ERROR;
}

static bool compressor_is_valid(const compio_compressor *c) {
    return c && valid_compression_type(c->compression_type) && compio::compressor_set::is_usable(*c);
}

int compio_set_compressor(compio_archive *archive, const compio_compressor *compressor) {
    if (!archive || !compressor_is_valid(compressor)) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    change_lock lock(archive);
    if (archive->is_readonly()) {
        errno = EROFS;
        return COMPIO_ERROR;
    }
    if (!archive->compressors.activate(*compressor)) return COMPIO_ERROR;
    archive->compression_goal = COMPIO_GOAL_NONE;
    if (archive->block_reader) archive->block_reader->set_goal(COMPIO_GOAL_NONE);
    // The header records the codec of new blocks; the check on open compares it with the config.
    archive->header->compression_type = static_cast<uint32_t>(compressor->compression_type);
    return COMPIO_SUCCESS;
}

int compio_register_compressor(compio_archive *archive, const compio_compressor *compressor) {
    if (!archive || !compressor_is_valid(compressor)) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    change_lock lock(archive);
    return archive->compressors.add(*compressor) ? COMPIO_SUCCESS : COMPIO_ERROR;
}

int compio_recompress(compio_archive *archive, uint64_t *rewritten) {
    if (rewritten) *rewritten = 0;
    if (!archive) {
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    change_lock lock(archive);
    if (archive->is_readonly()) {
        errno = EROFS;
        return COMPIO_ERROR;
    }
    if (!archive->index || !archive->block_reader || !archive->file) return COMPIO_ERROR;
    if (!close_batches(archive)) return COMPIO_ERROR;

    // Every block is on disk and in the index, so the loop sees final addresses.
    if (!flush_impl(archive)) return COMPIO_ERROR;
    const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    if (!blocks) {
        errno = EIO;
        return COMPIO_ERROR;
    }

    const uint32_t target = static_cast<uint32_t>(archive->compressors.active()->compression_type);
    uint64_t count = 0;
    bool ok = true;
    for (const auto &[key, val] : *blocks) {
        if (val.addr == 0) continue;
        const auto block = archive->block_reader->read_block(val.addr, key);
        if (!block || !block->is_valid()) {
            ok = false;
            break;
        }
        // A stored block stays stored: it did not shrink with its former codec either.
        if (archive->compression_goal == COMPIO_GOAL_NONE &&
            (block->codec() == target || block->codec() == storage_block::codec_stored)) continue;
        block->rewrite();
        ++count;
    }
    drop_file_caches(archive);
    // Every shuffled block was among the rewritten ones, so older versions can read the result.
    const uint64_t features = readonly(archive->header, header)->incompat_flags;
    const bool shuffles = archive->compression_goal != COMPIO_GOAL_NONE && archive->config.byte_shuffle;
    const bool drops_feature = ok && !shuffles && (features & COMPIO_INCOMPAT_SHUFFLED_BLOCKS) != 0;
    if (drops_feature) archive->header->incompat_flags = features & ~static_cast<uint64_t>(COMPIO_INCOMPAT_SHUFFLED_BLOCKS);
    const bool flushed = flush_impl(archive);
    if (!flushed && drops_feature) archive->header->incompat_flags |= COMPIO_INCOMPAT_SHUFFLED_BLOCKS;
    if (rewritten) *rewritten = count;
    return ok && flushed ? COMPIO_SUCCESS : COMPIO_ERROR;
}

static bool flush_header_double_buffered(compio_archive *archive) {
    if (!archive || !archive->header) {
        errno = EINVAL;
        return false;
    }
    if (archive->is_broken()) {
        errno = EIO;
        return false;
    }

    // Double-buffered Header Write. Persist whenever the archive is writable.
    // Read-only is pure 'r' (r bit set, no '+'); 'r+' also sets the r bit but
    // must still write the header, otherwise compio_flush() never persists
    // metadata in r+ mode and a crash before close loses it.
    bool can_write_header = (archive->mode_b & mode_bit::w) ||
                            (archive->mode_b & mode_bit::a) ||
                            (archive->mode_b & mode_bit::plus);
    if (can_write_header) {
        int target_slot = 1 - archive->current_header_slot;
        uint64_t target_addr = (target_slot == 0) ? 0 : archive->header->reserved_size() / 2;

        // Create new header data based on current in-memory header
        compio::header* new_h_data = new compio::header(*archive->header);
        new_h_data->sequence_id++;

        // Write to the target (alternate) slot
        smart_infile_object<compio::header> new_header_obj(archive->file, target_addr, new_h_data, &archive->io_mutex, true);
        {
            std::lock_guard<std::mutex> io_lock(archive->io_mutex);
            if (!new_h_data->write_checked(archive->file, target_addr) ||
                !archive->sync_data()) {
                archive->failed_header = true;
                return false;
            }
        }

        // Switch internal state to point to the new slot
        if (archive->wal) archive->wal->set_epoch(new_h_data->sequence_id);
        archive->current_header_slot = target_slot;
        archive->published_allocator_state_offset = new_h_data->allocator_state_offset;
        archive->published_allocator_state_size = new_h_data->allocator_state_size;
        archive->published_file_size = new_h_data->file_size;
        archive->table_dirty.clear();
        if (archive->index) archive->index->end_epoch();
        
        // Mark old header object as unmodified so it doesn't write on destruction
        archive->header.unmodify();
        
        // Move new header object into place
        archive->header = std::move(new_header_obj);

        // Update allocator's file_size pointer since header object moved
        if (archive->allocator) {
             archive->allocator->update_file_size_ptr(&archive->header->file_size);
        }
        // Re-sync the B-Tree, which caches a copy sharing the header storage and
        // writes index_root through it. Without this the btree keeps the old
        // storage and its index updates never reach the durable header.
        if (archive->index) {
             archive->index->set_header(archive->header);
        }
    }
    return true;
}

int compio_close_file(compio_file *file) {
    if (!file || !file->archive) {
        WARNING_PRINT("warning: passed nullptr into compio_close_file\n");
        return -1;
    }
    change_lock lock(file->archive);

    // End any active auto-batch before closing
    end_auto_batch_if_active(file);

    file->archive->open_files.erase(file);

    delete file;
    return 0;
}

int compio_close_archive(compio_archive *archive) {
    if (!archive) {
        WARNING_PRINT("warning: passed nullptr into compio_close_archive\n");
        return -1;
    }

    // A transaction left open is abandoned, as a crash would.
    bool aborted = true;
    if (archive->in_transaction) {
        change_lock lock(archive);
        aborted = reload_published_state(archive);
        archive->in_transaction = false;
    }

    bool durable = aborted && flush_archive_impl(archive);
    int close_error = durable ? 0 : (errno ? errno : EIO);

    // Maintenance may change the layout after the initial flush.
    if (durable && !archive->is_readonly() && archive->allocator &&
        !archive->allocator->maintenance(true)) {
        durable = false;
        close_error = errno ? errno : EIO;
    }

    if (archive->block_reader && !archive->block_reader->flush_cache()) {
        durable = false;
        if (!close_error) close_error = errno ? errno : EIO;
    }
    delete archive->block_reader;
    archive->block_reader = nullptr;

    if (durable && !archive->is_readonly() && archive->allocator &&
        !archive->allocator->save_state(archive)) {
        WARNING_PRINT("warning: failed to save allocator state\n");
        durable = false;
        close_error = errno ? errno : EIO;
    }

    if (archive->index && !archive->index->flush_cache()) {
        durable = false;
        if (!close_error) close_error = errno ? errno : EIO;
    }

    delete archive->index;
    archive->index = nullptr;

    if (durable && !archive->is_readonly()) {
        durable = archive->sync_data() && flush_header_double_buffered(archive);
        if (!durable) close_error = errno ? errno : EIO;
    }
    if (durable && !archive->is_readonly()) {
        if (archive->allocator) archive->allocator->commit_state();
        truncate_after_header_publish(archive);
        if (archive->wal && !archive->wal->clear()) {
            durable = false;
            close_error = errno ? errno : EIO;
        }
    }

    delete archive->allocator;
    archive->allocator = nullptr;

    // Never let destructor write-back bypass checked header publication,
    // including when publication failed and the old header is still dirty.
    archive->header.unmodify();
    archive->header = {};

    const bool closed = fclose(archive->file) == 0;
    if (!closed && close_error == 0) close_error = errno ? errno : EIO;
    delete archive;
    if (close_error) errno = close_error;
    return durable && closed ? COMPIO_SUCCESS : COMPIO_ERROR;
}

// compio_seek takes signed offsets, so it could not reach what lies behind.
static constexpr uint64_t max_file_size = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

int compio_seek(compio_file *file, int64_t offset, uint8_t origin) {
    if (!file) {
        errno = EINVAL;
        return -1;
    }
    // Neither a cursor nor a size exceeds max_file_size.
    int64_t base = 0;
    switch (origin) {
    case COMPIO_SEEK_SET:
        break;
    case COMPIO_SEEK_CUR:
        base = static_cast<int64_t>(file->cursor);
        break;
    case COMPIO_SEEK_END:
        base = static_cast<int64_t>(file->size.load());
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    if (offset < -base || offset > static_cast<int64_t>(max_file_size) - base) {
        errno = EINVAL;
        return -1;
    }
    const int64_t new_cursor = base + offset;

    // End auto-batch if seek call happens (even no-op seeks)
    end_auto_batch_if_active(file);
    file->auto_batch_count = 0;
    file->last_operation_end = UINT64_MAX;

    file->cursor = new_cursor;
    DEBUG_PRINT("\ncompio_seek(new_cursor=%" PRId64 ")\n", new_cursor);
    return 0;
}

uint64_t compio_tell(compio_file *file) {
    if (!file) {
        errno = EINVAL;
        return 0;
    }
    return file->cursor;
}

uint64_t compio_get_size(compio_file *file) {
    if (!file) {
        errno = EINVAL;
        return 0;
    }
    return file->size;
}

static void validate_no_overlap_in_range(const std::vector<std::pair<tree_key, tree_val>> range) {
    for (std::size_t i = 1; i < range.size(); ++i) {
        // blocks must be ordered and not overlap; gaps (holes) are allowed
        const auto &[key_prev, val_prev] = range[i - 1];
        const auto &[key, val] = range[i];
        (void)key_prev; (void)val_prev; (void)key; (void)val;
        assert(key.pos >= key_prev.pos + val_prev.size);
    }
}

static void validate_tree(btree *index, compio_file *file, bool allow_empty = false) {
    (void)index; (void)file; (void)allow_empty;
#ifndef NDEBUG
    DEBUG_PRINT("[VALIDATE_TREE]: current btree state for file with hash=%" PRIu64 ":\n", file->hash);
    auto file_range_opt = index->get_range(tree_key{file->hash, 0}, tree_key{file->hash, UINT64_MAX});
    if (!file_range_opt) return; // ignore validation on failure
    const auto& file_range = *file_range_opt;

    if (!allow_empty) {
        assert(!file_range.empty());
    }
    // blocks must belong to this file and must not overlap; gaps (holes) are
    // allowed: writing past EOF leaves sparse regions that compio_read
    // zero-fills on demand, so a file's blocks need not start at 0 or be contiguous
    for (std::size_t i = 0; i < file_range.size(); ++i) {
        const auto &[key, val] = file_range[i];
        (void)key; (void)val;
        assert(key.hash == file->hash);
        if (i > 0) {
            const auto &[key_prev, val_prev] = file_range[i - 1];
            (void)key_prev; (void)val_prev;
            assert(key.pos >= key_prev.pos + val_prev.size);
        }
    }
    if (!file_range.empty()) {
        // the last block must not extend past the logical file size; it may end
        // before it when the file has a trailing hole (e.g. after erase)
#ifdef COMPIO_DISABLE_INSERT_ERASE
        assert(file_range.back().first.pos + file_range.back().second.size >= file->size);
#else
        assert(file_range.back().first.pos + file_range.back().second.size <= file->size);
#endif
    }
#endif
}

namespace {

// Enough blocks per read for sequential reading to cost few calls, few enough not to flood the cache.
constexpr size_t read_ahead_window = 128 * 1024;
constexpr size_t read_ahead_far_blocks = 64;

struct TemporaryIndexGuard {
    storage_block_reader &reader;

    explicit TemporaryIndexGuard(storage_block_reader &reader) : reader(reader) {
        reader.enable_temporary_index();
    }
    ~TemporaryIndexGuard() { reader.disable_temporary_index(); }

    TemporaryIndexGuard(const TemporaryIndexGuard &) = delete;
    TemporaryIndexGuard &operator=(const TemporaryIndexGuard &) = delete;
};

} // namespace

namespace {

// Hands the size a handle ends an operation with to the other handles of its file.
struct SharedSizeGuard {
    compio_file *file;
    ~SharedSizeGuard() {
        for (compio_file *other : file->archive->open_files) {
            if (other->hash == file->hash) other->size = file->size.load();
        }
    }
};

} // namespace

static uint64_t compio_write_impl(const void *ptr, uint64_t size, compio_file *file) {
    DEBUG_PRINT("\ncompio_write_impl(cursor=%" PRIu64 ", size=%" PRIu64 ", file_size=%" PRIu64 ")\n", file->cursor, size, file->size.load());

    // Invalidate cached leaf, because write operation modifies the tree/blocks
    // Even if size is 0 or error occurs later, invalidating cache is safe (just a performance hit)
    // But we need it for correctness on successful writes.
    if (file) {
        file->cached_leaf = {};
        // Note: range cache invalidation moved to end after successful operations
    }

    const auto archive = file->archive;
    const auto block_reader = archive->block_reader;
    const uint64_t block_size = archive->config.block_size;
    const uint64_t block_size__minimum = archive->config.block_size__minimum;
    const uint64_t block_size__maximum = archive->config.block_size__maximum;
    (void)block_size__maximum;

    if ((archive->mode_b & mode_bit::r) && !(archive->mode_b & mode_bit::plus)) {
        WARNING_PRINT("warning: can't compio_write to read-only file\n");
        errno = EROFS;
        return 0;
    }

    if (size == 0) {
        return 0;
    }
    if (size > max_file_size - file->cursor) {
        errno = EFBIG;
        return 0;
    }

    // Auto-batching logic - start batching if sequential
    start_auto_batch_if_needed(file, file->cursor, size);

    auto file_table_item = archive->header->ftable.find(file->name.c_str());
    if (!file_table_item) {
        // should not happen, because compio_open_file creates ftable record
        WARNING_PRINT("warning: no such file in header.ftable\n");
        errno = ENOENT;
        return 0;
    }
    archive->table_dirty.insert(file->name);

    // Start transaction
    bool can_write = (archive->mode_b & mode_bit::w) || 
                     (archive->mode_b & mode_bit::a) || 
                     (archive->mode_b & mode_bit::plus);
    
    compio::WalManager* wal_ptr = (archive->wal && can_write && !archive->replaying) ? archive->wal.get() : nullptr;
    WalTransactionGuard wal_tx_guard(wal_ptr);

    // actual range in file, where we need to write (write-range)
    const uint64_t write_start = file->cursor;
    const uint64_t write_end = write_start + size;

    auto p_ptr = reinterpret_cast<const uint8_t *>(ptr);
    uint64_t ptr_bytes_written = 0;

#ifdef COMPIO_DISABLE_INSERT_ERASE
    const uint64_t last_block_end = ((file->size + block_size - 1) / block_size) * block_size;
#else
    const uint64_t last_block_end = file->size;
#endif

    // if write-range intersects existing blocks, we need to modify them
    std::vector<std::pair<tree_key, tree_val>> range;
    if (write_start < last_block_end) {
        // Try to use cached range first
        if (is_range_cached(file, write_start, write_end)) {
            range = get_cached_range_blocks(file, write_start, write_end);
        } else {
            // Cache miss - get blocks range from b-tree
            const tree_key key_min = {file->hash, write_start};
            const tree_key key_max = {file->hash, write_end};
            auto range_opt = archive->index->get_range(key_min, key_max);
            if (!range_opt) {
                WARNING_PRINT("error: failed to read index range during write\n");
                errno = EIO;
                return 0;
            }
            range = *range_opt;
            
            // Cache the results for future operations
            cache_range_results(file, range, write_start, write_end);
        }
        // Gaps are allowed now, we will fill them
    }

    const TemporaryIndexGuard temporary_index(*block_reader);
    const compio::content_chunker chunker(block_size, block_size__minimum, block_size__maximum);
    const bool by_content = archive->config.deduplicate;

    auto range_it = range.begin();

    // The part written before a failure is applied, so it is journaled like any write.
    auto stop_early = [&]() {
        const int error = errno;
        file->cached_leaf = {};
        invalidate_range_cache(file);
        if (ptr_bytes_written > 0 && journal_op(archive, compio::WalRecordType::WRITE, file->name, write_start,
                                                ptr_bytes_written, ptr)) {
            wal_tx_guard.commit();
        }
        errno = error;
        return ptr_bytes_written;
    };

    while (ptr_bytes_written < size) {
        const uint64_t current_pos = write_start + ptr_bytes_written;
        
        // Find if we are inside an existing block
        bool inside_block = false;
        tree_key key{0, 0};
        tree_val val{0, 0};

        while (range_it != range.end()) {
            if (range_it->first.pos + range_it->second.size <= current_pos) {
                // Block is behind us, skip it
                range_it++;
                continue;
            }
            if (range_it->first.pos <= current_pos) {
                // We are inside this block
                inside_block = true;
                key = range_it->first;
                val = range_it->second;
            }
            break; // Found the relevant block (or the next one after gap)
        }

        if (inside_block) {
             // WRITE TO EXISTING BLOCK
            DEBUG_PRINT("[CW]reading block ({%" PRIu64 ",%" PRIu64 "}-{%" PRIu64 ",%" PRIu64 "})\n", key.hash, key.pos, val.addr,
                        val.size);
            const auto b = block_reader->read_block(val.addr, key);
            if (!b) {
                // failed to decompress
                WARNING_PRINT(
                    "warning: failed to decompress data (compressed block is corrupted)\n");
                errno = EIO;
                return stop_early();
            }
            assert(b->size() == val.size);

            const uint64_t block_end = key.pos + b->size();
            const uint64_t copy_end = std::min(write_end, block_end);
            const uint64_t copy_size = copy_end - current_pos;
            const uint64_t dec_offset = current_pos - key.pos;
            
            DEBUG_PRINT("[CW] EXISTING BLOCK DATA: (%" PRIu64 ", %" PRIu64 ", %" PRIu64 ")\n", dec_offset, copy_size, b->size() - dec_offset - copy_size);

            std::copy_n(p_ptr, copy_size, b->data() + dec_offset);
            p_ptr += copy_size;
            ptr_bytes_written += copy_size;
            file->cursor += copy_size;
            file_table_item->size = file->size = std::max(file->cursor, file->size.load());
        } else {
            // WRITE TO NEW BLOCK (GAP or APPEND)
            // Determine size of new block
            uint64_t next_block_pos = (range_it != range.end()) ? range_it->first.pos : UINT64_MAX;
            // Limit gap size by write_end (we don't fill gap beyond what we write, unless we want to zero-fill? 
            
            uint64_t remaining_write = size - ptr_bytes_written;

#ifndef COMPIO_DISABLE_INSERT_ERASE
            // When appending at EOF, try to extend the current tail block instead of creating a
            // new one. This reduces internal fragmentation caused by many small appends.
            // The tail grows up to the target block size only: growing it to the maximum
            // would make every sequentially written block maximum-sized.
            if (current_pos == file->size && current_pos > 0) {
                const tree_key tail_probe{file->hash, current_pos - 1};
                const auto tail_range = archive->index->get_range(tail_probe, tail_probe + 1);
                if (!tail_range) {
                    errno = EIO;
                    return stop_early();
                }
                if (!tail_range->empty()) {
                    const auto &[tail_key, tail_val] = tail_range->front();
                    if (tail_key.hash == file->hash && tail_key.pos + tail_val.size == current_pos &&
                        tail_val.size < (by_content ? chunker.max_size() : block_size)) {
                        const auto tail_block = block_reader->read_block(tail_val.addr, tail_key);
                        if (!tail_block) {
                            WARNING_PRINT(
                                "warning: failed to decompress data (compressed block is corrupted)\n");
                            errno = EIO;
                            return stop_early();
                        }

                        const uint64_t append_size =
                            by_content ? chunker.extend(std::as_const(*tail_block).data(), tail_block->size(), p_ptr,
                                                        remaining_write)
                                       : std::min<uint64_t>(remaining_write, block_size - tail_block->size());
                        if (append_size > 0) {
                            const uint64_t old_tail_size = tail_block->size();
                            tail_block->grow(old_tail_size + append_size);
                            std::copy_n(p_ptr, append_size, tail_block->data() + old_tail_size);

                            p_ptr += append_size;
                            ptr_bytes_written += append_size;
                            file->cursor += append_size;
                            file_table_item->size = file->size = std::max(file->size.load(), current_pos + append_size);
                            continue;
                        }
                    }
                }
            }
#endif
            uint64_t current_block_size;
            
#ifdef COMPIO_DISABLE_INSERT_ERASE
            current_block_size = block_size;
#else
            uint64_t gap_constraint = (next_block_pos == UINT64_MAX) ? UINT64_MAX : (next_block_pos - current_pos);
            uint64_t available_space = std::min(remaining_write, gap_constraint);
            
            // If we are at EOF (next_block_pos == MAX), we use normal allocation logic.
            // If we are in a bounded gap, we fit into it.
            
            if (gap_constraint == UINT64_MAX) {
                 // Appending logic
                 if (by_content) {
                    current_block_size = chunker.extend(nullptr, 0, p_ptr, remaining_write);
                 } else if (remaining_write < block_size ||
                    remaining_write - block_size < block_size__minimum) {
                    current_block_size = remaining_write;
                 } else {
                    current_block_size = block_size;
                 }
            } else {
                // Filling gap logic
                if (available_space < block_size ||
                    (available_space >= block_size && available_space - block_size < block_size__minimum)) {
                    current_block_size = available_space;
                } else {
                    current_block_size = block_size;
                }
            }
#endif
            assert(current_block_size <= block_size__maximum);
            
            
            // Create new block
            const uint64_t copy_from_ptr = std::min(current_block_size, remaining_write);
             const uint64_t pad_size = current_block_size - copy_from_ptr;
             
             const tree_key key{file->hash, current_pos};
             DEBUG_PRINT("[CW]creating block ({%" PRIu64 ",%" PRIu64 "}-{?,%" PRIu64 "})\n", key.hash, key.pos,
                        current_block_size);
             const auto b = block_reader->create_block(current_block_size, key);

             std::copy_n(p_ptr, copy_from_ptr, b->data());
             if (pad_size > 0) {
                 std::fill_n(b->data() + copy_from_ptr, pad_size, 0);
             }
             
             p_ptr += copy_from_ptr;
             ptr_bytes_written += copy_from_ptr;
             file->cursor += copy_from_ptr; // cursor advances by bytes written from ptr? 
             // NO, cursor should advance by file space consumed!
             // If we write 1 byte and pad 15 bytes, cursor moves 1 or 16?
             // ftell usually returns logical position.
             // If we pad, we extended the file.
             // But if the user wrote 1 byte, they expect cursor to move by 1?
             // But we implicitly wrote zeros.
             // This depends on file semantics.
             // In compio_write, we usually only move cursor by `size`.
             // But here `ptr_bytes_written` tracks `size`.
             // If we pad, it's invisible to the user?
             // If we are at EOF, and write 1 byte, but alloc 16 bytes.
             // The file size becomes +16 (block aligned).
             // But cursor becomes +1.
             // Next write at +1.
             // But we allocated block [0, 16).
             // Next write at 1 will overwrite data in block [0, 16).
             
             // So cursor moves by `copy_from_ptr`.
             // But `current_pos` for next iteration?
             // `current_pos` is derived from `write_start + ptr_bytes_written`.
             // So if we padded, `current_pos` does NOT advance over padding.
             // Next iteration starts at `write_start + ptr_bytes_written`.
             // Which is inside the block we just created?
             
             // Wait. If we created a block [0, 16) but only wrote 1 byte.
             // `ptr_bytes_written` = 1.
             // Next iter: `current_pos` = 1.
             // We look for block at 1.
             // `range` does NOT contain the new block (it was fetched at start).
             // So we think it's a gap?
             // We create ANOTHER block at 1?
             // NO!
             
             // The loop relies on `range` being up to date OR covering the whole write.
             // But `range` is stale as we add blocks.
             // If `COMPIO_DISABLE_INSERT_ERASE`, blocks are fixed size.
             // So if we pad, it implies we are done (remaining < block_size).
             // So loop terminates.
             
             // BUT in dynamic mode (no macro).
             // If we filled a gap partially?
             // `available_space` logic handles partial fill.
             // `copy_from_ptr` == `current_block_size`.
             // `pad_size` == 0.
             // So `ptr_bytes_written` advances by `current_block_size`.
             // `current_pos` advances by `current_block_size`.
             // We are at end of new block.
             
             // The ONLY case where `pad_size > 0` is if `remaining_write < current_block_size`.
             // This implies `remaining_write` is small.
             // This happens at the very end of `compio_write`.
             // So loop will terminate after this.
             
             // So `cursor` advancing by `copy_from_ptr` is correct.
             // And we don't need to worry about overlapping next iteration because there is no next iteration.
             
             // EXCEPT: `file->size` update.
             // `file->size = std::max(file->cursor, file->size)`.
             // If we padded, `file->size` should probably include padding?
             // If we allocated a block, the file size PHYSICALLY increased.
             // But logically `file->size` is the logical size (max written byte).
             // In `compio`, `file->size` tracks logical size?
             // Actually `header->file_size` tracks physical size of archive.
             // `file->size` tracks logical size of the user file.
             // If we pad, does logical size increase?
             // Usually no.
             // BUT `file_table_item->size`?
             
             // In `compio_write_impl` original:
             // `file_table_item->size = file->size += left_pad + copy_size;`
             // It included padding!
             
             // So `file->size` should include padding?
             // If so, `cursor` should also advance?
             // No, cursor is where next write happens.
             
             // Wait, if I write 1 byte, and file grows by 16.
             // If `file->size` becomes 16.
             // And `cursor` becomes 1.
             // Next write at 1.
             // It sees block [0, 16).
             // It writes at 1.
             // This is fine.
             
             // So `file->size` should take `current_block_size`.
             // `file->size = std::max(file->size, current_pos + current_block_size)`.
             
             file_table_item->size = file->size = std::max(file->size.load(), current_pos + current_block_size);
             
             // But `file->cursor` only advances by real bytes written?
             // `compio_write` returns `size`.
             // User expects cursor += size.
             // So `file->cursor += copy_from_ptr` (if copy_from_ptr == remaining).
             
             // Wait, if `pad_size > 0`, then `copy_from_ptr` IS `remaining_write`.
             // So `ptr_bytes_written` becomes `size`.
             // Loop ends.
             
             // So `file->cursor` logic is: `file->cursor = write_start + ptr_bytes_written`.
             // So `file->cursor += copy_from_ptr` is correct.
             
        }
    }

    file->cached_leaf = smart_infile_object<compio::index_node>();

    if (archive->is_broken()) {
        errno = EIO;
        return 0;
    }
    validate_tree(archive->index, file);

    if (!journal_op(archive, compio::WalRecordType::WRITE, file->name, write_start, size, ptr) ||
        !wal_tx_guard.commit()) {
        errno = EIO;
        return 0;
    }

    // Auto-batching logic - end batch if threshold reached
    end_auto_batch_if_needed(file);
    file->archive->block_reader->write_back_if_crowded();
    checkpoint_if_due(file->archive);

    // Invalidate range cache after successful write operations
    invalidate_range_cache(file);

    return size;
}

uint64_t compio_write(const void *ptr, uint64_t size, compio_file *file) {
    if (!file || !file->archive) {
        return 0;
    }
    if (!ptr && size != 0) {
        errno = EINVAL;
        return 0;
    }
    change_lock lock(file->archive);
    if (!accepts_changes(file->archive)) {
        errno = EIO;
        return 0;
    }
    const SharedSizeGuard shared_size{file};
    return compio_write_impl(ptr, size, file);
}

uint64_t compio_read(void *ptr, uint64_t size, compio_file *file) {
    if (!file || !file->archive) {
        return 0;
    }
    if (!ptr && size != 0) {
        errno = EINVAL;
        return 0;
    }

    DEBUG_PRINT("\ncompio_read(cursor=%" PRIu64 ", size=%" PRIu64 ", file_size=%" PRIu64 ")\n", file->cursor, size, file->size.load());
    std::shared_lock<std::shared_mutex> lock(file->archive->mutex);

    const auto *archive = file->archive;
    const auto block_reader = archive->block_reader;

    auto file_table_item = readonly(archive->header, header)->ftable.find(file->name.c_str());
    if (!file_table_item) {
        WARNING_PRINT("warning: no such file in header.ftable\n");
        errno = ENOENT;
        return 0;
    }

    if (file->cursor >= file->size) {
        return 0;
    }
    size = std::min(size, file->size - file->cursor);

    if (size == 0) {
        return 0;
    }

    const uint64_t read_start = file->cursor;
    const uint64_t read_end = read_start + size;

    // Blocks the read needs come in one call when stored together; a stream of
    // reads that each start where the last one ended also takes the blocks after.
    file->sequential_reads = read_start == file->last_read_end ? file->sequential_reads + 1 : 0;
    file->last_read_end = read_end;
    const uint64_t read_ahead_until = file->sequential_reads >= 2 ? UINT64_MAX : read_end;

    auto p_ptr = reinterpret_cast<uint8_t *>(ptr);
    uint64_t ptr_bytes_read = 0;

    const TemporaryIndexGuard temporary_index(*block_reader);

    bool retried_global_cache = false;

    while (file->cursor < read_end) {
        // fprintf(stderr, "compio_read: cursor=%" PRIu64 ", read_end=%" PRIu64 "\n", file->cursor, read_end);
        const tree_key search_key = {file->hash, file->cursor};
        
        int block_idx = -1;
        bool used_cached_node = false;

        // The copy holds block positions, which any write-back changes: a read
        // evicting a modified block, or another handle writing.
        const uint64_t version = archive->index->version();
        if (file->cached_leaf && file->cached_leaf_version == version) {
            const auto& node = *readonly(file->cached_leaf, index_node);
            auto it = std::upper_bound(node.keys.begin(), node.keys.end(), search_key);
            if (it != node.keys.begin()) {
                size_t idx = std::distance(node.keys.begin(), it) - 1;
                const auto& k = node.keys[idx];
                const auto& v = node.values[idx];
                if (k.hash == file->hash && k.pos <= file->cursor && k.pos + v.size > file->cursor) {
                    block_idx = idx;
                    used_cached_node = true;
                }
            }
        }
        
        // Cache miss?
        if (block_idx == -1) {
            file->cached_leaf = archive->index->find_node(search_key);
            file->cached_leaf_version = version;
            if (!file->cached_leaf) {
                errno = EIO;
                break;
            }
            const auto& node = *readonly(file->cached_leaf, index_node);
            auto it = std::upper_bound(node.keys.begin(), node.keys.end(), search_key);
            if (it != node.keys.begin()) {
                size_t idx = std::distance(node.keys.begin(), it) - 1;
                const auto& k = node.keys[idx];
                const auto& v = node.values[idx];
                if (k.hash == file->hash && k.pos <= file->cursor && k.pos + v.size > file->cursor) {
                    block_idx = idx;
                }
            }
        }
        
        if (block_idx == -1) {
            // Check if we missed a block that spans across node boundary (or cache miss)
            auto overlapping = archive->index->get_range(search_key, search_key + 1);
            if (!overlapping) {
                errno = EIO;
                break;
            }
            if (!overlapping->empty()) {
                const auto& [key, val] = overlapping->front();
                const std::shared_ptr<const block> b = block_reader->read_block(val.addr, key);
                
                if (!b) {
                    if (!retried_global_cache && archive->index) {
                         // WARNING_PRINT("warning: read_block failed with fresh node (via get_block). Clearing global index cache and retrying.\n");
                         archive->index->clear_cache();
                         retried_global_cache = true;
                         // Also clear local cache just in case
                         file->cached_leaf = smart_infile_object<compio::index_node>();
                         continue;
                    }

                    // failed to decompress OR checksum mismatch
                    WARNING_PRINT("warning: failed to read block at addr=%" PRIu64 " (corruption or decompression error)\n", val.addr);
                    errno = EIO;
                    break;
                }
                
                assert(b->size() == val.size);

                const uint64_t block_start = key.pos;
                const uint64_t block_end = key.pos + b->size();
                const uint64_t copy_end = std::min(read_end, block_end); // Clamped by read_end
                
                // We always copy starting from current cursor
                const uint64_t copy_size = copy_end - file->cursor;
                const uint64_t dec_offset = file->cursor - block_start;
                
                DEBUG_PRINT("[CR]copying data of size %" PRIu64 " from block (offset=%" PRIu64 ") (via get_block)\n", copy_size,
                            dec_offset);
                assert(dec_offset + copy_size <= b->size());

                std::copy_n(b->data() + dec_offset, copy_size, p_ptr);
                p_ptr += copy_size;
                ptr_bytes_read += copy_size;
                file->cursor += copy_size;
                
                continue;
            }

             // GAP or EOF
             const auto& node = *readonly(file->cached_leaf, index_node);
             auto it = std::upper_bound(node.keys.begin(), node.keys.end(), search_key);
             
             uint64_t gap_end = read_end;
             if (it != node.keys.end() && it->hash == file->hash) {
                 gap_end = std::min(gap_end, it->pos);
             } else {
                 // Check if there is a block in the next node
                 const tree_key k_min = {file->hash, file->cursor};
                 const tree_key k_max = {file->hash, read_end};
                 auto range_opt = archive->index->get_range(k_min, k_max);
                 if (!range_opt) {
                     errno = EIO;
                     break;
                 }
                 if (!range_opt->empty()) {
                      gap_end = std::min(gap_end, range_opt->front().first.pos);
                 }
             }
             
             const uint64_t gap_size = gap_end - file->cursor;
             if (gap_size > 0) {
                 DEBUG_PRINT("[CR]filling gap of size %" PRIu64 "\n", gap_size);
                 std::fill_n(p_ptr, gap_size, 0);
                 p_ptr += gap_size;
                 ptr_bytes_read += gap_size;
                 file->cursor += gap_size;
                 continue;
             } else {
                 // Should not happen if logic is correct
                 WARNING_PRINT("warning: read hit gap or end of blocks (gap_size=0)\n");
                 break;
             }
        }

        const auto& node = *readonly(file->cached_leaf, index_node);
        const auto& key = node.keys[block_idx];
        const auto& val = node.values[block_idx];

        const size_t next = static_cast<size_t>(block_idx) + 1;
        const tree_key *next_keys = node.keys.data() + next;
        const tree_val *next_vals = node.values.data() + next;
        size_t next_count = node.keys.size() - next;
        // A leaf holds a few dozen entries at most, too few to keep the workers busy
        // with small blocks: a window decoded in parallel takes its entries from the
        // index, past the end of the leaf.
        thread_local std::vector<tree_key> far_keys;
        thread_local std::vector<tree_val> far_vals;
        const uint64_t leaf_end = next_count ? next_keys[next_count - 1].pos : key.pos;
        // Only a window that would take every block to the end of the leaf can go
        // further: when the blocks are scattered over the file the lookup is wasted.
        uint64_t last_addr = val.addr;
        uint64_t last_size = val.size;
        auto stored_to_leaf_end = [&] {
            for (size_t i = 0; i < next_count; ++i) {
                if (next_keys[i].hash != file->hash ||
                    !storage_block_reader::stored_next_to(last_addr, last_size, next_vals[i].addr)) {
                    return false;
                }
                last_addr = next_vals[i].addr;
                last_size = next_vals[i].size;
            }
            return val.addr != 0;
        };
        // Past a leaf whose next blocks were found elsewhere in the file, or not found,
        // the lookup would be wasted again on every read that ends in that leaf.
        if (next_count < read_ahead_far_blocks && read_ahead_until > leaf_end && leaf_end != file->scattered_after_leaf &&
            block_reader->decodes_in_parallel() && !block_reader->cache_contains(key) && stored_to_leaf_end()) {
            const uint64_t from = key.pos + val.size;
            const uint64_t to = std::min(read_ahead_until, from + read_ahead_far_blocks * std::max<uint64_t>(val.size, 1));
            auto far = to > from ? archive->index->get_range({file->hash, from}, {file->hash, to}) : std::nullopt;
            if (far && archive->index->version() != version) {
                far.reset();
            } else if (far && (far->size() <= next_count ||
                               !storage_block_reader::stored_next_to(last_addr, last_size,
                                                                     (*far)[next_count].second.addr))) {
                file->scattered_after_leaf = leaf_end;
                far.reset();
            }
            if (far) {
                far_keys.clear();
                far_vals.clear();
                for (const auto &[k, v] : *far) {
                    if (far_keys.size() == read_ahead_far_blocks) break;
                    far_keys.push_back(k);
                    far_vals.push_back(v);
                }
                next_keys = far_keys.data();
                next_vals = far_vals.data();
                next_count = far_keys.size();
            }
        }
        const std::shared_ptr<const block> b = block_reader->read_block_ahead(
            key, val, next_keys, next_vals, next_count, read_ahead_until, read_ahead_window, version);
        if (!b) {
            if (used_cached_node) {
                 // Stale cache? Retry.
                 file->cached_leaf = smart_infile_object<compio::index_node>();
                 continue;
            }

            if (!retried_global_cache && archive->index) {
                 // WARNING_PRINT("warning: read_block failed with fresh node. Clearing global index cache and retrying.\n");
                 archive->index->clear_cache();
                 retried_global_cache = true;
                 
                 // Also clear local cache just in case
                 file->cached_leaf = smart_infile_object<compio::index_node>();
                 continue;
            }

            // failed to decompress OR checksum mismatch
            WARNING_PRINT("warning: failed to read block at addr=%" PRIu64 " (corruption or decompression error)\n", val.addr);
            errno = EIO;
            break;
        }
        
        // The size in the index is not asserted here: after a crash the block on
        // disk can be a newer version than the index entry describes, because
        // a rewritten block may take the place of its previous version before
        // the header of the new state is durable. The block knows its own size.

        const uint64_t block_start = key.pos;
        const uint64_t block_end = key.pos + b->size();
        const uint64_t copy_end = std::min(read_end, block_end); // Clamped by read_end
        
        // We always copy starting from current cursor
        const uint64_t copy_size = copy_end - file->cursor;
        const uint64_t dec_offset = file->cursor - block_start;
        
        DEBUG_PRINT("[CR]copying data of size %" PRIu64 " from block (offset=%" PRIu64 ")\n", copy_size,
                    dec_offset);
        assert(dec_offset + copy_size <= b->size());

        std::copy_n(b->data() + dec_offset, copy_size, p_ptr);
        p_ptr += copy_size;
        ptr_bytes_read += copy_size;
        file->cursor += copy_size;
    }

    // validate_tree is expensive and redundant here
    // validate_tree(archive->index, file);

    return ptr_bytes_read;
}

uint64_t compio_insert(const void *ptr, uint64_t size, compio_file *file) {
    if (!file || !file->archive) {
        return 0;
    }
    if (!ptr && size != 0) {
        errno = EINVAL;
        return 0;
    }
    DEBUG_PRINT("\ncompio_insert(cursor=%" PRIu64 ", size=%" PRIu64 ")\n", file->cursor, size);
    change_lock lock(file->archive);
    if (!accepts_changes(file->archive)) {
        errno = EIO;
        return 0;
    }
    const SharedSizeGuard shared_size{file};

#ifdef COMPIO_DISABLE_INSERT_ERASE
    WARNING_PRINT("warning: insert operations are disabled (COMPIO_DISABLE_INSERT_ERASE)\n");
    return 0;
#endif

    // behave the same as compio_write, when inserting after file end
    if (file->cursor >= file->size) {
        return compio_write_impl(ptr, size, file);
    }

    auto *archive = file->archive;
    const auto block_reader = archive->block_reader;

    if ((archive->mode_b & mode_bit::r) && !(archive->mode_b & mode_bit::plus)) {
        WARNING_PRINT("warning: can't compio_write to read-only file\n");
        errno = EROFS;
        return 0;
    }

    if (size == 0) {
        return 0;
    }
    if (size > max_file_size - file->size) {
        errno = EFBIG;
        return 0;
    }

    // Auto-batching logic - start batching if sequential
    start_auto_batch_if_needed(file, file->cursor, size);

    auto file_table_item = archive->header->ftable.find(file->name.c_str());
    if (!file_table_item) {
        // should not happen, because compio_open_file creates ftable record
        WARNING_PRINT("warning: no such file in header.ftable\n");
        errno = ENOENT;
        return 0;
    }
    archive->table_dirty.insert(file->name);

    // Start transaction
    bool can_write = (archive->mode_b & mode_bit::w) || 
                     (archive->mode_b & mode_bit::a) || 
                     (archive->mode_b & mode_bit::plus);
    
    compio::WalManager* wal_ptr = (archive->wal && can_write && !archive->replaying) ? archive->wal.get() : nullptr;
    WalTransactionGuard wal_tx_guard(wal_ptr);
    const uint64_t insert_start = file->cursor;

    const tree_key cursor_key = {file->hash, file->cursor};
    const auto cursor_range = archive->index->get_range(cursor_key, cursor_key + 1);
    if (!cursor_range) {
        errno = EIO;
        return 0;
    }
    std::optional<std::pair<tree_key, tree_val>> key_val;
    if (!cursor_range->empty()) key_val = cursor_range->front();
    const uint64_t block_size = archive->config.block_size;
    const uint64_t block_size__minimum = archive->config.block_size__minimum;
    const uint64_t block_size__maximum = archive->config.block_size__maximum;
    const tree_key file_end_key{file->hash, UINT64_MAX};

    bool inserted_into_existing = false;
    if (key_val.has_value()) {
        const auto &[left_key, left_val] = key_val.value();
        const auto left_b = block_reader->read_block(left_val.addr, left_key);
        if (!left_b) {
            WARNING_PRINT("warning: failed to decompress data (compressed block is corrupted)\n");
            errno = EIO;
            return 0;
        }
        assert(left_b->size() == left_val.size);

        assert(left_key.pos <= file->cursor);
        const uint64_t left_size = file->cursor - left_key.pos;
        const uint64_t old_size = left_b->size();
        const uint64_t right_size = old_size - left_size;
        // A cursor on the first byte of the block counts as inside it: the data is
        // prepended to that block. Creating a separate block for an insert that
        // lands on a block boundary would leave arbitrarily small blocks behind.
        const bool is_inside_block = (left_size < old_size);

        if (is_inside_block && old_size + size <= block_size__maximum) {
            const tree_key old_block_end_key{file->hash, left_key.pos + old_size};
            archive->index->add_to_range(size, old_block_end_key, file_end_key);
            block_reader->add_to_range(size, old_block_end_key, file_end_key);

            left_b->grow(old_size + size);
            if (right_size > 0) {
                std::copy_backward(left_b->data() + left_size, left_b->data() + old_size,
                                   left_b->data() + old_size + size);
            }
            std::copy_n(reinterpret_cast<const uint8_t *>(ptr), size, left_b->data() + left_size);

            file->cursor += size;
            file->size += size;
            file_table_item->size = file->size;
            inserted_into_existing = true;
        } else if (is_inside_block) {
            const tree_key old_block_end_key{file->hash, left_key.pos + old_size};
            archive->index->add_to_range(size, old_block_end_key, file_end_key);
            block_reader->add_to_range(size, old_block_end_key, file_end_key);

            const auto left_b_const = std::static_pointer_cast<const block>(left_b);
            const uint8_t *left_data = left_b_const->data();
            const uint8_t *insert_data = reinterpret_cast<const uint8_t *>(ptr);
            block_reader->remove_block(left_b);

            struct segment {
                const uint8_t *data;
                uint64_t size;
            };
            std::vector<segment> segments;
            segments.reserve(3);
            if (left_size > 0) {
                segments.push_back({left_data, left_size});
            }
            segments.push_back({insert_data, size});
            if (right_size > 0) {
                segments.push_back({left_data + left_size, right_size});
            }

            std::size_t segment_index = 0;
            uint64_t segment_offset = 0;
            auto copy_sequence = [&](uint8_t *dst, uint64_t bytes_needed) {
                uint64_t copied = 0;
                while (copied < bytes_needed) {
                    assert(segment_index < segments.size());
                    const auto &seg = segments[segment_index];
                    const uint64_t seg_remaining = seg.size - segment_offset;
                    const uint64_t take = std::min<uint64_t>(seg_remaining, bytes_needed - copied);
                    std::copy_n(seg.data + segment_offset, take, dst + copied);
                    copied += take;
                    segment_offset += take;
                    if (segment_offset == seg.size) {
                        segment_offset = 0;
                        ++segment_index;
                    }
                }
            };

            uint64_t bytes_left = old_size + size;
            uint64_t block_cursor = left_key.pos;
            while (bytes_left > 0) {
                uint64_t current_block_size;
                if (bytes_left < block_size || bytes_left - block_size < block_size__minimum) {
                    current_block_size = bytes_left;
                } else {
                    current_block_size = block_size;
                }

                const tree_key key{file->hash, block_cursor};
                const auto b = block_reader->create_block(current_block_size, key);
                copy_sequence(b->data(), current_block_size);

                block_cursor += current_block_size;
                bytes_left -= current_block_size;
            }

            file->cursor += size;
            file->size += size;
            file_table_item->size = file->size;
            inserted_into_existing = true;
        }
    }

    if (!inserted_into_existing) {
        std::shared_ptr<block> right_b;

        if (key_val.has_value()) {
            const auto &[left_key, left_val] = key_val.value();
            const auto left_b = block_reader->read_block(left_val.addr, left_key);
            if (!left_b) {
                WARNING_PRINT("warning: failed to decompress data (compressed block is corrupted)\n");
                errno = EIO;
                return 0;
            }
            assert(left_b->size() == left_val.size);

            assert(left_key.pos <= file->cursor);
            const uint64_t left_size = file->cursor - left_key.pos;
            if (left_size > 0 && left_size < left_b->size()) {
                assert(left_key.pos + left_b->size() > file->cursor);
                const uint64_t right_size = left_b->size() - left_size;
                right_b = block_reader->create_block(right_size, cursor_key);
                if (right_size > 0) {
                    std::copy(left_b->data() + left_size, left_b->data() + left_size + right_size,
                              right_b->data());
                }
                left_b->shrink(left_size);
            }
        }

        archive->index->add_to_range(size, cursor_key, file_end_key);
        block_reader->add_to_range(size, cursor_key, file_end_key);

        auto p_ptr = reinterpret_cast<const uint8_t *>(ptr);
        uint64_t total_bytes_left = size;
        uint64_t current_cursor = file->cursor;

        while (total_bytes_left > 0) {
            uint64_t current_block_size;
            if (total_bytes_left < block_size || total_bytes_left - block_size < block_size__minimum) {
                current_block_size = total_bytes_left;
            } else {
                current_block_size = block_size;
            }

            const tree_key key{file->hash, current_cursor};
            const auto b = block_reader->create_block(current_block_size, key);
            std::copy_n(p_ptr, current_block_size, b->data());

            p_ptr += current_block_size;
            current_cursor += current_block_size;
            file->size += current_block_size;
            file_table_item->size += current_block_size;
            total_bytes_left -= current_block_size;
        }

        file->cursor = current_cursor;
    }
    
    file->cached_leaf = smart_infile_object<compio::index_node>();
    invalidate_range_cache(file);

    if (archive->is_broken()) {
        errno = EIO;
        return 0;
    }
    validate_tree(archive->index, file);

    if (!journal_op(archive, compio::WalRecordType::INSERT, file->name, insert_start, size, ptr) ||
        !wal_tx_guard.commit()) {
        errno = EIO;
        return 0;
    }

    // Auto-batching logic - end batch if threshold reached
    end_auto_batch_if_needed(file);
    file->archive->block_reader->write_back_if_crowded();
    checkpoint_if_due(file->archive);

    return size;
}

uint64_t compio_erase(uint64_t size, compio_file *file) {
    if (!file || !file->archive) {
        return 0;
    }
    DEBUG_PRINT("\ncompio_erase(cursor=%" PRIu64 ", size=%" PRIu64 ")\n", file->cursor, size);

    change_lock lock(file->archive);
    if (!accepts_changes(file->archive)) {
        errno = EIO;
        return 0;
    }
    const SharedSizeGuard shared_size{file};

#ifdef COMPIO_DISABLE_INSERT_ERASE
    WARNING_PRINT("warning: erase operations are disabled (COMPIO_DISABLE_INSERT_ERASE)\n");
    return 0;
#endif

    auto *archive = file->archive;
    const auto block_reader = archive->block_reader;

    if ((archive->mode_b & mode_bit::r) && !(archive->mode_b & mode_bit::plus)) {
        WARNING_PRINT("warning: can't compio_write to read-only file\n");
        errno = EROFS;
        return 0;
    }

    // Auto-batching logic - start batching if sequential
    start_auto_batch_if_needed(file, file->cursor, size);

    // Start transaction
    bool can_write = (archive->mode_b & mode_bit::w) || 
                     (archive->mode_b & mode_bit::a) || 
                     (archive->mode_b & mode_bit::plus);
    
    compio::WalManager* wal_ptr = (archive->wal && can_write && !archive->replaying) ? archive->wal.get() : nullptr;
    WalTransactionGuard wal_tx_guard(wal_ptr);

    if (file->cursor > file->size) {
        return 0;
    }

    size = std::max(UINT64_C(0), std::min(size, file->size - file->cursor));
    if (size == 0) {
        return 0;
    }

    auto file_table_item = archive->header->ftable.find(file->name.c_str());
    if (!file_table_item) {
        // should not happen, because compio_open_file creates ftable record
        WARNING_PRINT("warning: no such file in header.ftable\n");
        errno = ENOENT;
        return 0;
    }
    archive->table_dirty.insert(file->name);

    const uint64_t erase_start = file->cursor;
    const uint64_t erase_end = erase_start + size;

    const tree_key key_min = {file->hash, erase_start};
    const tree_key key_max = {file->hash, erase_end};
    auto range_opt = archive->index->get_range(key_min, key_max);
    if (!range_opt) {
        WARNING_PRINT("error: failed to read index range during insert/erase\n");
        errno = EIO;
        return 0;
    }
    const auto& range = *range_opt;
    // range holds the blocks overlapping [erase_start, erase_end); it may be
    // empty or partial when the erased region falls inside sparse holes
    validate_no_overlap_in_range(range);

    uint64_t bytes_erased = 0;
    std::optional<tree_key> left_to_merge = std::nullopt;
    std::optional<tree_key> right_to_merge = std::nullopt;

    const TemporaryIndexGuard temporary_index(*block_reader);
    for (const auto &[key, val] : range) {
        DEBUG_PRINT("[CE]reading block ({%" PRIu64 ",%" PRIu64 "}-{%" PRIu64 ",%" PRIu64 "})\n", key.hash, key.pos, val.addr,
                    val.size);
        const auto b = block_reader->read_block(val.addr, key);
        if (!b) {
            // failed to decompress
            WARNING_PRINT("warning: failed to decompress data (compressed block is corrupted)\n");
            errno = EIO;
            // Earlier blocks of the range are already erased: neither the state before nor the one after.
            if (key.pos != range.front().first.pos) archive->half_changed = true;
            return bytes_erased;
        }
        assert(b->size() == val.size);

        const uint64_t block_start = key.pos;
        const uint64_t block_end = key.pos + b->size();
        const uint64_t block_erase_end = std::min(erase_end, block_end);
        const uint64_t block_erase_start = std::max(erase_start, block_start);
        assert(block_erase_end > block_erase_start);
        const uint64_t block_erase_size = block_erase_end - block_erase_start;
        const uint64_t erase_start_offset = block_erase_start - block_start;
        const uint64_t erase_end_offset = block_erase_end - block_start;

        DEBUG_PRINT("[CE]block=(%" PRIu64 ", %" PRIu64 "), erase=(%" PRIu64 ", %" PRIu64 ") -> block_erase=(%" PRIu64 ", %" PRIu64 ")\n",
                    block_start, block_end, erase_start, erase_end, block_erase_start,
                    block_erase_end);
        const uint64_t left_size = erase_start_offset;
        const uint64_t right_size = block_end - block_erase_end;
        DEBUG_PRINT("[CE]---left_size=%" PRIu64 ", erase_size=%" PRIu64 ", right_size=%" PRIu64 "\n", left_size,
                    block_erase_size, right_size);

        if (left_size > 0 && right_size == 0) {
            left_to_merge = key;
            DEBUG_PRINT("[CE]---postmerge left block found ({%lu, %lu})\n", left_to_merge->hash,
                        left_to_merge->pos);
        } else if (left_size == 0 && right_size > 0) {
            right_to_merge = key + block_erase_size;
            DEBUG_PRINT("[CE]---postmerge right block found ({%lu, %lu})\n", right_to_merge->hash,
                        right_to_merge->pos);
        }

        // TODO: merge with adjacent block if new size is small

        if (block_erase_size < b->size()) {
            // keep block in btree, but update key.pos and val.size
            if (right_size > 0) {
                DEBUG_PRINT("[CE]---copying %" PRIu64 " bytes from offset=%" PRIu64 " to offset=%" PRIu64 "\n", right_size,
                            erase_end_offset, erase_start_offset);
                std::copy(b->data() + erase_end_offset, b->data() + b->size(),
                          b->data() + erase_start_offset);
            }
            DEBUG_PRINT("[CE]---shrinking from size=%" PRIu64 " to size=%" PRIu64 "\n", b->size(),
                        b->size() - block_erase_size);
            b->shrink(b->size() - block_erase_size);
            if (left_size == 0) {
                if (key.pos != erase_start) {
                    const int64_t local_shift = static_cast<int64_t>(erase_start) - static_cast<int64_t>(key.pos);
                    DEBUG_PRINT("[CE]---shifting block from %" PRIu64 " to %" PRIu64 " (shift=%" PRId64 ")\n",
                                key.pos, erase_start, local_shift);

                    // We need to shift this block to fill the gap at the start of the erase range.
                    // Since other blocks in the range are either removed or truncated from right,
                    // and subsequent blocks are shifted by the global erase size,
                    // this block is the only one that needs this specific shift.
                    archive->index->add_to_range(local_shift, key, key);
                    
                    tree_key new_key = key;
                    new_key.pos = erase_start;
                    block_reader->rename_block(key, new_key, b);
                } else {
                    DEBUG_PRINT("[CE]---left_size=0, block stays at %" PRIu64 ", size reduced\n", key.pos);
                }
            }
        } else {
            // remove block completely
            DEBUG_PRINT("[CE]---removing block\n");
            block_reader->remove_block(b);
        }
    }

    // shift blocks after cursor to the left
    const tree_key file_end_key{file->hash, UINT64_MAX};
    // Use logical size for shifting and file resizing, not physical bytes erased.
    // This ensures gaps are correctly collapsed.
    const int64_t shift = -static_cast<int64_t>(size);
    archive->index->add_to_range(shift, key_max, file_end_key);
    block_reader->add_to_range(shift, key_max, file_end_key);
    
    file->size -= size;
    // file_table_item was already found at start of function
    if (file_table_item) {
        file_table_item->size = file->size;
    }

    file->cached_leaf = smart_infile_object<compio::index_node>();
    invalidate_range_cache(file);

    if (right_to_merge.has_value() && left_to_merge.has_value()) {
        DEBUG_PRINT("[CE]---postmerge left={%lu, %lu}, right={%lu, %lu}, shift=%ld\n",
                    left_to_merge->hash, left_to_merge->pos, right_to_merge->hash,
                    right_to_merge->pos, shift);
        right_to_merge.value() += shift;

        const auto left_val = archive->index->get(left_to_merge.value());
        if (!left_val.has_value()) {
            WARNING_PRINT("warning: left_to_merge key ({%" PRIu64 ", %" PRIu64 "}) was not found in the tree after "
                          "erase operation\n",
                          left_to_merge->hash, left_to_merge->pos);
            goto after_merge;
        }
        const auto right_val = archive->index->get(right_to_merge.value());
        if (!right_val.has_value()) {
            WARNING_PRINT(
                "warning: right_to_merge key ({%" PRIu64 ", %" PRIu64 "}) was not found in the tree after "
                "erase operation\n",
                right_to_merge->hash, right_to_merge->pos);
            goto after_merge;
        }

        const auto block_size__minimum = static_cast<uint64_t>(archive->config.block_size__minimum);
        const auto block_size__maximum = static_cast<uint64_t>(archive->config.block_size__maximum);
        const auto left_size = left_val->size;
        const auto right_size = right_val->size;
        DEBUG_PRINT("[CE]---postmerge sizes: %lu and %lu\n", left_size, right_size);
        if (left_size >= block_size__minimum && right_size >= block_size__minimum) {
            DEBUG_PRINT("[CE]---postmerge skip\n");
            goto after_merge;
        }

        const auto left_b = block_reader->read_block(left_val->addr, left_to_merge.value());
        const auto right_b = block_reader->read_block(right_val->addr, right_to_merge.value());
        // The merge only saves space: without it the erase is complete as well.
        if (!left_b || !right_b) goto after_merge;

        if (left_size + right_size < block_size__maximum) {
            // full merge into one block
            DEBUG_PRINT("[CE]---postmerge into one block\n");
            left_b->grow(left_b->size() + right_b->size());
            std::copy_n(right_b->data(), right_b->size(), left_b->data() + left_size);
            block_reader->remove_block(right_b);
        } else {
            // partial merge from bigger block into the smaller one
            const uint64_t new_left_size = (left_size + right_size) / 2;
            const uint64_t new_right_size = left_size + right_size - new_left_size;
            const uint64_t gap_size = (left_size > right_size) ? (left_size - new_left_size)
                                                               : (right_size - new_right_size);
            if (left_size > right_size) {
                DEBUG_PRINT("[CE]---postmerge partial from left to right\n");
                right_b->grow(new_right_size);
                std::copy_backward(right_b->data(), right_b->data() + right_size,
                                   right_b->data() + new_right_size);
                std::copy_n(left_b->data() + new_left_size, gap_size, right_b->data());
                left_b->shrink(new_left_size);
            } else {
                DEBUG_PRINT("[CE]---postmerge partial from right to left\n");
                left_b->grow(new_left_size);
                std::copy_n(right_b->data(), gap_size, left_b->data() + left_size);
                std::copy_n(right_b->data() + gap_size, new_right_size, right_b->data());
                right_b->shrink(new_right_size);
            }

            int64_t key_delta = (left_b->key().pos + left_b->size()) - right_b->key().pos;
            if (key_delta != 0) {
                DEBUG_PRINT("[CE]---postmerge shifting right block by %ld\n", key_delta);
                archive->index->add_to_range(key_delta, right_to_merge.value(), right_to_merge.value());
                block_reader->add_to_range(key_delta, right_to_merge.value(), right_to_merge.value());
            }
        }
    }
after_merge:

    if (archive->is_broken()) {
        errno = EIO;
        return 0;
    }
    validate_tree(archive->index, file, true);

    if (!journal_op(archive, compio::WalRecordType::ERASE, file->name, erase_start, size, nullptr) ||
        !wal_tx_guard.commit()) {
        errno = EIO;
        return 0;
    }

    // Auto-batching logic - end batch if threshold reached
    end_auto_batch_if_needed(file);
    file->archive->block_reader->write_back_if_crowded();
    checkpoint_if_due(file->archive);

    return size;
}

static bool sync_files_table(compio_archive *archive) {
    if (!archive || !archive->header) return false;

    // The table is rewritten as a whole, so skip it when nothing in it changed
    // since it was last written.
    const auto &current = *readonly(archive->header, header);
    // Packed with the archive's compressor when that is built-in and makes it shorter.
    const uint32_t preferred = archive->compressors.active()
                                   ? static_cast<uint32_t>(archive->compressors.active()->compression_type)
                                   : current.compression_type;
    const std::vector<uint8_t> plain = current.ftable.serialize();
    const uint32_t plain_crc = crc32c(plain.data(), plain.size());
    if (plain_crc == archive->stored_table_crc && (plain.empty() || current.files_table_addr != 0)) {
        return true;
    }
    uint32_t encoding = 0;
    const std::vector<uint8_t> table = compio::files_table::encode(plain, preferred, encoding);
    const uint32_t checksum = crc32c(table.data(), table.size());

    // Copy-on-write: write the table to a fresh region, then point the header at
    // it. deallocate() defers reuse and physical release of the old table until
    // the allocator snapshot and new header are durable. The new region is
    // allocated before the old one is freed, so they never overlap.
    const uint64_t old_addr = current.files_table_addr;
    const uint64_t old_size = current.files_table_size;
    const uint64_t needed_size = table.size();

    uint64_t new_addr = 0;
    if (needed_size > 0) {
        if (archive->allocator) {
            new_addr = archive->allocator->allocate(needed_size);
        } else if (fseek64(archive->file, 0, SEEK_END) == 0) {
            new_addr = ftell64(archive->file);
            archive->header->file_size = std::max(archive->header->file_size, new_addr + needed_size);
        }
        if (new_addr == 0 || new_addr == UINT64_MAX) {
            WARNING_PRINT("warning: failed to allocate space for files table\n");
            if (!errno) errno = ENOSPC;
            return false;
        }
        // Keep the old table referenced until the replacement is written.
        if (fseek64(archive->file, new_addr, SEEK_SET) != 0 ||
            fwrite(table.data(), 1, table.size(), archive->file) != table.size() ||
            fflush(archive->file) != 0) {
            const int write_error = errno ? errno : EIO;
            WARNING_PRINT("warning: failed to write files table\n");
            if (archive->allocator) archive->allocator->deallocate(new_addr, needed_size, false);
            errno = write_error;
            return false;
        }
    }
    archive->header->files_table_addr = new_addr;
    archive->header->files_table_size = needed_size;
    archive->header->files_table_checksum = checksum;
    archive->header->files_table_encoding = encoding;
    archive->stored_table_crc = plain_crc;

    // No maintenance here: a compaction must not start in the middle of a
    // flush, between the table write and the header publish.
    if (archive->allocator && old_addr != 0 && old_addr != new_addr) {
        archive->allocator->deallocate(old_addr, old_size, false);
    }
    return true;
}

// Caller must hold archive->mutex.
static bool flush_impl(compio_archive *archive, bool *stale_space_over_threshold) {
    if (archive->is_readonly()) return true;
    if (archive->is_broken() || !remove_failed_header(archive)) {
        errno = EIO;
        return false;
    }

    compio::WalManager* wal_ptr = archive->wal.get();
    bool wal_active = (wal_ptr != nullptr);

    // Track whether all durability operations succeed; used to decide if we can safely checkpoint.
    bool durable = true;

    // Dirty blocks first: writing them updates the index nodes. Both caches
    // keep their contents, so a flush does not cost the reads that follow.
    if (archive->block_reader && !archive->block_reader->flush_cache()) durable = false;
    if (archive->block_reader) archive->block_reader->invalidate_temporary_index();
    if (archive->index && !archive->index->flush_cache()) durable = false;

    // Sync files table (allocate if needed, write to disk)
    if (!sync_files_table(archive)) durable = false;

    // Save allocator state (updates header fields)
    if (archive->allocator) {
        if (!archive->allocator->save_state(archive)) durable = false;
    }

    // Every allocation of the interval is done, and what it freed is still
    // reserved: the free list now holds only space that stayed unused.
    if (stale_space_over_threshold && archive->allocator) {
        *stale_space_over_threshold =
            archive->allocator->get_fragmentation() > archive->config.fragmentation_threshold;
    }

    // Commit what no operation has committed yet, such as a file creation, so that
    // it survives even if the publication below fails.
    if (wal_active && wal_ptr->get_batch_depth() == 0 && !wal_ptr->has_gap()) {
        wal_ptr->begin_transaction();
        if (!wal_ptr->commit_transaction()) {
            WARNING_PRINT("warning: WAL commit failed in compio_flush\n");
            durable = false;
        }
    }

    if (fflush(archive->file)) {
        WARNING_PRINT("warning: fflush failed\n");
        durable = false;
    }

    // Publish the double-buffered header now that the committed data it
    // references is durable. Deferred inside a batch (commit is deferred to
    // compio_end_batch, which publishes the header there). Skipped on a
    // durability failure so we never publish over un-committed state.
    bool in_batch = publication_deferred(archive);
    if (durable && !in_batch) {
        // fsync the data the header will reference BEFORE writing the header, so
        // a crash can never land the (low-offset) header on disk while the
        // (high-offset) allocator state / data it points at is still buffered.
        if (!archive->sync_data()) {
            WARNING_PRINT("warning: data fsync failed before header write\n");
            durable = false;
        } else {
            if (!flush_header_double_buffered(archive)) {
                WARNING_PRINT("warning: failed to sync the header\n");
                durable = false;
            } else {
                if (archive->allocator) archive->allocator->commit_state();
                truncate_after_header_publish(archive);
            }
        }
    }

    // The archive itself is durable now, so the journal is no longer needed.
    // It is kept if anything above failed: recovery may still need it.
    if (wal_active && !in_batch) {
        if (!durable) {
            WARNING_PRINT("warning: skipping WAL checkpoint due to earlier durability failure\n");
        } else if (!archive->wal->checkpoint()) {
            WARNING_PRINT("warning: WAL checkpoint failed\n");
            durable = false;
        }
    }
    return durable;
}

static bool flush_archive_impl(compio_archive *archive, bool skip_unchanged) {
    std::unique_lock<std::shared_mutex> lock(archive->mutex);
    if (skip_unchanged && unchanged_since_publication(archive)) return true;

    // Finish automatic batches; explicit batches keep deferring publication.
    if (!end_auto_batches(archive)) return false;
    return publish(archive);
}

void compio_flush(compio_archive *archive) {
    if (archive) flush_archive_impl(archive, true);
}

int compio_repair(const char *path, const char *output_dir) {
    // Basic null checks
    if (!path) {
        WARNING_PRINT("error: path is null\n");
        return COMPIO_ERROR;
    }
    if (!output_dir) {
        WARNING_PRINT("error: output_dir is null\n");
        return COMPIO_ERROR;
    }

    // Wrap filesystem operations to prevent C++ exceptions escaping C API
    try {
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            WARNING_PRINT("error: file not found: %s\n", path);
            return COMPIO_ERROR;
        }

        fs::path out_dir_path(output_dir);
        // Create output directory if it doesn't exist
        if (!fs::exists(out_dir_path, ec)) {
            if (!fs::create_directories(out_dir_path, ec)) {
                 WARNING_PRINT("error: failed to create output directory: %s\n", output_dir);
                 return COMPIO_ERROR;
            }
        } else if (!fs::is_directory(out_dir_path, ec)) {
            WARNING_PRINT("error: output path exists but is not a directory: %s\n", output_dir);
            return COMPIO_ERROR;
        }

        FILE *f_raw = fopen(path, "rb");
        if (!f_raw) {
            WARNING_PRINT("error: failed to open file: %s (errno=%d)\n", path, errno);
            return COMPIO_ERROR;
        }
        
        // Use RAII to ensure file is closed even if exceptions occur
        std::unique_ptr<FILE, void(*)(FILE*)> f_guard(f_raw, [](FILE* f){ fclose(f); });
        FILE* f = f_raw;

        fseek64(f, 0, SEEK_END);
        uint64_t file_size = ftell64(f);
        fseek64(f, 0, SEEK_SET);

        if (file_size < sizeof(header)) {
            WARNING_PRINT("error: file too small to contain header\n");
            // f_guard will close f
            return COMPIO_ERROR;
        }

        header h;
        bool valid_header = h.load_and_validate(f, 0);
        if (!valid_header) {
            WARNING_PRINT("warning: header corrupted, using default settings for salvage (degree=16, lz4, 16KB blocks)\n");
            h.b_tree_degree = 16;
            h.compression_type = COMPIO_COMPRESS_LZ4;
            h.block_size = 16384;  // Match current default (16KB)
            h.ftable.files.clear();
        } else {
            WARNING_PRINT("info: header valid, degree=%u, compression=%u\n", h.b_tree_degree, h.compression_type);
        }

        compio::compressor_set compressors;

        std::map<uint64_t, std::string> hash_to_name;
        if (valid_header) {
            for (const auto &file : h.ftable.files) hash_to_name[file.file_id] = file.name;
        }

        struct block_meta {
            uint64_t addr;
            uint64_t size;
            uint64_t original_size;
            bool is_compressed;
        };

        std::map<uint64_t, block_meta> discovered_blocks;
        
        struct file_part {
            uint64_t pos;
            uint64_t addr;
            uint64_t size;
            bool from_backref;
        };
        std::map<uint64_t, std::vector<file_part>> index_files;

        // Addresses referenced by surviving index nodes, and back-refs harvested
        // directly from v2 self-describing blocks. After the scan, any v2 block
        // whose address no surviving node references is re-attributed via its
        // own {hash,pos}, recovering data whose index node was lost.
        std::set<uint64_t> indexed_addrs;
        struct block_backref { uint64_t hash, pos, addr, size; };
        std::vector<block_backref> block_backrefs;

        constexpr size_t BUFFER_SIZE = 1024 * 1024;
        std::vector<uint8_t> buffer(BUFFER_SIZE);
        
        uint64_t offset = 0;
        while (offset < file_size) {
            if (fseek64(f, offset, SEEK_SET) != 0) break;
            size_t bytes_read = fread(buffer.data(), 1, BUFFER_SIZE, f);
            if (bytes_read == 0) break;

            for (size_t i = 0; i < bytes_read; ++i) {
                uint64_t current_addr = offset + i;
                uint8_t sig = buffer[i];

                if (sig == index_node::signature) {
                    uint64_t saved_pos = ftell64(f);
                    index_node node(h.b_tree_degree);
                    if (node.read_from(f, current_addr)) {
                         for (size_t k = 0; k < node.keys.size(); ++k) {
                            if (k < node.values.size()) {
                                index_files[node.keys[k].hash].push_back({
                                    node.keys[k].pos,
                                    node.values[k].addr,
                                    node.values[k].size,
                                    false
                                });
                                indexed_addrs.insert(node.values[k].addr);
                            }
                        }
                    }
                    fseek64(f, saved_pos, SEEK_SET);
                }

                if (sig == storage_block::signature || sig == storage_block::signature_crc32c) {
                    uint64_t saved_pos = ftell64(f);
                    storage_block sb;
                    if (sb.read_from(f, current_addr)) {
                        if (sb.is_compressed() && !compressors.knows(sb.codec)) {
                            WARNING_PRINT("error: block at %" PRIu64 " uses codec %u, which is not built in; cannot decode blocks\n",
                                          current_addr, sb.codec);
                            return COMPIO_ERROR;
                        }
                        discovered_blocks[current_addr] = {
                            current_addr,
                            sb.size,
                            sb.original_size,
                            sb.is_compressed()
                        };
                        block_backrefs.push_back({sb.src_key.hash, sb.src_key.pos,
                                                  current_addr, sb.original_size});
                    }
                    fseek64(f, saved_pos, SEEK_SET);
                }
            }
            offset += bytes_read;
        }

        // Re-attribute blocks whose owning index node was lost: if no surviving
        // node references the block's address, trust its self-describing back-ref.
        int reattributed = 0;
        for (const auto &br : block_backrefs) {
            if (indexed_addrs.find(br.addr) == indexed_addrs.end()) {
                index_files[br.hash].push_back({br.pos, br.addr, br.size, true});
                ++reattributed;
            }
        }
        if (reattributed > 0) {
            WARNING_PRINT("info: re-attributed %d orphan block(s) via self-describing back-refs\n", reattributed);
        }

        int recovered_count = 0;
        std::set<uint64_t> claimed_addrs;

        auto dump_block = [&](FILE* out_f, uint64_t addr, uint64_t file_pos) {
            // Read block again to get data
            storage_block sb;
            if (sb.read_from(f, addr)) {
                 if (sb.is_compressed()) {
                    if (!compressors.knows(sb.codec)) {
                         WARNING_PRINT("warning: block at %" PRIu64 " uses codec %u, which is not built in\n", addr, sb.codec);
                         return;
                    }
                    uint64_t decomp_size = sb.original_size;
                    if (decomp_size > 1024 * 1024 * 1024) {
                         WARNING_PRINT("warning: skipping huge block decompression %" PRIu64 "\n", addr);
                         return;
                    }
                    std::vector<uint8_t> decomp_buf(decomp_size);
                    if (compressors.decode(sb, decomp_buf.data()) &&
                        storage_block::compute_data_checksum(sb.checksum_type, decomp_buf.data(), decomp_size) == sb.data_checksum) {
                        fseek64(out_f, file_pos, SEEK_SET);
                        fwrite(decomp_buf.data(), 1, decomp_size, out_f);
                    } else {
                         WARNING_PRINT("warning: decompression failed for block at %" PRIu64 "\n", addr);
                    }
                } else {
                    fseek64(out_f, file_pos, SEEK_SET);
                    fwrite(sb.data.get(), 1, sb.size, out_f);
                }
            }
        };

        for (auto& [hash, parts] : index_files) {
            std::sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) {
                return a.pos < b.pos;
            });

            // Files rebuilt entirely from self-describing back-refs may carry stale
            // absolute positions (lazy add_to_range shifts don't rewrite evicted
            // blocks). The logical stream is densely tiled, so the correct offset of
            // each block is the running sum of preceding block sizes; sort order is
            // preserved by every shift, so re-deriving positions this way recovers
            // the file regardless of drift. Only applied when no surviving index
            // node anchors any part (a partial index would still hold true offsets).
            const bool all_from_backref = !parts.empty() &&
                std::all_of(parts.begin(), parts.end(),
                            [](const auto& p) { return p.from_backref; });
            if (all_from_backref) {
                uint64_t running = 0;
                for (auto& part : parts) {
                    part.pos = running;
                    running += part.size;
                }
            }

            std::string filename;
            if (hash_to_name.count(hash)) {
                filename = hash_to_name[hash];
            } else {
                filename = "file_" + std::to_string(hash);
            }

            fs::path p(filename);
            // Sanitize filename: use only the filename component to prevent directory traversal
            std::string safe_name = p.filename().string();
            if (safe_name.empty() || safe_name == "." || safe_name == "..") {
                safe_name = "file_" + std::to_string(hash);
            }
            
            fs::path out_path = out_dir_path / safe_name;
            
            // Resolve to absolute path and check if it is within output_dir
            // Note: weakly_canonical requires file to exist, so we check parent dir
            // Simpler check: ensure out_path starts with out_dir_path
            // But out_dir_path might be relative.
            // Since we constructed out_path using operator/, and safe_name is just a filename,
            // it should be safe unless out_dir_path itself is malicious (which is user input).
            
#ifdef _WIN32
            FILE *out_f_raw = _wfopen(out_path.c_str(), L"wb");
#else
            FILE *out_f_raw = fopen(out_path.c_str(), "wb");
#endif
            if (!out_f_raw) {
                WARNING_PRINT("error: failed to create output file: %s (errno=%d)\n", out_path.string().c_str(), errno);
                continue;
            }
            std::unique_ptr<FILE, void(*)(FILE*)> out_f_guard(out_f_raw, [](FILE* f){ fclose(f); });
            FILE* out_f = out_f_raw;

            for (const auto& part : parts) {
                    if (discovered_blocks.count(part.addr)) {
                    claimed_addrs.insert(part.addr);
                    const auto& meta = discovered_blocks[part.addr];
                    dump_block(out_f, meta.addr, part.pos);
                } else {
                    storage_block sb;
                    if (sb.read_from(f, part.addr)) {
                        claimed_addrs.insert(part.addr);
                        dump_block(out_f, part.addr, part.pos);
                    }
                }
            }
            // fclose(out_f) handled by guard
            recovered_count++;
        }

        for (const auto& [addr, meta] : discovered_blocks) {
            if (claimed_addrs.find(addr) == claimed_addrs.end()) {
                 std::string safe_name = "orphan_" + std::to_string(addr) + ".bin";
                 fs::path out_path = out_dir_path / safe_name;
                 
#ifdef _WIN32
                 FILE *out_f_raw = _wfopen(out_path.c_str(), L"wb");
#else
                 FILE *out_f_raw = fopen(out_path.c_str(), "wb");
#endif
                 if (out_f_raw) {
                     std::unique_ptr<FILE, void(*)(FILE*)> out_f_guard(out_f_raw, [](FILE* f){ fclose(f); });
                     FILE* out_f = out_f_raw;
                     dump_block(out_f, meta.addr, 0);
                     // fclose(out_f) handled by guard
                     recovered_count++;
                 } else {
                     WARNING_PRINT("warning: failed to create orphan file: %s (errno=%d)\n", out_path.string().c_str(), errno);
                 }
            }
        }

        // f_guard will close f automatically
        return recovered_count;
    } catch (const std::exception& e) {
        WARNING_PRINT("error: exception during repair: %s\n", e.what());
        return COMPIO_ERROR;
    } catch (...) {
        WARNING_PRINT("error: unknown exception during repair\n");
        return COMPIO_ERROR;
    }
}

// Auto-batching accessor functions for testing

int compio_is_auto_batching(compio_file *file) {
    if (!file || !file->archive) return 0;
    std::shared_lock<std::shared_mutex> lock(file->archive->mutex);
    return file->is_auto_batching ? 1 : 0;
}

int compio_get_auto_batch_count(compio_file *file) {
    if (!file || !file->archive) return 0;
    std::shared_lock<std::shared_mutex> lock(file->archive->mutex);
    return file->auto_batch_count;
}
