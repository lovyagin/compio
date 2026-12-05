#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Each function below returns one complete configuration. Copy a function or
 * its call under another name and edit the values to add a case; the textual
 * name is used in titles and file prefixes.
 * ============================================
 */
static bench_engine_config configure_engine_compio(const char *name,
                                                    compio_compression_type type,
                                                    int level) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    /* Name for the operation part of the generated test title. */
    config.name = name;

    /* Compression group. Choose one compressor: DUMMY stores (level ignored),
     * ZLIB 1..9, LZ4 1..12, ZSTD 1..22, BROTLI 0..11. Active per engine below. */
    bench_compio_config_set_compressor(&config.config.compio, type, level);
    /* Threads for one write-back: 1 keeps all engines sequential. */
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

static bench_engine_config configure_engine_stdio(const char *name) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_STDIO);

    /* Prefix used for the test title and archive names. */
    config.name = name;

    /* Plain stdio has no tunables. Insert/delete are emulated by shifting the
     * tail through a temporary file; the logical stream stays byte-identical. */
    config.config.stdio.reserved = 0;
    return config;
}

static bench_engine_config configure_engine_zran(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_ZRAN);

    /* Prefix used for the test title and archive names. */
    config.name = "zran_fast";

    /* zlib level: 0 = store, 1 = fastest, 9 = best ratio, -1 = default.
     * Active: 1 to match the compio zlib ratio. */
    /* config.config.zran.compression_level = 9; */
    config.config.zran.compression_level = 1;

    /* Bytes between full flushes and access points: 16 KiB by default,
     * 32 KiB here. Each point costs about 32 KiB of RAM; larger values save RAM
     * and slow random reads. */
    config.config.zran.access_point_interval = 32 * 1024;
    return config;
}

static bench_engine_config configure_engine_zstd_seekable(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_SEEKABLE_ZSTD);

    /* Prefix used for the test title and archive names. */
    config.name = "zstd_seekable";

    /* ZSTD level: 1 = fastest, 22 = best ratio. Active: 2 to match the compio
     * zstd ratio. */
    /* config.config.seekable_zstd.compression_level = 22; */
    config.config.seekable_zstd.compression_level = 2;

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
 * Size is FIXED 2 KiB for every operation; positions follow the compressor
 * performance test. Read-only engines use only write/read/read-at.
 */
static bench_operation_config configure_operation(bench_operation operation,
                                                  const char *name,
                                                  size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, operation);

    config.name = name;

    /* 0 inherits; -50 scales; 1000 is exact. Only the selected stop_mode
     * value is used. INSERT_AT and DELETE_AT use COMPIO_BENCH_INS_DEL_PERCENT. */
    config.operations = 0;
    config.target_bytes =
        (operation == BENCH_OP_INSERT_AT || operation == BENCH_OP_DELETE_AT)
            ? bench_ins_del_target_bytes()
            : 0;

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

    /* Writes continue from the previous position; other operations start
     * cold so engine caches do not hide compressor differences. */
    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Random writes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement =
        operation == BENCH_OP_WRITE ? BENCH_PREPARE_CONTINUE
                                    : BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at_fixed(
    const char *name, size_t blk_io) {
    bench_operation_config config =
        configure_operation(BENCH_OP_READ_AT, name, blk_io);

    /* Read-only engines compare one fixed 2 KiB range after a reopen. */
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    return config;
}

static bench_operation_config configure_operation_random_insert_delete(
    const char *name, size_t blk_io) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    config.name = name;

    /* 0 inherits; -50 scales. Insert/delete volume comes from
     * COMPIO_BENCH_INS_DEL_PERCENT; it is slow and does not isolate the
     * compressor. */
    config.operations = 0;
    config.target_bytes = bench_ins_del_target_bytes();

    /* Relative weights: INSERT_AT and DELETE_AT only. */
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;

    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;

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

    config.operations = 0;
    config.target_bytes = bench_ins_del_target_bytes();

    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;

    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;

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

    config.operations = 0;
    config.target_bytes = 0;

    config.operation_weights.read_at = 1.0;
    config.operation_weights.overwrite_at = 1.0;

    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;

    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 100;
    config.test.archive_position.percent = true;

    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

