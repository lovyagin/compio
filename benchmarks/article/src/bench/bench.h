/**
 * @file bench.h
 * @brief Low-level C benchmark API for archive engines.
 *
 * The API keeps the caller in control: archives, operations and engine
 * configuration are explicit C data. The high-level run helper lives in
 * bench_run.h.
 *
 * Engines:
 *   BENCH_ENGINE_COMPIO         native compio archive
 *   BENCH_ENGINE_STDIO          plain stdio container (no compression)
 *   BENCH_ENGINE_ZRAN           gzip stream + zran index
 *   BENCH_ENGINE_SEEKABLE_ZSTD  zstd seekable format
 *
 * Operation support:
 *
 *   operation             compio  stdio  zran  seekable zstd
 *   --------------------- ------- ------ ----- ---------------
 *   BENCH_OP_WRITE        yes     yes    yes1  yes1
 *   BENCH_OP_READ         yes     yes    yes   yes
 *   BENCH_OP_OVERWRITE_AT yes     yes    no    no
 *   BENCH_OP_READ_AT      yes     yes    yes   yes
 *   BENCH_OP_INSERT_AT    yes     yes    no    no
 *   BENCH_OP_DELETE_AT    yes     yes    no    no
 *
 *   1) Only while the archive is still open for writing. Calling
 *      bench_archive_rewind() or bench_archive_reopen() finalizes a streaming
 *      writer for zran and seekable zstd; writing after that is unsupported.
 */

#ifndef ARTICLE_BENCH_H
#define ARTICLE_BENCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compio.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Size of an operation, in bytes. */
typedef uint64_t bench_data_size;
/** Position inside a logical file, in bytes. Negative values are invalid. */
typedef int64_t bench_file_position;

/** Common return codes used by the whole API. */
typedef enum bench_status {
    BENCH_OK = 0,
    BENCH_ERROR = -1,
    BENCH_UNSUPPORTED = -2,
    BENCH_INVALID_ARGUMENT = -3,
    BENCH_IO_ERROR = -4,
    BENCH_NO_MEMORY = -5
} bench_status;

/** Engine selector. */
typedef enum bench_engine {
    BENCH_ENGINE_COMPIO = 0,
    BENCH_ENGINE_STDIO = 1,
    BENCH_ENGINE_ZRAN = 2,
    BENCH_ENGINE_SEEKABLE_ZSTD = 3
} bench_engine;

/** Operation selector. */
typedef enum bench_operation {
    BENCH_OP_WRITE = 0,           /**< Write at the current position. */
    BENCH_OP_READ = 1,            /**< Read at the current position. */
    BENCH_OP_OVERWRITE_AT = 2,    /**< Write size bytes at pos. */
    BENCH_OP_READ_AT = 3,         /**< Read size bytes at pos. */
    BENCH_OP_INSERT_AT = 4,       /**< Insert size bytes at pos, shifting the tail. */
    BENCH_OP_DELETE_AT = 5,       /**< Delete size bytes at pos; buffer is ignored. */
    BENCH_OP_RANDOM_AT = 6        /**< Pick one *_at operation per iteration by weight. */
} bench_operation;

/**
 * @brief Configuration for the compio engine.
 *
 * The fields keep compio's native names so an ablation can copy values
 * directly from compio.h. Start with bench_compio_config_default().
 */
