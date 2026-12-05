#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Every function below has no parameters and returns one complete
 * configuration. Copy a function under another name and edit the values to
 * get another test; the textual name is used in titles and file prefixes.
 * ============================================
 */
static bench_engine_config configure_engine_compio_zstd(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    config.name = "compio_zstd_c4k";

    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 10. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 2); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZSTD, 10);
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
    config.config.compio.fill_holes_with_zeros = true;
    /* Auto-compaction threshold in percent: 30 by default, 100 disables it. */
    config.config.compio.fragmentation_threshold = 100;

    /* Integrity group. */
    /* Block checksum: choose CRC32C or FNV1A (legacy). Active: CRC32C. */
    /* config.config.compio.checksum_type = COMPIO_CHECKSUM_FNV1A; */
    config.config.compio.checksum_type = COMPIO_CHECKSUM_CRC32C;

    /* B-tree and block layout group. */
    config.config.compio.b_tree_degree = 16;
    /* Target block size: 4 KiB. */
    config.config.compio.block_size = 4 * 1024;
    /* Bounds stay wide enough for small writes and tail blocks. */
    config.config.compio.block_size__minimum = 4 * 1024 / 8;
    config.config.compio.block_size__maximum = 4 * 1024 * 8;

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

static bench_engine_config configure_engine_zstd_seekable(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_SEEKABLE_ZSTD);

    /* Prefix used for the test title and archive names. */
    config.name = "zstd_seekable";

    /* ZSTD level: 1 = fastest, 22 = best ratio. Active: 10. */
    /* config.config.seekable_zstd.compression_level = 1; */
    /* config.config.seekable_zstd.compression_level = 22; */
    config.config.seekable_zstd.compression_level = 10;

    /* Maximum frame size: 16 KiB by default, 32 KiB here to match the
     * compio block size. Smaller frames make random reads faster but add
     * seek-table and frame-header overhead. */
    config.config.seekable_zstd.max_frame_size = 32 * 1024;

    /* Checksum flag: 0 disables per-frame checksums, 1 enables them. */
    config.config.seekable_zstd.checksum_flag = 0;
    return config;
}

/* (2) Operation configuration functions.
 * Size and position blocks below show one active choice and commented
 * alternatives; keep exactly one block uncommented.
 */
static bench_operation_config configure_operation_write(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_WRITE);

    config.name = "write_2k";

    /* 0 inherits; -50 scales; 1000 is exact. Only the value for the selected
     * stop_mode is used. */
    config.operations = 0;
    config.target_bytes = 0;

    /* Size distribution: FIXED is active. percent=false means bytes. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */

    config.override_probabilities = false;

    /* Writes continue from the previous position; final flush stays measured. */
    config.test.prepare_before_measurement = BENCH_PREPARE_CONTINUE;
    return config;
}

static bench_operation_config configure_operation_read(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ);

    config.name = "read_2k";

    config.operations = 0;
    config.target_bytes = 0;

    /* Size distribution: FIXED is active. percent=false means bytes. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;

    /* Reopen drops caches so reads start cold. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at4(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ_AT);

    config.name = "read_at_4k";

    config.operations = 0;
    config.target_bytes = 0;

    /* Size distribution: FIXED is active. UNIFORM uses [min, max]; GAUSSIAN
     * uses mean/stddev with min < max as a hard clamp; NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the
     * logical archive size for READ_AT. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 4 * 1024;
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

    /* Position distribution for *_AT operations: FIXED is active.
     * percent=false means bytes, percent=true means percent of the logical
     * archive size. UNIFORM and GAUSSIAN are the alternative global shapes. */
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    /*
    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;
    */
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With percent=true local_span is a percent of the logical archive
     * size, otherwise bytes. Active: default 0.0 (the field is omitted), so all
     * draws are global and local_span is ignored. Alternative: 0.9 keeps 90%
     * of draws local; choose one local_kind line below:
     * `local_fixed` defaults to false (local draws step from the previous
     * position); this test keeps the default, so the pattern is unchanged.
     */
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */

    /* Reopen drops caches so random reads start cold. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at2(void) {
    bench_operation_config config = configure_operation_read_at4();

    config.name = "read_at_2k";

    config.operations = 0;
    config.target_bytes = 0;

    config.test.size.value = 2 * 1024;
    return config;
}

static bench_operation_config configure_operation_read_at8(void) {
    bench_operation_config config = configure_operation_read_at4();

    config.name = "read_at_8k";

    config.operations = 0;
    config.target_bytes = 0;

    config.test.size.value = 8 * 1024;
    return config;
}

/* (3) Test suite example. */
static int test_zstd(void) {
    /* Create general suite configuration. */
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);

    /* Engines to test. Copy an engine function above under another name to add
     * a new configuration; there are no other configuration types. */
    bench_engine_config engines_config[] = {
        configure_engine_compio_zstd(),
        configure_engine_zstd_seekable(),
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
        failures += bench_run_operation(tests[i], configure_operation_write());
        failures += bench_run_operation(tests[i], configure_operation_read());
        failures += bench_run_operation(tests[i], configure_operation_read_at2());
        failures += bench_run_operation(tests[i], configure_operation_read_at4());
        failures += bench_run_operation(tests[i], configure_operation_read_at8());
        failures += bench_test_end(tests[i]);
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
    return failures > 0;
}

int main(void) {
    return test_zstd();
}
