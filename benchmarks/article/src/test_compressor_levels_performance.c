#include "bench_example_api.h"
#include "common_config.h"

#include <limits.h>
#include <stdio.h>

static const char *compressor_name(compio_compression_type type) {
    switch (type) {
    case COMPIO_COMPRESS_DUMMY:
        return "dummy";
    case COMPIO_COMPRESS_ZLIB:
        return "zlib";
    case COMPIO_COMPRESS_LZ4:
        return "lz4";
    case COMPIO_COMPRESS_ZSTD:
        return "zstd";
    case COMPIO_COMPRESS_BROTLI:
        return "brotli";
    default:
        return "unknown";
    }
}

/* ==== Per-engine configuration functions ===
 * Every function below returns one complete configuration. Copy a call under
 * another name and edit the values to get another test; the textual name is
 * used in titles and file prefixes.
 * ============================================
 */
static bench_engine_config configure_engine_compio(const char *name,
                                                    compio_compression_type type,
                                                    int level) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    config.name = name;

    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 acceleration (higher is faster with lower ratio),
     * ZSTD 1..22, BROTLI 0..11. Active per case. */
    bench_compio_config_set_compressor(&config.config.compio, type, level);
    /* Threads for one write-back: 1 keeps every case sequential. */
    config.config.compio.compression_threads = 1;

    /* Allocation group. */
    /* Free-extent strategy: choose BEST_FIT (default), FIRST_FIT, WORST_FIT or
     * NEXT_FIT. Active: BEST_FIT. */
    config.config.compio.allocation_strategy = COMPIO_ALLOC_BEST_FIT;
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_FIRST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_WORST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_NEXT_FIT; */
    /* false by default; true creates sparse files and changes disk metrics. */
    config.config.compio.fill_holes_with_zeros = true;
    /* Auto-compaction threshold in percent: 30 by default, 100 disables it. */
    config.config.compio.fragmentation_threshold = 100;

    /* B-tree and block layout group. */
    config.config.compio.b_tree_degree = 16;
    /* Target block size: 4 KiB. */
    config.config.compio.block_size = 4 * 1024;
    /* Bounds stay wide enough for small writes and tail blocks. */
    config.config.compio.block_size__minimum = 4 * 1024 / 8;
    config.config.compio.block_size__maximum = 4 * 1024 * 8;

    /* Integrity group. */
    /* Block checksum: choose CRC32C or FNV1A (legacy). Active: CRC32C. */
    /* config.config.compio.checksum_type = COMPIO_CHECKSUM_FNV1A; */
    config.config.compio.checksum_type = COMPIO_CHECKSUM_CRC32C;

    /* Cache group. */
    config.config.compio.cache_size__nodes = 1024;
    config.config.compio.cache_size__blocks = 8192;

    /* WAL group. The switch comes first; the rest applies only when WAL is on. */
    /* WAL enabled by default; false is faster but not crash safe. */
    /* WAL off: this test measures compression, not durability. */
    config.config.compio.enable_wal = false;
    /* Auto-batch applies only to WAL commits; ignored while WAL is disabled. */
    config.config.compio.auto_batch_size = 64;
    /* WAL checkpoint size in bytes: 64 MiB by default, 0 means unlimited. */
    config.config.compio.wal_max_size_bytes = 64 * 1024 * 1024;
    /* WAL sync mode: ALWAYS, NORMAL (default) or OFF (no durable commit);
     * ignored with WAL disabled. Active: NORMAL. */
    /* config.config.compio.wal_sync_mode = COMPIO_WAL_SYNC_ALWAYS; */
    /* config.config.compio.wal_sync_mode = COMPIO_WAL_SYNC_OFF; */
    config.config.compio.wal_sync_mode = COMPIO_WAL_SYNC_NORMAL;
    return config;
}

/* (2) Operation configuration functions.
 * Size and position blocks below show one active choice and commented
 * alternatives; keep exactly one block uncommented.
 */