typedef struct bench_compio_config {
    /**
     * Compression implementation and level.
     * Default: LZ4 at its default level.
     * Variants: COMPIO_COMPRESS_DUMMY (store), ZLIB (1..9), LZ4 (1..12),
     * ZSTD (1..22), BROTLI (0..11). Use
     * bench_compio_config_set_compressor() for the level argument.
     */
    compio_compressor compressor;

    /**
     * Threads used to compress the blocks of one write-back.
     * Default: 0 (one per hardware thread). Set to 1 for single-threaded runs.
     */
    int compression_threads;

    /**
     * B-tree branching factor. Larger values reduce tree depth.
     * Default: 16. 0 means auto-detect when opening.
     */
    int b_tree_degree;

    /**
     * Target uncompressed block size in bytes.
     * Default: 16 KiB. 0 means auto-detect when opening.
     */
    int block_size;

    /**
     * Minimum uncompressed block size in bytes.
     * Default: 512 B. Try 4 KiB for less block-header overhead.
     */
    int block_size__minimum;

    /**
     * Maximum uncompressed block size in bytes.
     * Default: 256 KiB. Try 64 KiB for lower random-read latency.
     */
    int block_size__maximum;

    /**
     * Maximum number of B-tree index nodes kept in memory.
     * Default: 1024. 0 disables the node cache.
     */
    int cache_size__nodes;

    /**
     * Maximum number of storage blocks kept in memory.
     * Default: 8192. Try 64 for a tiny cache.
     */
    int cache_size__blocks;

    /**
     * Free-space selection policy.
     * Default: COMPIO_ALLOC_BEST_FIT.
     * Variants: COMPIO_ALLOC_FIRST_FIT, WORST_FIT, NEXT_FIT.
     */
    compio_allocation_strategy allocation_strategy;

    /**
     * Give freed ranges back to the filesystem (zeros or punched holes).
     * Default: false. true reduces disk usage and creates sparse files, but
     * adds work to delete/overwrite/insert benchmarks.
     */
    bool fill_holes_with_zeros;

    /**
     * Automatic compaction threshold as a percentage of free space.
     * Default: 30. Lower values compact earlier; 100 disables compaction.
     */
    uint8_t fragmentation_threshold;

    /**
     * Initial files-table capacity. Default: COMPIO_MAX_FILES.
     * 0 also uses COMPIO_MAX_FILES.
     */
    int max_files;

    /**
     * Force a WAL checkpoint after this many bytes.
     * Default: 64 MiB. 0 means unlimited.
     */
    uint64_t wal_max_size_bytes;

    /**
     * Checksum algorithm stored in block headers.
     * Default: COMPIO_CHECKSUM_CRC32C. Alternative: COMPIO_CHECKSUM_FNV1A.
     */
    compio_checksum_type checksum_type;

    /**
     * WAL fsync policy; ignored when enable_wal is false.
     * Default: COMPIO_WAL_SYNC_NORMAL.
     * Variants: COMPIO_WAL_SYNC_ALWAYS (safest), NORMAL, OFF (fastest).
     */
    compio_wal_sync_mode wal_sync_mode;

    /**
     * Number of consecutive writes automatically batched.
     * Default: 8. 0 disables batching.
     */
    int auto_batch_size;

    /**
     * Enable the write-ahead log.
     * Default: true. false is benchmark-only and not crash safe.
     */
    bool enable_wal;
} bench_compio_config;

/**
 * @brief Install a compressor by type and level.
 *
 * COMPIO_COMPRESS_CUSTOM cannot be constructed here; set config->compressor
 * manually for a custom compressor.
 */
int bench_compio_config_set_compressor(bench_compio_config *config,
                                       compio_compression_type type, int level);

/** Plain stdio engine configuration. It has no tunables. */
typedef struct bench_stdio_config {
    int reserved; /**< Reserved; must be zero. */
} bench_stdio_config;

/** Configuration for the gzip + zran engine. */
typedef struct bench_zran_config {
    /**
     * zlib level: 0 = store, 1 = fastest, 9 = best.
     * Default: -1 (Z_DEFAULT_COMPRESSION).
     */
    int compression_level;

    /**
     * Approximate uncompressed distance between access points, in bytes.
     * Each point costs about 32 KiB of RAM. Default: 16 KiB.
     * Try 1 << 14 (16 KiB) or 1 << 16 (64 KiB).
     */
    uint64_t access_point_interval;
} bench_zran_config;

/** Configuration for the zstd seekable-format engine. */
typedef struct bench_seekable_zstd_config {
    /**
     * zstd level: 1 = fastest, 19 = best ratio.
     * Default: 1.
     */
    int compression_level;

    /** Non-zero enables per-frame checksums. Default: 0. */
    int checksum_flag;

    /**
     * Maximum uncompressed frame size in bytes. Default: 16 KiB.
     * 0 uses the library default (2 GiB). Smaller frames improve random-read
     * latency but reduce the compression ratio.
     */
    unsigned max_frame_size;
} bench_seekable_zstd_config;

/** Engine-specific fields. Select the member matching the chosen engine. */
typedef union bench_engine_config_data {
    bench_compio_config compio;
    bench_stdio_config stdio;
    bench_zran_config zran;
    bench_seekable_zstd_config seekable_zstd;
} bench_engine_config_data;

