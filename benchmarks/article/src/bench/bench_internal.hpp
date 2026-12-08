#ifndef ARTICLE_BENCH_INTERNAL_HPP
#define ARTICLE_BENCH_INTERNAL_HPP

#include <chrono>
#include <string>
#include <vector>

#include "bench.h"

/**
 * Engine-specific state snapshot. The common layer fills in I/O counters and
 * elapsed time, so engine wrappers only report container/logical metrics.
 */
struct bench_engine_state {
    uint64_t uncompressed_bytes = 0;
    uint64_t compressed_bytes = 0;
    uint64_t metadata_bytes = 0;
    uint64_t archive_bytes = 0;
    uint64_t disk_bytes = 0;
    uint64_t free_bytes = 0;
    double cache_hit_ratio = 0.0;
};

/**
 * Every engine implements this small vtable. Engine wrappers never know about
 * the timer or the common I/O counters.
 */
struct bench_engine_ops {
    /**
     * Create a new archive. Returns an engine-private state pointer, or NULL.
     */
    void *(*create)(const char *path, const bench_engine_config *config);

    /**
     * Open an existing archive without truncating it. Used by
     * bench_archive_reopen() to drop buffers and caches.
     */
    void *(*open)(const char *path, const bench_engine_config *config);

    /** Close and free the engine-private state. */
    void (*close)(void *engine_state);

    /**
     * Perform one operation. On success set *processed to the number of bytes
     * consumed/produced and return BENCH_OK. Return BENCH_UNSUPPORTED for
     * operations the engine cannot express.
     */
    int (*op)(void *engine_state, bench_operation operation, uint64_t size,
              int64_t position, void *buffer, uint64_t *processed);

    /** Rewind the read cursor. May finalize a streaming writer. */
    int (*rewind)(void *engine_state);

    /** Fill engine-specific state fields. */
    int (*get_state)(void *engine_state, bench_engine_state *state);

    /**
     * Optional. Finish the measured work (e.g. a final flush) so that the
     * timer can be sampled before get_state() collects metrics. When null,
     * the timer is sampled after get_state().
     */
    int (*sync)(void *engine_state);
};

/** Common archive handle. Defined here so engine wrappers can use it. */
struct bench_archive {
    bench_engine engine;
    std::string path;
    bench_engine_config config;
    const bench_engine_ops *ops;
    void *engine_state;
    uint64_t io_read_bytes;
    uint64_t io_written_bytes;
    std::chrono::steady_clock::time_point start_time;
};

/** Engine vtable accessors implemented in the engine_*.cpp files. */
extern const bench_engine_ops bench_compio_ops;
extern const bench_engine_ops bench_stdio_ops;
extern const bench_engine_ops bench_zran_ops;
extern const bench_engine_ops bench_seekable_zstd_ops;

/** Return the vtable for an engine, or NULL for an invalid value. */
const bench_engine_ops *bench_engine_ops_for(bench_engine engine);

/**
 * Read st_size and allocated disk space (st_blocks * 512) for path.
 * Missing files report zero for both and return false.
 */
bool bench_file_sizes(const char *path, uint64_t *archive_bytes,
                      uint64_t *disk_bytes);

/** Compute summary statistics for a set of derived test samples. */
void bench_metric_stats(const bench_test_sample *samples, size_t count,
                        bench_test_metrics *stats);

/** Convert the current errno value to one of the common bench status codes. */
int bench_status_from_errno();

#endif /* ARTICLE_BENCH_INTERNAL_HPP */