static bench_operation_config configure_operation(bench_operation operation,
                                                  const char *name,
                                                  size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, operation);

    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* 0 inherits; -50 scales; 1000 is exact. Only the value for the selected
     * stop_mode is used. */
    config.operations = 0;
    config.target_bytes = 0;
    /* To change only the active limit, set its value; to switch limit type:
     * config.stop_mode = BENCH_STOP_OPERATIONS;
     * config.operations = 1000;
     * or
     * config.stop_mode = BENCH_STOP_BYTES;
     * config.target_bytes = 8 * 1024 * 1024;
     * Keep only one mode/value pair uncommented; 0 inherits the other value.
     */

    /* Size distribution: FIXED is active. UNIFORM uses [min, max]; GAUSSIAN
     * uses mean/stddev with min < max as a hard clamp; NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the data
     * source size / logical archive size depending on operation. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */
    /*
    config.test.size.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.size.mean = 16 * 1024;
    config.test.size.stddev = 4 * 1024;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */

    /* Writes show compression ratio and compression speed; the following read
     * starts cold and shows decompression speed for the same archive. */
    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Random writes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement =
        operation == BENCH_OP_WRITE ? BENCH_PREPARE_CONTINUE
                                    : BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_random_op_at(
    const char *name, size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    config.name = name;

    /* 0 inherits; -50 scales; 1000 is exact. Only the value for the selected
     * stop_mode is used. */
    config.operations = 0;
    config.target_bytes = 0;
    /* To change only the active limit, set its value; to switch limit type:
     * config.stop_mode = BENCH_STOP_OPERATIONS;
     * config.operations = 1000;
     * or
     * config.stop_mode = BENCH_STOP_BYTES;
     * config.target_bytes = 8 * 1024 * 1024;
     * Keep only one mode/value pair uncommented; 0 inherits the other value.
     */

    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;

    /* Size distribution: FIXED is active. UNIFORM uses [min, max]; GAUSSIAN
     * uses mean/stddev with min < max as a hard clamp; NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the data
     * source size / logical archive size depending on operation. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */
    /*
    config.test.size.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.size.mean = 16 * 1024;
    config.test.size.stddev = 4 * 1024;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */

    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;

    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static int test_compressor_levels(compio_compression_type type, int level) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);
    const size_t blk_io = 2;
    const char *type_name = compressor_name(type);
    char engine_name[64];
    snprintf(engine_name, sizeof(engine_name), "compio_%s_%d_c4k", type_name, level);

    bench_engine_config engines_config[] = {
        configure_engine_compio(engine_name, type, level)
    };
    const size_t engines_num = sizeof(engines_config) / sizeof(engines_config[0]);
    bench_test *tests[engines_num];
    int failures = 0;
#define RUN_OP(test_, name_, operation_)                                       \
    failures += bench_run_operation(                                           \
        test_, configure_operation(operation_, name_, blk_io))
#define RUN_MIX(test_, name_, configure_)                                      \
    failures += bench_run_operation(test_, configure_(name_, blk_io))

    printf("%s\n", test_config.name);
    for (size_t i = 0; i < engines_num; ++i) {
        tests[i] = bench_test_start(test_config, engines_config[i]);
        if (!tests[i]) {
            ++failures;
            continue;
        }
        RUN_OP(tests[i], "write_2k", BENCH_OP_WRITE);
        RUN_OP(tests[i], "read_after_write_2k", BENCH_OP_READ);
        RUN_MIX(tests[i], "rand_op_at_2k", configure_operation_random_op_at);
        RUN_OP(tests[i], "read_after_rand_op_at_2k", BENCH_OP_READ);
        failures += bench_test_end(tests[i]);
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
#undef RUN_MIX
#undef RUN_OP
    return failures > 0;
}

int main(void) {
    compio_compression_type compression_types[] = {
        COMPIO_COMPRESS_DUMMY,
        COMPIO_COMPRESS_ZLIB,
        COMPIO_COMPRESS_LZ4,
        COMPIO_COMPRESS_ZSTD,
        COMPIO_COMPRESS_BROTLI,
    };
    const int *compression_levels[] = {
        (const int[]){0, INT_MIN},
        (const int[]){-1, 1, 3, 6, 9, INT_MIN},
        (const int[]){1, 2, 4, 8, 12, INT_MIN},
        (const int[]){1, 3, 7, 10, 14, 18, 22, INT_MIN},
        (const int[]){0, 2, 5, 8, 11, INT_MIN},
    };

    int failures = 0;

    for (size_t type = 0; type < sizeof(compression_types) /
                                      sizeof(compression_types[0]); ++type) {
        for (size_t level = 0;
             compression_levels[type][level] != INT_MIN; ++level) {
            failures += test_compressor_levels(
                compression_types[type], compression_levels[type][level]);
        }
    }

    return failures > 0;
}