/**
 * @brief Configuration for one engine, including its textual name.
 *
 * name is used by the example layer for titles and archive prefixes. The
 * low-level engines only read the matching field inside config.
 */
typedef struct bench_engine_config {
    const char *name;
    bench_engine engine;
    bench_engine_config_data config;
} bench_engine_config;

/** Opaque archive handle. */
typedef struct bench_archive bench_archive;

/**
 * @brief Fill a compio configuration with library defaults.
 */
void bench_compio_config_default(bench_compio_config *config);

/**
 * @brief Fill a stdio configuration with defaults.
 */
void bench_stdio_config_default(bench_stdio_config *config);

/**
 * @brief Fill a zran configuration with defaults (zlib level -1, 16 KiB span).
 */
void bench_zran_config_default(bench_zran_config *config);

/**
 * @brief Fill a seekable-zstd configuration with defaults (level 1, no checksum).
 */
void bench_seekable_zstd_config_default(bench_seekable_zstd_config *config);

/**
 * @brief Fill the configuration for a specific engine.
 *
 * This is the preferred initializer. Afterwards edit the matching field inside
 * config (for example config->config.compio); see bench_compio_config,
 * bench_zran_config, and bench_seekable_zstd_config for copy-paste snippets.
 */
void bench_engine_config_default(bench_engine engine, bench_engine_config *config);

/**
 * @brief Same as bench_engine_config_default(), with the config first to match
 *        the copy-paste example configuration functions.
 */
void bench_engine_config_init(bench_engine_config *config, bench_engine engine);

/**
 * @brief Create a new archive for writing.
 *
 * Existing files at path are truncated. For compio a .wal sidecar may also be
 * created. Returns NULL on error.
 */
bench_archive *bench_archive_create(const char *path, bench_engine engine,
                                    const bench_engine_config *config);

/**
 * @brief Rewind the logical read cursor to the beginning.
 *
 * For streaming writers (zran, seekable zstd) this finalizes the stream the
 * first time it is called. After that, append/overwrite/insert/delete become
 * unsupported for those two engines.
 */
int bench_archive_rewind(bench_archive *archive);

/**
 * @brief Close and reopen the archive without truncating it.
 *
 * Error counters are cumulative, but engine buffers and caches are dropped.
 * For streaming engines the writer is finalized first, so reopened archives
 * are read-only in practice.
 */
int bench_archive_reopen(bench_archive *archive);

/**
 * @brief Close and remove the archive and any sidecar files.
 *
 * Safe to call with NULL. Returns BENCH_OK when the archive was removed or did
 * not exist.
 */
int bench_archive_delete(bench_archive *archive);

/**
 * @brief Close the archive without deleting it.
 *
 * Safe to call with NULL.
 */
int bench_archive_close(bench_archive *archive);

/**
 * @brief Perform one benchmark operation.
 *
 * @param archive  Opened archive.
 * @param engine   Must match the engine the archive was opened with.
 * @param type     Operation.
 * @param size     Number of bytes to read/write/insert/delete.
 * @param pos      File position for *_AT operations. Ignored by WRITE/READ.
 * @param buffer   Source/destination buffer. May be NULL for delete.
 *
 * @return BENCH_OK, BENCH_UNSUPPORTED for an unsupported engine/operation
 *         pair, or another negative bench_status value on failure.
 *
 * Buffer ownership stays with the caller. The API never retains the pointer.
 */
int bench_op(bench_archive *archive, bench_engine engine, bench_operation type,
             bench_data_size size, bench_file_position pos, void *buffer);

/** Archive state snapshot. All byte counts are absolute, not deltas. */
typedef struct bench_archive_state {
    uint64_t io_read_bytes;       /**< Bytes requested by read operations. */
    uint64_t io_written_bytes;    /**< Bytes written/inserted/deleted by operations. */
    uint64_t uncompressed_bytes;  /**< Logical size of the benchmark file. */
    uint64_t compressed_bytes;    /**< Compressed data payload. */
    uint64_t metadata_bytes;      /**< Index/header/frame-table overhead (best effort). */
    uint64_t archive_bytes;       /**< st_size of the archive file. */
    uint64_t disk_bytes;          /**< Allocated disk space (st_blocks * 512). */
    /**
     * Unused bytes still owned by the archive allocator. For compio this is
     * the sum of free extents; other engines keep it at zero.
     */
    uint64_t free_bytes;

    /**
     * Filesystem holes not charged to disk: archive_bytes - disk_bytes.
     * archive_bytes is st_size while disk_bytes is st_blocks * 512, so a
     * sparse file with an unallocated tail contributes those bytes here.
     * Units are bytes; zero means the file is fully allocated.
     */
    uint64_t sparse_hole_bytes;

    /**
     * Block-cache hit ratio observed since the engine was opened/reset, in
     * [0, 1]. Zero for engines without a block cache or with no accesses.
     */
    double cache_hit_ratio;
    double elapsed_seconds;       /**< Seconds since creation/reset, sampled after the engine's final flush. */
} bench_archive_state;

