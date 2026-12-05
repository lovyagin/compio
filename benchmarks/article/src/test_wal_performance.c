#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Every function below returns one complete configuration. Copy a call under
 * another name and edit the values to get another test; the textual name is
 * used in titles and file prefixes.
 * ============================================
 */
static bench_engine_config configure_engine_compio(const char *name,
                                                   bool enable_wal,
                                                   compio_wal_sync_mode mode,
                                                   uint64_t auto_batch_size) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* Compression, layout and cache stay fixed: only WAL settings change. */
    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 10. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 9); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    bench_compio_config_set_compressor(&config.config.compio,
                                       COMPIO_COMPRESS_ZSTD, 10);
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
    /* WAL enabled by default; false is faster but not crash safe.
     * Sync mode and auto-batching apply only when WAL is on. ALWAYS is durable
     * per commit, NORMAL is the default, OFF skips durable commit. */
    config.config.compio.enable_wal = enable_wal;
    /* Auto-batch applies only to WAL commits; ignored while WAL is disabled. */
    config.config.compio.auto_batch_size = auto_batch_size;
    /* WAL checkpoint size in bytes: 64 MiB by default, 0 means unlimited. */
    config.config.compio.wal_max_size_bytes = 64 * 1024 * 1024;
    /* WAL sync mode: ALWAYS, NORMAL (default) or OFF (no durable commit);
     * ignored with WAL disabled. Active per case below. */
    /* config.config.compio.wal_sync_mode = COMPIO_WAL_SYNC_ALWAYS; */
    /* config.config.compio.wal_sync_mode = COMPIO_WAL_SYNC_OFF; */
    config.config.compio.wal_sync_mode = mode;
    return config;
}

/* (2) Operation configuration functions.
 * Same size, positions and reduced random batch as the compressor test.
 * Size and position blocks below show one active choice and commented
 * alternatives; keep exactly one block uncommented.
 */
static bench_operation_config configure_operation(bench_operation operation,
                                                  const char *name,
                                                  size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, operation);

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
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 4 * 1024;
    config.test.size.max = 32 * 1024;
    config.test.size.percent = false;
    */

    if (operation == BENCH_OP_READ_AT) {
        config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
        config.test.archive_position.min = 0;
        config.test.archive_position.max = 100;
        config.test.archive_position.percent = true;
        /* Locality keeps part of *_AT draws near the previous position; the
         * rest use the global distribution above. Both local distributions are
         * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
         * stddev. With percent=true local_span is a percent of the logical
         * archive size, otherwise bytes. Active: default 0.0 (the field is
         * omitted), so all draws are global and local_span is ignored.
         * Alternative: 0.9 keeps 90% of draws local; choose one local_kind
         * line below:
         * `local_fixed` defaults to false (local draws step from the previous
         * position); this test keeps the default, so the pattern is
         * unchanged.
         */
        /*
        config.test.archive_position.local_probability = 0.9;
        config.test.archive_position.local_span = 1.0;
        config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
        config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
        */
    } else if (operation == BENCH_OP_OVERWRITE_AT ||
               operation == BENCH_OP_INSERT_AT ||
               operation == BENCH_OP_DELETE_AT) {
        config.test.archive_position.kind = BENCH_RANDOM_FIXED;
        config.test.archive_position.value = 0;
        config.test.archive_position.percent = false;
    }

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Random writes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement =
        operation == BENCH_OP_WRITE ? BENCH_PREPARE_CONTINUE
                                    : BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_random_insert_delete(
    const char *name, size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    config.name = name;

    /* Insert/delete runs at 100% of the active suite byte limit: it is slow
     * and does not isolate WAL behavior. */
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

static bench_operation_config configure_operation_random_read_overwrite_at(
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

    config.operation_weights.read_at = 1.0;
    config.operation_weights.overwrite_at = 1.0;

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

/* (3) Test suite example. */
static int test_wal(void) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);
    const size_t blk_io = 2;

    enum {
        WAL_MODES_NUM = 3,
        BATCH_NUM = 5,
        ENGINES_NUM = 1 + WAL_MODES_NUM * BATCH_NUM
    };
    static const struct {
        const char *label;
        compio_wal_sync_mode mode;
    } wal_modes[WAL_MODES_NUM] = {
        {"always", COMPIO_WAL_SYNC_ALWAYS},
        {"normal", COMPIO_WAL_SYNC_NORMAL},
        {"off", COMPIO_WAL_SYNC_OFF},
    };
    static const uint64_t batch_sizes[BATCH_NUM] = {0, 4, 8, 64, 256};

    bench_engine_config engines_config[ENGINES_NUM];
    char engine_names[ENGINES_NUM][64];
    size_t engines_num = 0;

    snprintf(engine_names[engines_num], sizeof(engine_names[engines_num]),
             "compio_wal_disabled_c4k");
    engines_config[engines_num] = configure_engine_compio(
        engine_names[engines_num], false, COMPIO_WAL_SYNC_NORMAL, 0);
    ++engines_num;

    for (size_t m = 0; m < WAL_MODES_NUM; ++m) {
        for (size_t b = 0; b < BATCH_NUM; ++b) {
            snprintf(engine_names[engines_num],
                     sizeof(engine_names[engines_num]),
                     "compio_wal_sync_%s_batch_%" PRIu64 "_c4k",
                     wal_modes[m].label, batch_sizes[b]);
            engines_config[engines_num] = configure_engine_compio(
                engine_names[engines_num], true, wal_modes[m].mode,
                batch_sizes[b]);
            ++engines_num;
        }
    }

    bench_test *tests[ENGINES_NUM];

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
        RUN_OP(tests[i], "readat_after_write_2k", BENCH_OP_READ_AT);
        RUN_OP(tests[i], "overwrite_2k", BENCH_OP_OVERWRITE_AT);
        RUN_OP(tests[i], "read_after_overwrite_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_overwrite_2k", BENCH_OP_READ_AT);
        RUN_OP(tests[i], "insert_2k", BENCH_OP_INSERT_AT);
        RUN_OP(tests[i], "read_after_insert_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_insert_2k", BENCH_OP_READ_AT);
        RUN_MIX(tests[i], "rand_insdel_2k",
                configure_operation_random_insert_delete);
        RUN_OP(tests[i], "read_after_rand_insdel_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_rand_insdel_2k", BENCH_OP_READ_AT);
        RUN_MIX(tests[i], "rand_op_at_2k", configure_operation_random_op_at);
        RUN_OP(tests[i], "read_after_rand_op_at_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_rand_op_at_2k", BENCH_OP_READ_AT);
        RUN_MIX(tests[i], "rand_rd_ow_2k",
                configure_operation_random_read_overwrite_at);
        RUN_OP(tests[i], "read_after_rand_rd_ow_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_rand_rd_ow_2k", BENCH_OP_READ_AT);
        RUN_OP(tests[i], "delete_2k", BENCH_OP_DELETE_AT);
        RUN_OP(tests[i], "read_after_delete_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "readat_after_delete_2k", BENCH_OP_READ_AT);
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
    return test_wal();
}
