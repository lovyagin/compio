#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * The workload applies repeated 17 random-operation rounds at each corner of
 * the block-size bounds matrix to expose long-term tree degradation. The fixed
 * config and equal 3-op mix match test_alloc_stability (best fit, thr 100).
 * ============================================
 */
static bench_engine_config configure_engine_compio(const char *name,
                                                   size_t block_size,
                                                   size_t min_percent,
                                                   size_t max_percent) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* Compression, allocation and cache stay fixed: only block bounds move. */
    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 10,
     * matching test_alloc_stability. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 2); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    bench_compio_config_set_compressor(&config.config.compio,
                                       COMPIO_COMPRESS_ZSTD, 10);
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    /* Threads for one write-back: 0 = per hardware thread, 1 here for a fair comparison. */
    config.config.compio.compression_threads = 1;

    /* Allocation group. */
    /* Free-extent strategy: choose BEST_FIT (default), FIRST_FIT, WORST_FIT or
     * NEXT_FIT. Active: BEST_FIT. */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_FIRST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_WORST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_NEXT_FIT; */
    config.config.compio.allocation_strategy = COMPIO_ALLOC_BEST_FIT;
    /* false by default; true creates sparse files and changes disk metrics. */
    config.config.compio.fill_holes_with_zeros = false;
    /* Auto-compaction threshold in percent: 30 by default, 100 disables it. */
    config.config.compio.fragmentation_threshold = 100;

    /* B-tree and block layout group. */
    config.config.compio.b_tree_degree = 16;
    /* Target block size: active per case below. */
    config.config.compio.block_size = (int)block_size;
    /* Bounds stay wide enough for small writes and tail blocks. */
    config.config.compio.block_size__minimum =
        (int)(block_size * min_percent / 100);
    config.config.compio.block_size__maximum =
        (int)(block_size * max_percent / 100);

    /* Integrity group. */
    /* Block checksum: choose CRC32C or FNV1A (legacy). Active: CRC32C. */
    /* config.config.compio.checksum_type = COMPIO_CHECKSUM_FNV1A; */
    config.config.compio.checksum_type = COMPIO_CHECKSUM_CRC32C;

    /* Cache group. */
    config.config.compio.cache_size__nodes = 1024;
    config.config.compio.cache_size__blocks = 8192;

    /* WAL group. The switch comes first; the rest applies only when WAL is on. */
    /* WAL disabled to match test_alloc_stability (false is faster but not
     * crash safe). */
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
static bench_operation_config configure_operation_write(const char *name,
                                                        size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_WRITE);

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

    config.test.prepare_before_measurement = BENCH_PREPARE_CONTINUE;
    return config;
}

static bench_operation_config configure_operation_random_op_at(
    const char *name, size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    config.name = name;
    /* 20% of the suite byte limit per round (17 rounds in main), matching
     * test_alloc_stability. */
    config.operations = 0;
    config.target_bytes = -20;

    /* Equal 3-op mix: read_at is disabled, so only overwrite/insert/delete
     * participate. No delete-heavy mix. */
    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 0.0;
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

static bench_operation_config configure_operation_read(const char *name,
                                                       size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ);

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

    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at(const char *name,
                                                          size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ_AT);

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

    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;

    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static int run_round(bench_test *test, size_t round, size_t blk_io) {
    char name[64];
    int failures = 0;

    snprintf(name, sizeof(name), "equal_3ops_round_%zu", round);
    failures +=
        bench_run_operation(test, configure_operation_random_op_at(name, blk_io));

    snprintf(name, sizeof(name), "read_after_equal_3ops_%zu", round);
    failures += bench_run_operation(test, configure_operation_read(name, blk_io));

    snprintf(name, sizeof(name), "readat_after_equal_3ops_%zu", round);
    failures +=
        bench_run_operation(test, configure_operation_read_at(name, blk_io));

    return failures;
}

/* (3) Test suite. */
static int test_block_bounds_stability(size_t block_size, size_t min_percent,
                                       size_t max_percent) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);
    const size_t blk_io = 2;

    char engine_name[64];
    snprintf(engine_name, sizeof(engine_name),
             "compio_block_%zuk_min%zu_max%zu_stability", block_size / 1024, min_percent,
             max_percent);

    bench_engine_config engines_config[] = {
        configure_engine_compio(engine_name, block_size, min_percent,
                                max_percent),
    };
    const size_t engines_num = sizeof(engines_config) / sizeof(engines_config[0]);
    bench_test *tests[engines_num];

    int failures = 0;
    printf("%s\n", test_config.name);
    for (size_t i = 0; i < engines_num; ++i) {
        tests[i] = bench_test_start(test_config, engines_config[i]);
        if (!tests[i]) {
            ++failures;
            continue;
        }
        failures +=
            bench_run_operation(tests[i], configure_operation_write("write", blk_io));
        for (size_t round = 1; round <= 17; ++round) {
            failures += run_round(tests[i], round, blk_io);
        }
        failures += bench_test_end(tests[i]);
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
    return failures > 0;
}

int main(void) {
    const size_t block_size = 4 * 1024;
    const size_t min_percents[] = {0, 10, 25, 70, 90};
    const size_t max_percents[] = {200, 500, 1000};

    int failures = 0;
    for (size_t i = 0; i < sizeof(min_percents) / sizeof(min_percents[0]); ++i) {
        for (size_t j = 0; j < sizeof(max_percents) / sizeof(max_percents[0]);
             ++j) {
            failures += test_block_bounds_stability(block_size, min_percents[i],
                                                    max_percents[j]);
        }
    }
    return failures > 0;
}