/**
 * @brief Read the current archive state.
 *
 * I/O counters and the uncompressed size are updated eagerly after each
 * operation. The filesystem and metadata fields are refreshed lazily by this
 * call and may be more expensive, especially for compio and zran, where an
 * index/header scan is required.
 *
 * For compio this function flushes pending writes first so that archive_bytes
 * and disk_bytes describe the on-disk state. The timer is sampled after that
 * flush and before the metric scan, so the flush is included in the measured
 * batch when get_state() is used as the final sample and the scan is not.
 *
 * The compressed/metadata split is best effort:
 *   - stdio: compressed = file size, metadata = 0.
 *   - compio: payload blocks are summed, free allocator space is subtracted
 *     from the file size to estimate headers/index/metadata.
 *   - zran: compressed = gzip file size, metadata = 0 (the zran access-point
 *     index is rebuilt in RAM and is not stored in the archive).
 *   - seekable zstd: compressed = sum of frame compressed sizes,
 *     metadata = file size minus the frames (seek table and skippable data).
 */
int bench_archive_get_state(bench_archive *archive, bench_archive_state *state);

/** Reset the timer used by elapsed_seconds. */
void bench_archive_reset_timer(bench_archive *archive);

/** Mean, standard error, min, and max of one state field. */
typedef struct bench_value_stats {
    double mean;
    double standard_error; /**< Sample standard deviation / sqrt(samples). */
    double min;
    double max;
    size_t samples;
} bench_value_stats;

/**
 * One measurement sample: the state after one batch plus the metrics derived
 * from that batch. Keeping every sample lets the caller inspect the raw values
 * before looking at the mean and standard error.
 */
typedef struct bench_test_sample {
    bench_archive_state state;

    /** Bytes read plus bytes written during this batch. */
    uint64_t io_bytes;

    /** Number of I/O operations executed during this batch. */
    uint64_t io_operations;

    /** io_bytes / state.elapsed_seconds (0 when elapsed time is 0). */
    double io_bytes_per_second;

    /** io_operations / state.elapsed_seconds (0 when elapsed time is 0). */
    double io_operations_per_second;

    /** state.uncompressed_bytes / state.archive_bytes. */
    double compression_efficiency;

    /** state.uncompressed_bytes / state.disk_bytes (allocated space). */
    double compression_efficiency_actual;

    /** state.metadata_bytes / state.archive_bytes. */
    double metadata_overhead;

    /** state.metadata_bytes / state.disk_bytes (allocated space). */
    double metadata_overhead_actual;

    /**
     * Unused allocator space relative to logical size:
     * state.free_bytes / state.uncompressed_bytes. Zero denominator gives 0.
     */
    double free_space_ratio;

    /**
     * Allocator free space relative to the container size:
     * state.free_bytes / state.archive_bytes, clamped to [0, 1]. This is the
     * per-sample value that maps to compio's fragmentation_threshold.
     */
    double allocator_fragmentation;

    /**
     * Filesystem holes relative to allocated disk space:
     * state.sparse_hole_bytes / state.disk_bytes. Zero denominator gives 0.
     */
    double sparse_hole_ratio;

    /** state.cache_hit_ratio (0 when there were no cache accesses). */
    double cache_hit_ratio;
} bench_test_sample;

/** Mean/standard error/min/max of every derived metric. */
typedef struct bench_test_metrics {
    bench_value_stats io_bytes;
    bench_value_stats io_operations;
    bench_value_stats io_bytes_per_second;
    bench_value_stats io_operations_per_second;
    bench_value_stats compression_efficiency;
    bench_value_stats compression_efficiency_actual;
    bench_value_stats metadata_overhead;
    bench_value_stats metadata_overhead_actual;
    bench_value_stats free_space_ratio;
    bench_value_stats allocator_fragmentation;
    bench_value_stats sparse_hole_ratio;
    bench_value_stats cache_hit_ratio;
} bench_test_metrics;

