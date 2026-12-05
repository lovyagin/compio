#ifndef BENCH_EXAMPLE_API_H
#define BENCH_EXAMPLE_API_H

#include "bench_run.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Operation configuration used by the example.
 *
 * name is the operation part of the printed test title. test is copied into
 * the low-level runner before each operation. probabilities replace the global
 * bench_test_config::data_probabilities only when override_probabilities is
 * true, and are converted into a data source for operations that write data.
 *
 * stop_mode selects the batch limit; BENCH_STOP_DEFAULT keeps the mode from
 * the test config. operations and target_bytes override the matching global
 * value: 0 keeps it, -50 means 50%, -200 means 200%, and a positive value is
 * exact. operation_weights selects concrete *_at operations when test.operation
 * is BENCH_OP_RANDOM_AT; zero weight means never selected.
 */
typedef struct bench_operation_config {
    const char *name;
    bench_test_config test;
    bool override_probabilities;
    bench_data_probabilities probabilities;
    bench_stop_mode stop_mode;
    int64_t operations;
    int64_t target_bytes;
    bench_operation_weights operation_weights;
} bench_operation_config;

/** Opaque test handle owning one run with the configured number of archives. */
typedef struct bench_test bench_test;

/** Start an operation config with defaults from bench_test_config_default(). */
void bench_operation_config_init(bench_operation_config *config,
                                 bench_operation operation);

/** Register one source file; report registration errors to stderr. */
void bench_example_add_source(bench_data_set *set, const char *path,
                              bench_data_kind kind);

/** Execute one operation on every archive and print the selected result view. */
int bench_run_operation(bench_test *test, bench_operation_config operation);

/** Compare raw streams of two tests for every run; report first difference. */
int bench_test_compare_raw(bench_test *left, bench_test *right);

/** Create the archives and random streams for one engine configuration. */
bench_test *bench_test_start(bench_test_config config,
                             bench_engine_config engine);

/** Print the completion marker for one test table. */
int bench_test_end(bench_test *test);

/** Close all archives owned by the test, then free the handle. */
int bench_test_finalize(bench_test *test);

#ifdef __cplusplus
}
#endif

#endif
