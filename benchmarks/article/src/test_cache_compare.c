#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Every function below returns one complete configuration. Copy a call under
 * another name and edit the values to get another test; the textual name is
 * used in titles and file prefixes.
 * ============================================
 */

/* Cache sizing for the locality test: the budget is 1/8 of the I/O volume,
 * capped so a large COMPIO_BENCH_SIZE does not exhaust memory, and never below
 * one block. The hot window is half the budget, so a local draw targets the
 * cache-sized working set. */
#define CACHE_BLOCK_BYTES (4u * 1024u)
#define CACHE_DIVISOR 8u
#define CACHE_MAX_BYTES (64u * 1024u * 1024u)

static uint64_t cache_budget(uint64_t data_size) {
    uint64_t budget = data_size / CACHE_DIVISOR;
    if (budget > CACHE_MAX_BYTES) {
        budget = CACHE_MAX_BYTES;
    }
    if (budget < CACHE_BLOCK_BYTES) {
        budget = CACHE_BLOCK_BYTES;
    }
    return budget;
}

static int cache_blocks_for(uint64_t data_size) {
    return (int)(cache_budget(data_size) / CACHE_BLOCK_BYTES);
}

static double cache_local_span(uint64_t data_size) {
    /* Total hot window = budget / 2, so +/- span = budget / 4. */
    return (double)(cache_budget(data_size) / 4) * 100.0 /
           (double)data_size;
}

/* Names are generated per hit case; no parallel name arrays are needed. The
 * global case uses uniform positions; local cases keep a share of draws near
 * the previous position. */
static void cache_name(char *buffer, size_t size, const char *prefix,
                       double hit, int cache_blocks) {
    if (hit == 0.0) {
        snprintf(buffer, size, "%s_%s_global", prefix,
                 cache_blocks > 0 ? "cache_on" : "cache_off");
    } else {
        snprintf(buffer, size, "%s_%s_hit%g", prefix,
                 cache_blocks > 0 ? "cache_on" : "cache_off", hit * 100.0);
    }
}

static bench_engine_config configure_engine_compio(const char *name,
                                                   int cache_blocks) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    config.name = name;

    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZLIB 2. */
    bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 2);
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_LZ4, 12); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_BROTLI, 5); */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZSTD, 10); */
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

    /* Cache group. 0 physically disables the block cache; a positive value
     * enables it. cache_blocks is derived in main from the I/O volume (1/8,
     * capped at 64 MiB). The node count stays fixed for every case. */
    config.config.compio.cache_size__nodes = 1024;
    config.config.compio.cache_size__blocks = cache_blocks;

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

/* (2) Operation configuration functions.
 * Size and position blocks below show one active choice and commented
 * alternatives; keep exactly one block uncommented.
 */