/**
 * Distribution used by the random helpers and the high-level test runner.
 *
 * BENCH_RANDOM_FIXED is the "non-random" mode requested for repeatable runs:
 * every draw returns spec->value. BENCH_RANDOM_UNIFORM uses [min, max].
 * BENCH_RANDOM_GAUSSIAN uses Gaussian(mean, stddev), optionally clamped.
 */
typedef enum bench_random_distribution {
    BENCH_RANDOM_UNIFORM = 0, /**< Uniform in [min, max]. */
    BENCH_RANDOM_GAUSSIAN = 1, /**< Gaussian(mean, stddev), optional clamp. */
    BENCH_RANDOM_FIXED = 2 /**< Always return value (non-random). */
} bench_random_distribution;

/** Alias for readers who prefer the word "none" over "fixed". */
#define BENCH_RANDOM_NONE BENCH_RANDOM_FIXED

/**
 * @brief Description of one random quantity.
 *
 * Fields used by each kind:
 *   FIXED:    value
 *   UNIFORM:  min, max
 *   GAUSSIAN: mean, stddev, and optional min/max clamps
 *
 * If percent is true, value/min/max/mean/stddev are interpreted as percentages
 * of the reference size passed to the random function. For example, to read a
 * random 1-5% of the logical file:
 *
 *   bench_random_spec spec = {
 *       .kind = BENCH_RANDOM_UNIFORM,
 *       .value = 0.0,
 *       .min = 1.0, .max = 5.0,
 *       .mean = 0.0, .stddev = 0.0,
 *       .percent = true,
 *   };
 *
 * A repeatable 16 KiB block:
 *
 *   bench_random_spec spec = {
 *       .kind = BENCH_RANDOM_FIXED,
 *       .value = 16 * 1024,
 *       .percent = false,
 *   };
 *
 * With percent == false the values are absolute byte counts.
 *
 * For Gaussian specs min < max enables a hard clamp. With the default zeros
 * (or any reversed range) no clamp is applied. The random helper still clamps
 * byte counts and positions to the valid file range.
 *
 * For *_AT positions local_probability > 0 enables locality: that share of
 * draws is previous_position + step instead of the global distribution. Both
 * local_kind values are implemented: UNIFORM draws step in
 * [-local_span, local_span], GAUSSIAN draws it with local_span as stddev.
 * local_span is in bytes with percent=false and in percent of the logical
 * archive size with percent=true; it is independent of the global min/max.
 * A local draw is a cache hit with roughly local_probability; a global draw
 * adds about cache_blocks * block_size / archive_size.
 *
 * Set local_fixed to keep local draws in a non-drifting hot window centred in
 * the file instead of stepping from the previous position. This is meant for
 * cache experiments where the working set must stay bounded.
 */
typedef struct bench_random_spec {
    bench_random_distribution kind;
    double value; /**< Fixed value for BENCH_RANDOM_FIXED. */
    double min;
    double max;
    double mean;
    double stddev;
    bool percent;
    double local_probability; /**< Share of position draws near the previous one. */
    double local_span; /**< +/- span for UNIFORM, stddev for GAUSSIAN. */
    bench_random_distribution local_kind; /**< Distribution of the local step. */
    bool local_fixed; /**< true: non-drifting hot window at the file centre. */
} bench_random_spec;

/**
 * @brief Relative weights for BENCH_OP_RANDOM_AT.
 *
 * Values must be non-negative and at least one must be positive. Weights are
 * normalized on every choice; zero means the operation is never selected.
 */
typedef struct bench_operation_weights {
    double overwrite_at;
    double read_at;
    double insert_at;
    double delete_at;
} bench_operation_weights;

/** Opaque Mersenne Twister generator. */
typedef struct bench_rng bench_rng;

/** Create a generator. Returns NULL on allocation failure. */
bench_rng *bench_rng_create(uint64_t seed);

/** Destroy a generator. Safe with NULL. */
void bench_rng_destroy(bench_rng *rng);


