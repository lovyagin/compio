#include "bench_example_api.h"
#include "common_config.h"

#include <stdio.h>

/* ==== Per-engine configuration functions ===
 * Every function below has no parameters and returns one complete
 * configuration. Copy a function under another name and edit the values to
 * get another test; the textual name is used in titles and file prefixes.
 * ============================================
 */
static bench_engine_config configure_engine_compio_example(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_COMPIO);

    /* Prefix used for the test title and archive names. */
    config.name = "compio_example_c4k";

    /* Compression group. Choose one compressor: DUMMY stores, ZLIB 1..9,
     * LZ4 1..12 (library default), ZSTD 1..22, BROTLI 0..11. Active: ZSTD 10. */
    /* bench_compio_config_set_compressor(&config.config.compio, COMPIO_COMPRESS_ZLIB, 9); */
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

static bench_engine_config configure_engine_zran_fast(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_ZRAN);

    /* Prefix used for the test title and archive names. */
    config.name = "zran_fast";

    /* zlib level: 0 = store, 1 = fastest, 9 = best ratio, -1 = default.
     * Active: 4. */
    /* config.config.zran.compression_level = 1; */
    /* config.config.zran.compression_level = 9; */
    config.config.zran.compression_level = 4;

    /* Bytes between full flushes and access points: 16 KiB by default,
     * 32 KiB here. Each point costs about 32 KiB of RAM; larger values save RAM
     * and slow random reads. */
    config.config.zran.access_point_interval = 32 * 1024;
    return config;
}

static bench_engine_config configure_engine_seekable_zstd_fast(void) {
    bench_engine_config config;
    bench_engine_config_init(&config, BENCH_ENGINE_SEEKABLE_ZSTD);

    /* Prefix used for the test title and archive names. */
    config.name = "seekable_zstd_fast";

    /* zstd level: 1 = fastest, higher = better ratio. Active: 10. */
    /* config.config.seekable_zstd.compression_level = 1; */
    /* config.config.seekable_zstd.compression_level = 19; */
    config.config.seekable_zstd.compression_level = 10;

    /* Per-frame checksums: 0 = off (default), non-zero = on. */
    config.config.seekable_zstd.checksum_flag = 0;

    /* Maximum uncompressed frame size in bytes: 32 KiB here, 0 uses the library
     * default (2 GiB). Smaller frames improve random reads but reduce ratio. */
    config.config.seekable_zstd.max_frame_size = 32 * 1024;
    return config;
}

/* (2) Operation example configuration functions.
 * Size and position blocks below show one active choice and commented
 * alternatives; keep exactly one block uncommented.
 */
static bench_operation_config configure_operation_write(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_WRITE);

    /* Name for the operation part of the generated test title. */
    config.name = "write_2k";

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
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 8 * 1024;
    config.test.size.max = 24 * 1024;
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

static bench_operation_config configure_operation_read(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ);

    /* Name for the operation part of the generated test title. */
    config.name = "read_2k";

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
    config.test.size.value = 2 * 1024;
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

