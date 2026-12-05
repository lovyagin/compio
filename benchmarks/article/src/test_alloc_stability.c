#include "bench_example_api.h"
#include "common_config.h"

#include <stdint.h>
#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Allocation strategies x compaction thresholds; workload applies repeated
 * 17 random-operation rounds to expose long-term degradation.
 * ============================================
 */
static bench_engine_config configure_engine_compio(
    const char *name, compio_allocation_strategy strategy,
    bool fill_holes_with_zeros, uint8_t fragmentation_threshold) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    config.name = name;

    /* Allocation group. */
    /* Free-extent strategy: choose BEST_FIT (default), FIRST_FIT, WORST_FIT or
     * NEXT_FIT. Active per engine below. */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_FIRST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_WORST_FIT; */
    /* config.config.compio.allocation_strategy = COMPIO_ALLOC_NEXT_FIT; */
    config.config.compio.allocation_strategy = strategy;
    /* false by default; true creates sparse files and changes disk metrics. */
    config.config.compio.fill_holes_with_zeros = fill_holes_with_zeros;
    /* Auto-compaction threshold in percent: 30 by default, 100 disables it.
     * Active per engine below. */
    config.config.compio.fragmentation_threshold = fragmentation_threshold;

    /* Compression, layout, WAL and cache stay fixed for a fair comparison. */
    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 10. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 9); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    bench_compio_config_set_compressor(&config.config.compio,
                                       COMPIO_COMPRESS_ZSTD, 10);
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
     * source size for WRITE. */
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

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Writes continue from the previous position; final flush stays measured. */
    config.test.prepare_before_measurement = BENCH_PREPARE_CONTINUE;
    return config;
}