static bench_operation_config configure_operation(bench_operation operation,
                                                  const char *name,
                                                  size_t blk_io,
                                                  double hit,
                                                  double local_span) {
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
     * source size for WRITE and the logical archive size for READ. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;

    /* Position distribution for *_AT operations: UNIFORM is active. FIXED uses
     * value, GAUSSIAN uses mean/stddev with min < max as a hard clamp, and NONE
     * is an alias for FIXED. percent=false means bytes, percent=true means
     * percent of the logical archive size. */
    if (operation == BENCH_OP_READ_AT || operation == BENCH_OP_OVERWRITE_AT ||
        operation == BENCH_OP_INSERT_AT || operation == BENCH_OP_DELETE_AT) {
        config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
        config.test.archive_position.min = 0;
        config.test.archive_position.max = 100;
        config.test.archive_position.percent = true;
        /* Locality keeps part of *_AT draws near the previous position; the rest
         * use the global distribution above. Both local distributions are
         * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
         * stddev. With archive_position.percent=true local_span is a percent of the
         * logical archive size, otherwise bytes. Active: local_probability is hit
         * and local_span comes from the case; 0.0 means all draws are global. Active
         * local_kind is UNIFORM; the GAUSSIAN alternative is commented below.
         * `local_fixed` is true here: local draws stay in a non-drifting
         * window. The field defaults to false, preserving random-walk
         * locality for other tests.
         */
        config.test.archive_position.local_probability = hit;
        config.test.archive_position.local_span = local_span;
        config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
        /* Keep the hot set in one non-drifting window to measure cache hits. */
        config.test.archive_position.local_fixed = true;
        /* config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN; */
    }

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. READ
     * ignores the mix; the source data is still selected by the WRITE. */

    /* Sequential writes continue; other operations start cold after a reopen. */
    config.test.prepare_before_measurement =
        operation == BENCH_OP_WRITE ? BENCH_PREPARE_CONTINUE
                                    : BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_random(
    size_t blk_io, double hit, double local_span) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "rand_4ops";

    /* 0 inherits; -50 scales; 1000 is exact. Only the value for the selected
     * stop_mode is used. */
    config.operations = 0;
    config.target_bytes = bench_ins_del_target_bytes();
    /* To change only the active limit, set its value; to switch limit type:
     * config.stop_mode = BENCH_STOP_OPERATIONS;
     * config.operations = 1000;
     * or
     * config.stop_mode = BENCH_STOP_BYTES;
     * config.target_bytes = 8 * 1024 * 1024;
     * Keep only one mode/value pair uncommented; 0 inherits the other value.
     */

    /* Relative operation weights: all four *_at operations are active. Set a
     * weight to 0 to disable one of them. */
    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;
    /*
    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    config.operation_weights.insert_at = 0.0;
    config.operation_weights.delete_at = 0.0;
    */

    /* Size distribution: FIXED is active. UNIFORM uses [min, max]; GAUSSIAN
     * uses mean/stddev with min < max as a hard clamp; NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the data
     * source size for write-side operations. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = blk_io * 1024;
    config.test.size.percent = false;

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
     * logical archive size, otherwise bytes. Active: local_probability is hit
     * and local_span comes from the case; 0.0 means all draws are global. Active
     * local_kind is UNIFORM; the GAUSSIAN alternative is commented below.
     * `local_fixed` is true here: local draws stay in a non-drifting
     * window. The field defaults to false, preserving random-walk
     * locality for other tests.
     */
    config.test.archive_position.local_probability = hit;
    config.test.archive_position.local_span = local_span;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    /* Keep the hot set in one non-drifting window to measure cache hits. */
    config.test.archive_position.local_fixed = true;
    /* config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN; */

    /* Mixed operations start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

/* (3) Test suite example. */
static int test_cache(uint64_t data_size, double hit, int cache_blocks,
                       double local_span) {
    /* Bug repro: COMPIO_BENCH_SEED=6 COMPIO_BENCH_SIZE=4194304
     * COMPIO_BENCH_MEASUREMENTS=3 ./test_cache_compare_debug
     * See compio_bug_hunt.md. */
    bench_test_config test_config = configure_test(data_size);
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 1, 1, UINT64_MAX);
    char compio_name[64];
    char stdio_name[64];
    cache_name(compio_name, sizeof(compio_name), "compio", hit, cache_blocks);
    cache_name(stdio_name, sizeof(stdio_name), "stdio", hit, cache_blocks);

    const size_t blk_io = 2;
    bench_engine_config engines_config[] = {
        configure_engine_stdio(stdio_name),
        configure_engine_compio(compio_name, cache_blocks)
    };
    const size_t engines_num = sizeof(engines_config) / sizeof(engines_config[0]);
    bench_test *tests[engines_num];
    int failures = 0;
#define RUN_OP(test_, name_, operation_)                                       \
    failures += bench_run_operation(                                           \
        test_, configure_operation(operation_, name_, blk_io, hit, local_span))

    printf("%s\n", test_config.name);
    for (size_t i = 0; i < engines_num; ++i) {
        tests[i] = bench_test_start(test_config, engines_config[i]);
        if (!tests[i]) {
            ++failures;
            continue;
        }
        RUN_OP(tests[i], "write_2k", BENCH_OP_WRITE);
        RUN_OP(tests[i], "read_2k", BENCH_OP_READ);
        RUN_OP(tests[i], "overwrite_2k", BENCH_OP_OVERWRITE_AT);
        RUN_OP(tests[i], "readat_2k", BENCH_OP_READ_AT);
        failures += bench_run_operation(
            tests[i], configure_operation_random(blk_io, hit, local_span));
        failures += bench_test_end(tests[i]);
    }

    /* Compare compio with its own stdio baseline. */
    for (size_t i = 1; i < engines_num; ++i) {
        if (tests[0] && tests[i]) {
            failures += bench_test_compare_raw(tests[i], tests[0]);
        }
    }
    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
#undef RUN_OP
    return failures > 0;
}

int main(void) {
    /* Correctness compare uses 4 MiB for speed; cache follows the same 1/8 rule. */
    const uint64_t data_size =
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(4194304), 1, UINT64_MAX);
    const int cache_on = cache_blocks_for(data_size);
    const int cache_off = 0;
    const double local_span = cache_local_span(data_size);
    double hits[] = {0.0, 0.25, 0.5, 0.75, 0.85};

    int failures = 0;

    for (size_t i = 0; i < sizeof(hits) / sizeof(hits[0]); ++i) {
        failures += test_cache(data_size, hits[i], cache_off, local_span);
        failures += test_cache(data_size, hits[i], cache_on, local_span);
    }

    return failures > 0;
}
