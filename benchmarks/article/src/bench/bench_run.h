/**
 * @file bench_run.h
 * @brief Small top-level API for running benchmark operations.
 *
 * Typical flow:
 *   - fill bench_engine_config for the chosen engine (use .config.<engine>);
 *   - create one bench_run with N archives;
 *   - fill a bench_test_config and call bench_run_execute();
 *   - print or inspect the result;
 *   - destroy the run.
 *
 * Engine and operation constants live in bench.h. The run object owns its
 * archives and random streams. Nothing is printed automatically.
 */
#ifndef ARTICLE_BENCH_RUN_H
#define ARTICLE_BENCH_RUN_H

#include "bench.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque set of N archives and their operation random streams. */
typedef struct bench_run bench_run;

/**
 * @brief Create N archives and their random streams.
 *
 * @param archive_base  Base path. "%zu" is replaced by the archive index; if
 *                      the string has no '%', "_<index>" is appended.
 * @param engine        One of BENCH_ENGINE_COMPIO, BENCH_ENGINE_STDIO,
 *                      BENCH_ENGINE_ZRAN, BENCH_ENGINE_SEEKABLE_ZSTD.
 * @param config        Engine-specific configuration union, or NULL for
 *                      defaults. Initialize with bench_engine_config_default()
 *                      and edit the matching .config.compio/.config.zran/
 *                      .config.seekable_zstd field.
 * @param archive_count Number of archives (must be > 0).
 * @param seed          Base seed. Independent streams are derived with
 *                      bench_derive_seed(seed, BENCH_SEED_SIZE/POSITION/
 *                      OPERATION).
 *
 * @return Run object, or NULL on invalid arguments or setup failure.
 */
bench_run *bench_run_create(const char *archive_base, bench_engine engine,
                            const bench_engine_config *config,
                            size_t archive_count, uint64_t seed);

/** Close all archives and free the run. Safe with NULL. */
void bench_run_destroy(bench_run *run);

/** Number of archives in the run, or 0 for NULL. */
size_t bench_run_archive_count(const bench_run *run);

/** Borrow archive i, or NULL when out of range. The run keeps ownership. */
bench_archive *bench_run_archive(bench_run *run, size_t index);

/** Result output format selected by the caller. */
typedef enum bench_output_mode {
    BENCH_OUTPUT_SUMMARY = 0, /**< One aggregate row per test. */
    BENCH_OUTPUT_DETAILS = 1, /**< One CSV table with all runs per test. */
    BENCH_OUTPUT_HUMAN = 2    /**< Human-readable values with units. */
} bench_output_mode;

/** Work done before the timed part of one operation batch. */
typedef enum bench_prepare_mode {
    /** Continue from the current cursor and keep cached engine state. */
    BENCH_PREPARE_CONTINUE = 0,
    /** Rewind the cursor; engine buffers and caches stay warm. */
    BENCH_PREPARE_REWIND,
    /** Close and reopen the archive; engine buffers and caches are dropped. */
    BENCH_PREPARE_REOPEN
} bench_prepare_mode;

/** Limit that stops one operation batch on one archive. */
typedef enum bench_stop_mode {
    /** Keep the mode selected by the test config. */
    BENCH_STOP_DEFAULT = 0,
    /** Stop after the requested number of operations. */
    BENCH_STOP_OPERATIONS,
    /** Stop after the requested number of payload bytes. */
    BENCH_STOP_BYTES
} bench_stop_mode;

/** One operation batch description. */
typedef struct bench_test_config {
    /** Textual name of the suite; used in generated titles and file prefixes. */
    const char *name;

    /** Base seed shared by all engines in one experiment. */
    uint64_t seed;

    /** Registered source files used by write operations. */
    bench_data_set data;

    /** Relative data class mix used by write operations. */
    bench_data_probabilities data_probabilities;

    /** Selected result output format. */
    bench_output_mode output_mode;

    /** Operation to execute. BENCH_OP_RANDOM_AT uses operation_weights. */
    bench_operation operation;

    /**
     * Relative weights used when operation is BENCH_OP_RANDOM_AT. Each selected
     * iteration picks one *_at operation; zero means never selected. Ignored
     * for deterministic operations.
     */
    bench_operation_weights operation_weights;

    /**
     * Data source for WRITE, OVERWRITE_AT and INSERT_AT. Required for those
     * operations and for BENCH_OP_RANDOM_AT; ignored for reads/deletes.
     */
    bench_data_source *source;

    /** Operation size distribution. Percent values use the logical file size. */
    bench_random_spec size;

    /** Position distribution for *_AT operations. Percent uses logical size. */
    bench_random_spec archive_position;

    /** Which limit stops one operation batch. */
    bench_stop_mode stop_mode;

    /** Operation limit for BENCH_STOP_OPERATIONS. */
    uint64_t operations;

    /**
     * Payload-byte limit for BENCH_STOP_BYTES, counted per archive per
     * measurement. Random sizes and the final operation make the reached byte
     * count approximate; with BENCH_STOP_OPERATIONS the byte count varies.
     */
    uint64_t target_bytes;

    /** Number of archives requested when the suite was started. */
    size_t measurements;

    /**
     * Preparation before each batch, performed before the timer is reset.
     * Defaults to CONTINUE for WRITE/INSERT_AT and REWIND otherwise. REWIND
     * and REOPEN finalize streaming writers; WRITE should use CONTINUE.
     */
    bench_prepare_mode prepare_before_measurement;
} bench_test_config;

/** Result of one bench_run_execute() call. */
typedef struct bench_test_result {
    /** Raw samples in measurement-major order. Owned by the result. */
    bench_test_sample *samples;

    /** Number of collected samples. */
    size_t snapshots;

    /** Summary over all samples. */
    bench_test_metrics metrics;

    /** Number of archives used. */
    size_t archives;

    /** Requested operations per archive, or 0 for byte-limited runs. */
    uint64_t operations;

    /** BENCH_OK, or the first error. */
    int status;
} bench_test_result;

/**
 * Initialize common fields only: defaults for name, seed, data mix, limits and
 * output. Operation fields are zeroed; use bench_test_config_default() to fill
 * them.
 */
void bench_test_config_init(bench_test_config *config);

/**
 * Initialize an operation config with fixed 16 KiB blocks. A non-zero
 * config->operations is kept as the global default; otherwise 1000 is used.
 * Other common fields set by bench_test_config_init() are preserved.
 */
void bench_test_config_default(bench_operation operation,
                               bench_test_config *config);

/**
 * @brief Execute one test on every archive. Does not print anything.
 *
 * The timer is reset at the start of each archive batch. The result keeps one
 * sample per archive. Free samples with
 * bench_test_result_free() before reusing the result.
 */
int bench_run_execute(bench_run *run, const bench_test_config *test,
                      bench_test_result *result);

/** Release samples owned by a result and zero the struct. */
void bench_test_result_free(bench_test_result *result);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ARTICLE_BENCH_RUN_H */