static bench_operation_config configure_operation_random_op_at(
    const char *name, size_t blk_io,
    double overwrite_at, double insert_at, double delete_at) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* 0 inherits; -50 scales; 1000 is exact. Only the value for the selected
     * stop_mode is used. */
    config.operations = 0;
    /* Fixed 20% budget per round (17 rounds in main): enough churn to expose
     * allocator/compaction drift. */
    config.target_bytes = -20;
    /* To change only the active limit, set its value; to switch limit type:
     * config.stop_mode = BENCH_STOP_OPERATIONS;
     * config.operations = 1000;
     * or
     * config.stop_mode = BENCH_STOP_BYTES;
     * config.target_bytes = 8 * 1024 * 1024;
     * Keep only one mode/value pair uncommented; 0 inherits the other value.
     */

    /* 3-op mix: read_at is disabled, so only overwrite/insert/delete
     * participate. Equal weights keep logical size roughly stable; delete-heavy
     * shifts the mix toward shrink. */
    config.operation_weights.overwrite_at = overwrite_at;
    config.operation_weights.read_at = 0.0;
    config.operation_weights.insert_at = insert_at;
    config.operation_weights.delete_at = delete_at;

    /* Size distribution: FIXED is active. UNIFORM uses [min, max]; GAUSSIAN
     * uses mean/stddev with min < max as a hard clamp; NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the
     * logical archive size for RANDOM_AT. */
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

    /* Position distribution for *_AT operations: UNIFORM is active. FIXED uses
     * value, GAUSSIAN uses mean/stddev with min < max as a hard clamp, and NONE
     * is an alias for FIXED. percent=false means bytes, percent=true means
     * percent of the logical archive size. */
    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false (local draws step from the previous
     * position); this test keeps the default, so the pattern is unchanged.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.archive_position.mean = 50;
    config.test.archive_position.stddev = 10;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;
    */

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Random writes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read(const char *name,
                                                       size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ);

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
     * FIXED. percent=false means bytes, percent=true means percent of the
     * logical archive size for READ. */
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

    /* Data classes are not applicable to READ; the global mix is ignored. The
     * source data is still selected by the preceding write operation. Reopen
     * drops caches so reads start cold. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at(const char *name,
                                                          size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ_AT);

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
     * FIXED. percent=false means bytes, percent=true means percent of the
     * logical archive size for READ_AT. */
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

    /* Position distribution for *_AT operations: UNIFORM is active. FIXED uses
     * value, GAUSSIAN uses mean/stddev with min < max as a hard clamp, and NONE
     * is an alias for FIXED. percent=false means bytes, percent=true means
     * percent of the logical archive size. */
    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false (local draws step from the previous
     * position); this test keeps the default, so the pattern is unchanged.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.archive_position.mean = 50;
    config.test.archive_position.stddev = 10;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;
    */

    /* Data classes are not applicable to READ_AT; the source archive is
     * already written. Reopen drops caches so reads start cold. */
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
static int test_alloc_stability(void) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);
    const size_t blk_io = 2;

    struct {
        const char *name;
        compio_allocation_strategy strategy;
        bool fill_holes_with_zeros;
        uint8_t threshold;
    } engines[] = {
        {"compio_best_fit_sparse_off_thr30_stability_c4k",
         COMPIO_ALLOC_BEST_FIT, false, 30},
        {"compio_best_fit_sparse_on_thr30_stability_c4k",
         COMPIO_ALLOC_BEST_FIT, true, 30},
        {"compio_first_fit_sparse_off_thr30_stability_c4k",
         COMPIO_ALLOC_FIRST_FIT, false, 30},
        {"compio_first_fit_sparse_on_thr30_stability_c4k",
         COMPIO_ALLOC_FIRST_FIT, true, 30},
        {"compio_worst_fit_sparse_off_thr30_stability_c4k",
         COMPIO_ALLOC_WORST_FIT, false, 30},
        {"compio_worst_fit_sparse_on_thr30_stability_c4k",
         COMPIO_ALLOC_WORST_FIT, true, 30},
        {"compio_next_fit_sparse_off_thr30_stability_c4k",
         COMPIO_ALLOC_NEXT_FIT, false, 30},
        {"compio_next_fit_sparse_on_thr30_stability_c4k",
         COMPIO_ALLOC_NEXT_FIT, true, 30},
        {"compio_best_fit_sparse_off_thr100_stability_c4k",
         COMPIO_ALLOC_BEST_FIT, false, 100},
        {"compio_best_fit_sparse_on_thr100_stability_c4k",
         COMPIO_ALLOC_BEST_FIT, true, 100},
        {"compio_first_fit_sparse_off_thr100_stability_c4k",
         COMPIO_ALLOC_FIRST_FIT, false, 100},
        {"compio_first_fit_sparse_on_thr100_stability_c4k",
         COMPIO_ALLOC_FIRST_FIT, true, 100},
        {"compio_worst_fit_sparse_off_thr100_stability_c4k",
         COMPIO_ALLOC_WORST_FIT, false, 100},
        {"compio_worst_fit_sparse_on_thr100_stability_c4k",
         COMPIO_ALLOC_WORST_FIT, true, 100},
        {"compio_next_fit_sparse_off_thr100_stability_c4k",
         COMPIO_ALLOC_NEXT_FIT, false, 100},
        {"compio_next_fit_sparse_on_thr100_stability_c4k",
         COMPIO_ALLOC_NEXT_FIT, true, 100},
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
        /* Continuation after delete-heavy: insert prevalence to see recovery. */
        {"insert_heavy_3ops", 0.5, 1.0, 0.5},
    };
    const size_t engines_num = sizeof(engines) / sizeof(engines[0]);
    const size_t mixes_num = sizeof(mixes) / sizeof(mixes[0]);
    bench_test *tests[engines_num];

    int failures = 0;
    printf("%s\n", test_config.name);
    for (size_t i = 0; i < engines_num; ++i) {
        bench_engine_config engine =
            configure_engine_compio(engines[i].name, engines[i].strategy,
                                    engines[i].fill_holes_with_zeros,
                                    engines[i].threshold);
        tests[i] = bench_test_start(test_config, engine);
        if (!tests[i]) {
            ++failures;
            continue;
        }
        failures +=
            bench_run_operation(tests[i], configure_operation_write("write", blk_io));
        for (size_t mix = 0; mix < mixes_num; ++mix) {
            for (size_t round = 1; round <= 17; ++round) {
                failures += run_round(tests[i], mixes[mix].name, round, blk_io,
                                      mixes[mix].overwrite_at,
                                      mixes[mix].insert_at,
                                      mixes[mix].delete_at);
            }
        }
        failures += bench_test_end(tests[i]);
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
    return failures > 0;
}

int main(void) {
    return test_alloc_stability();
}