/**
 * @brief Random byte count or position clamped to [0, logical_size].
 *
 * With spec->percent == true the spec values are percentages of logical_size.
 * The limit itself is allowed: it is the EOF position / empty tail size.
 */
uint64_t bench_random_size(bench_rng *rng, const bench_random_spec *spec,
                           uint64_t logical_size);

/**
 * @brief Draw one *_AT position, optionally near the previous position.
 *
 * previous_position == UINT64_MAX forces the first draw to use the global
 * distribution. The result is clamped to [0, logical_size].
 */
uint64_t bench_random_position(bench_rng *rng, const bench_random_spec *spec,
                               uint64_t logical_size,
                               uint64_t previous_position);

/**
 * @brief Pick one *_at operation using relative weights.
 *
 * Returns BENCH_OK and writes the selected operation, or
 * BENCH_INVALID_ARGUMENT for bad arguments or all-zero weights.
 */
int bench_random_choose(bench_rng *rng, const bench_operation_weights *weights,
                        bench_operation *operation);

/** Number of file entries that can be registered in one data set. */
#define BENCH_DATA_MAX_FILES 32

/** Expected compressibility class of a registered source file. */
typedef enum bench_data_kind {
    BENCH_DATA_GOOD = 0,         /**< Compresses well (text, XML, source). */
    BENCH_DATA_BAD = 1,          /**< Compresses poorly (binary/container data). */
    BENCH_DATA_INCOMPRESSIBLE = 2 /**< Already random/compressed data. */
} bench_data_kind;

/**
 * Fixed-size list of source files grouped by expected compressibility.
 *
 * The set only stores pointers. Add paths that remain valid for the lifetime
 * of the data source.
 */
typedef struct bench_data_set {
    size_t count;
    const char *paths[BENCH_DATA_MAX_FILES];
    bench_data_kind kinds[BENCH_DATA_MAX_FILES];
} bench_data_set;

/** Initialize an empty data set. */
void bench_data_set_init(bench_data_set *set);

/**
 * Register one file. Returns BENCH_OK, BENCH_INVALID_ARGUMENT for bad
 * arguments, or BENCH_NO_MEMORY when BENCH_DATA_MAX_FILES is exceeded.
 */
int bench_data_set_add(bench_data_set *set, const char *path,
                       bench_data_kind kind);

/** Relative probability of selecting each data class. */
typedef struct bench_data_probabilities {
    double good;
    double bad;
    double incompressible;
    double zeros;
} bench_data_probabilities;

/**
 * Data provider for write operations.
 *
 * Each fill selects one class according to the normalized probabilities and
 * returns the requested number of bytes from a registered file of that class.
 * File positions advance sequentially and wrap at EOF; there is no random
 * position selection inside a source file. Zeros are generated in memory.
 */
typedef struct bench_data_source bench_data_source;

/**
 * @brief Open all registered files and create a data source.
 *
 * The four probabilities must be non-negative and their sum must be positive.
 * A class with non-zero probability must have at least one registered file,
 * except for zeros. Returns NULL on error.
 */
bench_data_source *bench_data_source_create(const bench_data_set *set,
                                            const bench_data_probabilities *p,
                                            uint64_t seed);

/** Close files and free the source. Safe with NULL. */
void bench_data_source_destroy(bench_data_source *source);

/**
 * @brief Fill buffer with the next data block.
 *
 * @return BENCH_OK, or an I/O/argument error. The buffer must hold size bytes.
 */
int bench_data_source_fill(bench_data_source *source, void *buffer,
                           uint64_t size);

/** Total size of all registered files, in bytes. Returns 0 for NULL. */
uint64_t bench_data_source_size(const bench_data_source *source);

/** Independent RNG stream identifiers derived from one experiment seed. */
typedef enum bench_seed_stream {
    BENCH_SEED_DATA = 0,
    BENCH_SEED_SIZE = 1,
    BENCH_SEED_POSITION = 2,
    BENCH_SEED_OPERATION = 1024
} bench_seed_stream;

/** Derive a repeatable stream seed from one base experiment seed. */
uint64_t bench_derive_seed(uint64_t base_seed, unsigned stream);

/** Stable lowercase names for output. */
const char *bench_engine_name(bench_engine engine);
const char *bench_operation_name(bench_operation operation);

/** True for operations that consume bytes from a data source. */
int bench_operation_uses_data(bench_operation operation);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ARTICLE_BENCH_H */
