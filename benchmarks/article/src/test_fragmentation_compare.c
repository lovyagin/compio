#include "bench_example_api.h"
#include "common_config.h"

#include <stdint.h>
#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * stdio_plain is the baseline; compio engines use BEST_FIT, ZSTD, sparse
 * storage and differ only in auto-compaction threshold. Small fixed 20%
 * random rounds force compaction/fragmentation behavior to be visible.
 * ============================================
 */
static bench_engine_config configure_engine_stdio_plain(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_STDIO);

    /* Prefix used for the test title and archive names. */
    config.name = "stdio_plain";

    /* Plain stdio has no tunables. Insert/delete are emulated by shifting the
     * tail through a temporary file; the logical stream stays byte-identical. */
    config.config.stdio.reserved = 0;
    return config;
}

static bench_engine_config configure_engine_compio(
    const char *name, uint8_t fragmentation_threshold) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* Allocation group. */
    /* Free-extent strategy: choose BEST_FIT (default), FIRST_FIT, WORST_FIT or
     * NEXT_FIT. Active: BEST_FIT for every threshold. */
    config.config.compio.allocation_strategy = COMPIO_ALLOC_BEST_FIT;
    /* false by default; true creates sparse files and changes disk metrics. */
    config.config.compio.fill_holes_with_zeros = true;
    /* Auto-compaction threshold in percent: 30 by default, 100 disables it.
     * Active per engine below. */
    config.config.compio.fragmentation_threshold = fragmentation_threshold;

    /* Compression, layout, WAL and cache stay fixed for a fair comparison. */
    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 3. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_DUMMY, 0); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 9); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    bench_compio_config_set_compressor(&config.config.compio,
                                       COMPIO_COMPRESS_ZSTD, 3);
    /* Threads for one write-back: 0 = per hardware thread, 1 here for a fair comparison. */
    config.config.compio.compression_threads = 1;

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
    const char *name, size_t blk_io,
    double overwrite_at, double insert_at, double delete_at) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    config.name = name;
    /* Fixed 20% round: small volume but enough churn to cross thresholds. */
    config.operations = 0;
    config.target_bytes = -20;

    /* 3-op mix: read_at is disabled, so only overwrite/insert/delete
     * participate. Equal weights keep logical size roughly stable; delete-heavy
     * shifts the mix toward shrink and exposes ratio/allocator drift. */
    config.operation_weights.overwrite_at = overwrite_at;
    config.operation_weights.read_at = 0.0;
    config.operation_weights.insert_at = insert_at;
    config.operation_weights.delete_at = delete_at;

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

static int run_round(bench_test *test, const char *prefix, size_t round,
                      size_t blk_io, double overwrite_at, double insert_at,
                      double delete_at) {
    char name[96];
    int failures = 0;

    snprintf(name, sizeof(name), "%s_round_%zu", prefix, round);
    failures += bench_run_operation(
        test, configure_operation_random_op_at(name, blk_io,
                                               overwrite_at, insert_at,
                                               delete_at));

    snprintf(name, sizeof(name), "read_after_%s_%zu", prefix, round);
    failures += bench_run_operation(test, configure_operation_read(name, blk_io));

    snprintf(name, sizeof(name), "readat_after_%s_%zu", prefix, round);
    failures +=
        bench_run_operation(test, configure_operation_read_at(name, blk_io));
    return failures;
}

/* (3) Test suite. */
static int test_fragmentation_compare(void) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(1048576), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 1, 1, UINT64_MAX);
    const size_t blk_io = 2;

    struct {
        const char *name;
        uint8_t threshold;
    } cases[] = {
        {"compio_frag_10_best_fit_sparse_on_stability_c4k", 10},
        {"compio_frag_30_best_fit_sparse_on_stability_c4k", 30},
        {"compio_frag_50_best_fit_sparse_on_stability_c4k", 50},
        {"compio_frag_70_best_fit_sparse_on_stability_c4k", 70},
        {"compio_frag_100_best_fit_sparse_on_stability_c4k", 100},
    };
    struct {
        const char *name;
        double overwrite_at;
        double insert_at;
        double delete_at;
    } mixes[] = {
        /* 3 ops only (read_at is 0): equal weights keep logical size stable. */
        {"equal_3ops", 1.0, 1.0, 1.0},
        /* 3 ops with delete prevalence to expose ratio drift under shrink. */
        {"delete_heavy_3ops", 0.5, 0.5, 1.0},
    };
    const size_t cases_num = sizeof(cases) / sizeof(cases[0]);
    const size_t mixes_num = sizeof(mixes) / sizeof(mixes[0]);
    bench_test *tests[cases_num + 1];

    int failures = 0;
    printf("%s\n", test_config.name);

    tests[0] = bench_test_start(test_config, configure_engine_stdio_plain());
    if (tests[0]) {
        failures += bench_run_operation(
            tests[0], configure_operation_write("write", blk_io));
        for (size_t mix = 0; mix < mixes_num; ++mix) {
            for (size_t round = 1; round <= 15; ++round) {
                failures += run_round(tests[0], mixes[mix].name, round, blk_io,
                                      mixes[mix].overwrite_at,
                                      mixes[mix].insert_at,
                                      mixes[mix].delete_at);
            }
        }
        failures += bench_test_end(tests[0]);
    } else {
        ++failures;
    }
    for (size_t i = 0; i < cases_num; ++i) {
        bench_engine_config engine =
            configure_engine_compio(cases[i].name, cases[i].threshold);
        tests[i + 1] = bench_test_start(test_config, engine);
        if (!tests[i + 1]) {
            ++failures;
            continue;
        }
        failures += bench_run_operation(
            tests[i + 1], configure_operation_write("write", blk_io));
        for (size_t mix = 0; mix < mixes_num; ++mix) {
            for (size_t round = 1; round <= 15; ++round) {
                failures += run_round(tests[i + 1], mixes[mix].name, round, blk_io,
                                      mixes[mix].overwrite_at,
                                      mixes[mix].insert_at,
                                      mixes[mix].delete_at);
            }
        }
        failures += bench_test_end(tests[i + 1]);
    }

    for (size_t i = 0; i < cases_num + 1; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
    return failures > 0;
}

int main(void) {
    return test_fragmentation_compare();
}