/* (3) Test suite example. */
static int test_compressors(void) {
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(4194304), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 1, 1, UINT64_MAX);
    const size_t blk_io = 2;
    const size_t modifiable_engines = 6;

    /* DUMMY stores bytes. The other levels give close ratios on this data
     * mix; LZ4 1 is its closest available ratio. */
    bench_engine_config engines_config[] = {
        configure_engine_stdio("stdio_full"),
        configure_engine_compio("compio_dummy_c4k", COMPIO_COMPRESS_DUMMY, 0),
        configure_engine_compio("compio_zlib_1_c4k", COMPIO_COMPRESS_ZLIB, 1),
        configure_engine_compio("compio_lz4_1_c4k", COMPIO_COMPRESS_LZ4, 1),
        configure_engine_compio("compio_zstd_2_c4k", COMPIO_COMPRESS_ZSTD, 2),
        configure_engine_compio("compio_brotli_2_c4k", COMPIO_COMPRESS_BROTLI, 2),
        configure_engine_stdio("stdio_zran_ro"),
        configure_engine_zran(),
        configure_engine_stdio("stdio_zstd_ro"),
        configure_engine_zstd_seekable(),
    };
    const size_t engines_num = sizeof(engines_config) / sizeof(engines_config[0]);

    bench_test *tests[engines_num];

    int failures = 0;
#define RUN_OP(test_, name_, operation_)                                       \
    failures += bench_run_operation(                                           \
        test_, configure_operation(operation_, name_, blk_io))
#define RUN_MIX(test_, name_, configure_)                                      \
    failures += bench_run_operation(test_, configure_(name_, blk_io))
#define RUN_READ_AT_FIXED(test_, name_)                                        \
    failures += bench_run_operation(                                           \
        test_, configure_operation_read_at_fixed(name_, blk_io))

    printf("%s\n", test_config.name);
    for (size_t i = 0; i < engines_num; ++i) {
        tests[i] = bench_test_start(test_config, engines_config[i]);
        if (!tests[i]) {
            ++failures;
            continue;
        }
        if (i < modifiable_engines) {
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
            RUN_MIX(tests[i], "rand_op_at_2k",
                    configure_operation_random_op_at);
            RUN_OP(tests[i], "read_after_rand_op_at_2k", BENCH_OP_READ);
            RUN_OP(tests[i], "readat_after_rand_op_at_2k", BENCH_OP_READ_AT);
            RUN_MIX(tests[i], "rand_rd_ow_2k",
                    configure_operation_random_read_overwrite_at);
            RUN_OP(tests[i], "read_after_rand_rd_ow_2k", BENCH_OP_READ);
            RUN_OP(tests[i], "readat_after_rand_rd_ow_2k", BENCH_OP_READ_AT);
            RUN_OP(tests[i], "delete_2k", BENCH_OP_DELETE_AT);
            RUN_OP(tests[i], "read_after_delete_2k", BENCH_OP_READ);
            RUN_OP(tests[i], "readat_after_delete_2k", BENCH_OP_READ_AT);
        } else {
            RUN_OP(tests[i], "ro_write_2k", BENCH_OP_WRITE);
            RUN_OP(tests[i], "ro_read_after_write_2k", BENCH_OP_READ);
            RUN_READ_AT_FIXED(tests[i], "ro_readat_after_write_2k");
        }
        failures += bench_test_end(tests[i]);
    }

    for (size_t i = 1; i < modifiable_engines; ++i) {
        if (tests[0] && tests[i]) {
            failures += bench_test_compare_raw(tests[i], tests[0]);
        }
    }
    if (tests[6] && tests[7]) {
        failures += bench_test_compare_raw(tests[7], tests[6]);
    }
    if (tests[8] && tests[9]) {
        failures += bench_test_compare_raw(tests[9], tests[8]);
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
#undef RUN_READ_AT_FIXED
#undef RUN_MIX
#undef RUN_OP
    return failures > 0;
}

int main(void) {
    return test_compressors();
}