static bench_operation_config configure_operation_overwrite_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_OVERWRITE_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "overwrite_at_2k";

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
     * source size for OVERWRITE_AT. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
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
    config.test.archive_position.max = 32 * 1024;
    config.test.archive_position.percent = false;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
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
    config.test.archive_position.mean = 16 * 1024;
    config.test.archive_position.stddev = 4 * 1024;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 32 * 1024;
    config.test.archive_position.percent = false;
    */

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Random writes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_read_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_READ_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "read_at_2k";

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
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;
    /*
    config.test.size.kind = BENCH_RANDOM_UNIFORM;
    config.test.size.min = 1;
    config.test.size.max = 5;
    config.test.size.percent = true;
    */
    /*
    config.test.size.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.size.mean = 3;
    config.test.size.stddev = 1;
    config.test.size.min = 1;
    config.test.size.max = 5;
    config.test.size.percent = true;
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
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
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

    /* Data classes are not applicable to READ_AT; the global mix is ignored.
     * Reopen drops caches so random reads start cold. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_insert_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_INSERT_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "insert_at_2k";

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
     * source size for INSERT_AT. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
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

    /* Position distribution for *_AT operations: FIXED is active, so inserts
     * go to the beginning. UNIFORM uses [min, max], GAUSSIAN uses mean/stddev
     * with min < max as a hard clamp, and NONE is an alias for FIXED.
     * percent=false means bytes, percent=true means percent of the logical
     * archive size. */
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 64 * 1024;
    config.test.archive_position.percent = false;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.archive_position.mean = 32 * 1024;
    config.test.archive_position.stddev = 8 * 1024;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 64 * 1024;
    config.test.archive_position.percent = false;
    */

    /* Data classes use the global mix from configure_test(). Set
     * override_probabilities = true to use config.probabilities instead. */

    /* Inserts start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

static bench_operation_config configure_operation_delete_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_DELETE_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "delete_at_2k";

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
     * logical archive size for DELETE_AT. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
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

    /* Position distribution for *_AT operations: FIXED is active, so deletes
     * start at the beginning. UNIFORM uses [min, max], GAUSSIAN uses
     * mean/stddev with min < max as a hard clamp, and NONE is an alias for
     * FIXED. percent=false means bytes, percent=true means percent of the
     * logical archive size. */
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 64 * 1024;
    config.test.archive_position.percent = false;
    */
    /*
    config.test.archive_position.kind = BENCH_RANDOM_GAUSSIAN;
    config.test.archive_position.mean = 32 * 1024;
    config.test.archive_position.stddev = 8 * 1024;
    config.test.archive_position.min = 0;
    config.test.archive_position.max = 64 * 1024;
    config.test.archive_position.percent = false;
    */

    /* Data classes are not applicable to DELETE_AT; the global mix is ignored.
     * Deletes start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

bench_operation_config configure_operation_random_insert_delete(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "random_insert_delete_2k";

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

    /* Relative operation weights: INSERT_AT and DELETE_AT are active. Zero
     * never selects an operation; at least one weight must stay positive. */
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;
    /*
    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    */

    /* Size distribution: FIXED is active, matching INSERT_AT. Data bytes are
     * taken from the global data mix used by INSERT_AT. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;

    /* Position distribution: FIXED is active, so both operations start at the
     * beginning, as in the INSERT_AT and DELETE_AT examples. */
    config.test.archive_position.kind = BENCH_RANDOM_FIXED;
    config.test.archive_position.value = 0;
    config.test.archive_position.percent = false;
    /* Locality keeps part of *_AT draws near the previous position; the rest
     * use the global distribution above. Both local distributions are
     * implemented: UNIFORM uses +/- local_span, GAUSSIAN uses local_span as
     * stddev. With archive_position.percent=true local_span is a percent of the
     * logical archive size, otherwise bytes. Active: 0.0, so all draws are
     * global and local_span is ignored. Alternative: 0.9 keeps 90% of draws
     * local; choose one local_kind line below:
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */

    /* Mixed operations start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

bench_operation_config configure_operation_random_read_write_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "random_read_write_at_2k";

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

    /* Relative operation weights: READ_AT and OVERWRITE_AT are active. There
     * is no separate WRITE_AT; OVERWRITE_AT is the write side of *_at. */
    config.operation_weights.read_at = 1.0;
    config.operation_weights.overwrite_at = 1.0;
    /*
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;
    */

    /* Size distribution: FIXED is active. OVERWRITE_AT uses the global data
     * mix; READ_AT ignores it. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;

    /* Position distribution: UNIFORM is active, shared by both operations.
     * percent=true means percent of the logical archive size. */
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
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */

    /* Mixed operations start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

bench_operation_config configure_operation_random_read_overwrite_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "random_read_overwrite_at_2k";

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

    /* Relative operation weights: READ_AT and OVERWRITE_AT are active. Zero
     * never selects an operation; at least one weight must stay positive. */
    config.operation_weights.read_at = 1.0;
    config.operation_weights.overwrite_at = 1.0;
    /*
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;
    */

    /* Size distribution: FIXED is active. OVERWRITE_AT uses the global data
     * mix; READ_AT ignores it. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;

    /* Position distribution: UNIFORM is active, shared by both operations.
     * percent=true means percent of the logical archive size. */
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
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */

    /* Mixed operations start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

bench_operation_config configure_operation_random_op_at(void) {
    bench_operation_config config;
    bench_operation_config_init(&config, BENCH_OP_RANDOM_AT);

    /* Name for the operation part of the generated test title. */
    config.name = "random_op_at_2k";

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

    /* Relative operation weights: all four *_at operations are active. Set a
     * weight to 0 to disable one of them. */
    config.operation_weights.overwrite_at = 1.0;
    config.operation_weights.read_at = 1.0;
    config.operation_weights.insert_at = 1.0;
    config.operation_weights.delete_at = 1.0;

    /* Size distribution: FIXED is active. Write-side operations use the global
     * data mix; read/delete ignore it. */
    config.test.size.kind = BENCH_RANDOM_FIXED;
    config.test.size.value = 2 * 1024;
    config.test.size.percent = false;

    /* Position distribution: UNIFORM is active, shared by all operations.
     * percent=true means percent of the logical archive size. */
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
     * `local_fixed` defaults to false; this test keeps the default, so the
     * fixed-window cache change does not affect it.
     */
    config.test.archive_position.local_probability = 0.0;
    /*
    config.test.archive_position.local_probability = 0.9;
    config.test.archive_position.local_span = 1.0;
    config.test.archive_position.local_kind = BENCH_RANDOM_UNIFORM;
    config.test.archive_position.local_kind = BENCH_RANDOM_GAUSSIAN;
    */

    /* Mixed operations start cold, after the preceding writer is finalized. */
    config.test.prepare_before_measurement = BENCH_PREPARE_REOPEN;
    return config;
}

/* (3) Test suite example. */
static int test_example(void) {
    /* Create general suite configuration. */
    bench_test_config test_config = configure_test(
        bench_env_uint64(BENCH_ENV_SIZE, UINT64_C(134217728), 1, UINT64_MAX));
    test_config.measurements =
        bench_env_uint64(BENCH_ENV_MEASUREMENTS, 5, 1, UINT64_MAX);

    /* Engines to test. Copy an engine function above under another name to add a
     * new configuration; there are no other configuration types. */
    bench_engine_config engines_config[] = {
        configure_engine_stdio_plain(),
        configure_engine_compio_example(),
        configure_engine_zran_fast(),
        configure_engine_seekable_zstd_fast(),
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
        /* Call operation config functions directly at the point of use. */
        failures += bench_run_operation(tests[i], configure_operation_write());
        failures += bench_run_operation(tests[i], configure_operation_read());
        failures += bench_test_end(tests[i]);
    }

    /* Compare raw streams for the last operation with stdio as engine 0. */
    for (size_t i = 1; i < engines_num; ++i) {
        if (tests[0] && tests[i]) {
            failures += bench_test_compare_raw(tests[i], tests[0]);
        }
    }

    for (size_t i = 0; i < engines_num; ++i) {
        failures += bench_test_finalize(tests[i]);
    }
    return failures > 0;
}

int main(void) {
    return test_example();
}
