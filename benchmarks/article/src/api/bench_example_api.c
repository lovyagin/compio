#include "bench_example_api.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BENCH_EXAMPLE_PATH_MAX 512
#define BENCH_EXAMPLE_EXPORT_CHUNK (64 * 1024)

struct bench_test {
    bench_test_config config;
    bench_engine_config engine;
    bench_run *run;
    uint64_t data_seed;
    char (*raw_paths)[BENCH_EXAMPLE_PATH_MAX];
    size_t raw_count;
};

static int export_stream(bench_run *run, bench_engine engine, size_t index,
                         const char *path);
static int compare_files(const char *left_path, const char *right_path);

static const char *status_name(int status) {
    switch (status) {
    case BENCH_OK: return "ok";
    case BENCH_ERROR: return "error";
    case BENCH_UNSUPPORTED: return "unsupported";
    case BENCH_INVALID_ARGUMENT: return "invalid argument";
    case BENCH_IO_ERROR: return "I/O error";
    case BENCH_NO_MEMORY: return "out of memory";
    default: return "unknown";
    }
}

static uint64_t scale_limit(uint64_t value, uint64_t percent) {
    const uint64_t whole = value / 100;
    const uint64_t rest = value % 100;
    if (whole != 0 && percent > UINT64_MAX / whole) {
        return UINT64_MAX;
    }
    const uint64_t scaled = whole * percent;
    if (rest != 0 && percent > (UINT64_MAX - scaled) / rest) {
        return UINT64_MAX;
    }
    return scaled + rest * percent / 100;
}

static uint64_t resolve_limit(int64_t value, uint64_t default_value) {
    if (value > 0) {
        return (uint64_t)value;
    }
    if (value < 0) {
        const uint64_t percent = (uint64_t)(-(value + 1)) + 1;
        return scale_limit(default_value, percent);
    }
    return default_value;
}

static bench_stop_mode resolve_stop_mode(bench_stop_mode operation_mode,
                                         bench_stop_mode default_mode) {
    return operation_mode == BENCH_STOP_DEFAULT ? default_mode : operation_mode;
}

void bench_operation_config_init(bench_operation_config *config,
                                 bench_operation operation) {
    if (!config) {
        return;
    }
    memset(config, 0, sizeof(*config));
    bench_test_config_default(operation, &config->test);
    config->name = bench_operation_name(operation);
    config->override_probabilities = false;
    config->stop_mode = BENCH_STOP_DEFAULT;
    config->operations = 0;
    config->target_bytes = 0;
}

void bench_example_add_source(bench_data_set *set, const char *path,
                              bench_data_kind kind) {
    const int status = bench_data_set_add(set, path, kind);
    if (status != BENCH_OK) {
        fprintf(stderr, "cannot register %s as kind %d: %s\n", path,
                (int)kind, status_name(status));
    }
}

static int format_checked(char *out, size_t out_size, const char *what,
                          const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(out, out_size, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= out_size) {
        fprintf(stderr, "%s: generated name is too long\n", what);
        if (out_size > 0) {
            out[0] = '\0';
        }
        return 1;
    }
    return 0;
}

static int build_base_name(const bench_test *test, size_t run_id, char *out,
                           size_t out_size) {
    if (!out_size || !test) {
        if (out_size > 0) {
            out[0] = '\0';
        }
        return BENCH_INVALID_ARGUMENT;
    }
    if (test->config.measurements > 1) {
        return format_checked(out, out_size, "archive prefix", "%s_%s_%zu",
                              test->config.name, test->engine.name, run_id);
    }
    return format_checked(out, out_size, "archive prefix", "%s_%s",
                          test->config.name, test->engine.name);
}

static int build_archive_prefix(const bench_test *test, size_t run_id,
                                char *out, size_t out_size) {
    char base[BENCH_EXAMPLE_PATH_MAX];
    const int status = build_base_name(test, run_id, base, sizeof(base));
    if (status != BENCH_OK) {
        return status;
    }
    return format_checked(out, out_size, "archive prefix", "out/%s", base);
}

static int build_test_name(const bench_test *test, const char *operation_name,
                           char *out, size_t out_size) {
    if (!out_size || !test) {
        return BENCH_INVALID_ARGUMENT;
    }
    return format_checked(out, out_size, "test name", "%s",
                          operation_name ? operation_name : "");
}

static int build_raw_path(const bench_test *test, size_t run_id,
                          char *out, size_t out_size) {
    char prefix[BENCH_EXAMPLE_PATH_MAX];
    if (!out_size) {
        return BENCH_INVALID_ARGUMENT;
    }
    const int status = build_archive_prefix(test, run_id, prefix, sizeof(prefix));
    if (status != BENCH_OK) {
        return status;
    }
    return format_checked(out, out_size, "raw path", "%s.raw", prefix);
}
typedef enum bench_metric_format {
    BENCH_METRIC_RATIO = 0,
    BENCH_METRIC_BYTES = 1,
    BENCH_METRIC_COUNT = 2,
    BENCH_METRIC_SPEED = 3,
    BENCH_METRIC_RATE = 4
} bench_metric_format;

typedef struct bench_metric_descriptor {
    const char *name;
    const char *short_name;
    size_t stats_offset;
    size_t value_offset;
    bench_metric_format format;
} bench_metric_descriptor;

#define BENCH_METRIC(field, short_name, format)                               \
    {                                                                         \
        #field, short_name, offsetof(bench_test_metrics, field),               \
            offsetof(bench_test_sample, field), format                         \
    }

static const bench_metric_descriptor metric_descriptors[] = {
    BENCH_METRIC(io_bytes, "io_bytes", BENCH_METRIC_BYTES),
    BENCH_METRIC(io_operations, "io_ops", BENCH_METRIC_COUNT),
    BENCH_METRIC(io_bytes_per_second, "io_speed", BENCH_METRIC_SPEED),
    BENCH_METRIC(io_operations_per_second, "io_rate", BENCH_METRIC_RATE),
    BENCH_METRIC(compression_efficiency, "ratio", BENCH_METRIC_RATIO),
    BENCH_METRIC(compression_efficiency_actual, "ratio_disk",
                 BENCH_METRIC_RATIO),
    BENCH_METRIC(metadata_overhead, "meta", BENCH_METRIC_RATIO),
    BENCH_METRIC(metadata_overhead_actual, "meta_disk", BENCH_METRIC_RATIO),
    BENCH_METRIC(free_space_ratio, "free", BENCH_METRIC_RATIO),
    BENCH_METRIC(allocator_fragmentation, "frag", BENCH_METRIC_RATIO),
    BENCH_METRIC(sparse_hole_ratio, "holes", BENCH_METRIC_RATIO),
    BENCH_METRIC(cache_hit_ratio, "cache_hit", BENCH_METRIC_RATIO),
};
#define METRIC_COUNT (sizeof(metric_descriptors) / sizeof(metric_descriptors[0]))

static const bench_value_stats *metric_stats(const bench_test_metrics *metrics,
                                             size_t index) {
    const bench_metric_descriptor *metric = &metric_descriptors[index];
    return (const bench_value_stats *)((const unsigned char *)metrics +
                                       metric->stats_offset);
}

static double metric_value(const bench_test_sample *sample, size_t index) {
    const bench_metric_descriptor *metric = &metric_descriptors[index];
    const unsigned char *value =
        (const unsigned char *)sample + metric->value_offset;
    if (metric->format == BENCH_METRIC_BYTES ||
        metric->format == BENCH_METRIC_COUNT) {
        return (double)*(const uint64_t *)value;
    }
    return *(const double *)value;
}

static int value_precision(double error, bench_metric_format format) {
    if (!(error > 0.0) || !isfinite(error)) {
        return format == BENCH_METRIC_COUNT ? 0 : 2;
    }
    int digits = 0;
    while (fabs(error) < 1.0 && digits < 9) {
        error *= 10.0;
        ++digits;
    }
    return digits + 1;
}

static const char *scaled_unit(const char *const *units, size_t count,
                               double base, double value, double *scale) {
    double magnitude = fabs(value);
    if (!isfinite(magnitude)) {
        magnitude = 0.0;
    }
    size_t index = 0;
    *scale = 1.0;
    while (magnitude >= base && index + 1 < count) {
        magnitude /= base;
        *scale *= base;
        ++index;
    }
    return units[index];
}

static const char *metric_unit(bench_metric_format format, double value,
                               double *scale) {
    static const char *const byte_units[] = {"B",   "KiB", "MiB",
                                             "GiB", "TiB", "PiB"};
    static const char *const speed_units[] = {"B/s",   "KiB/s", "MiB/s",
                                              "GiB/s", "TiB/s", "PiB/s"};
    static const char *const count_units[] = {"op", "kop", "Mop", "Gop", "Top"};
    static const char *const rate_units[] = {"op/s", "kop/s", "Mop/s", "Gop/s",
                                             "Top/s"};
    switch (format) {
    case BENCH_METRIC_BYTES:
        return scaled_unit(byte_units,
                           sizeof(byte_units) / sizeof(byte_units[0]), 1024.0,
                           value, scale);
    case BENCH_METRIC_COUNT:
        return scaled_unit(count_units,
                           sizeof(count_units) / sizeof(count_units[0]), 1000.0,
                           value, scale);
    case BENCH_METRIC_SPEED:
        return scaled_unit(speed_units,
                           sizeof(speed_units) / sizeof(speed_units[0]), 1024.0,
                           value, scale);
    case BENCH_METRIC_RATE:
        return scaled_unit(rate_units,
                           sizeof(rate_units) / sizeof(rate_units[0]), 1000.0,
                           value, scale);
    default:
        return "";
    }
}

static int format_metric_value(const bench_metric_descriptor *metric,
                               const bench_value_stats *stats, char *out,
                               size_t out_size) {
    double scale = 1.0;
    const char *unit = metric_unit(metric->format, stats->mean, &scale);
    const double scaled_error = stats->standard_error / scale;
    const int precision = value_precision(scaled_error, metric->format);
    const char *separator = unit[0] == '\0' ? "" : " ";

    if (scaled_error > 0.0 && isfinite(scaled_error)) {
        return format_checked(out, out_size, "metric value",
                              "%.*f \u00B1 %.*f%s%s", precision,
                              stats->mean / scale, precision, scaled_error,
                              separator, unit);
    }
    return format_checked(out, out_size, "metric value", "%.*f%s%s",
                          precision, stats->mean / scale, separator, unit);
}

static void print_table_header(void) {
    printf("%-16s", "test");
    for (size_t i = 0; i < METRIC_COUNT; ++i) {
        putchar(',');
        printf("%-21s", metric_descriptors[i].short_name);
    }
    printf("\n");
}

static void print_human_header(void) {
    printf("%-16s", "test");
    for (size_t i = 0; i < METRIC_COUNT; ++i) {
        printf("\t%-28s", metric_descriptors[i].short_name);
    }
    printf("\n");
}

static void print_human(const char *test_name,
                        const bench_test_result *result) {
    char cells[METRIC_COUNT][64];

    printf("%-16s", test_name);
    for (size_t i = 0; i < METRIC_COUNT; ++i) {
        format_metric_value(&metric_descriptors[i],
                            metric_stats(&result->metrics, i), cells[i],
                            sizeof(cells[i]));
        printf("\t%-28s", cells[i]);
    }
    printf("\n");
}

static void print_summary(const char *test_name,
                          const bench_test_result *result) {
    char cells[METRIC_COUNT][48];

    printf("%-16s", test_name);
    for (size_t i = 0; i < METRIC_COUNT; ++i) {
        const bench_value_stats *stats = metric_stats(&result->metrics, i);
        if (stats->standard_error > 0.0 &&
            isfinite(stats->standard_error)) {
            snprintf(cells[i], sizeof(cells[i]), "%.4g \u00B1 %.2g",
                     stats->mean, stats->standard_error);
        } else {
            snprintf(cells[i], sizeof(cells[i]), "%.4g", stats->mean);
        }
        putchar(',');
        printf("%-21s", cells[i]);
    }
    printf("\n");
}

static void print_details(const char *test_name,
                          const bench_test_result *result) {
    printf("# %s\n", test_name);
    printf("%-28s,%8s", "metric", "runs");
    for (size_t i = 0; i < result->snapshots; ++i) {
        printf(",%14zu", i + 1);
    }
    printf(",%14s,%14s\n", "mean", "error");

    for (size_t metric = 0; metric < METRIC_COUNT; ++metric) {
        const bench_value_stats *stats =
            metric_stats(&result->metrics, metric);
        printf("%-28s,%8zu", metric_descriptors[metric].name,
               result->snapshots);
        for (size_t i = 0; i < result->snapshots; ++i) {
            printf(",%14.6g", metric_value(&result->samples[i], metric));
        }
        printf(",%14.6g,%14.6g\n", stats->mean, stats->standard_error);
    }
}

static int print_result(const char *test_name, bench_output_mode mode,
                        const bench_test_result *result) {
    if (!result) {
        fprintf(stderr, "result: %s has no measurements\n",
                test_name ? test_name : "(unnamed)");
        return 1;
    }
    switch (mode) {
    case BENCH_OUTPUT_SUMMARY:
        print_summary(test_name, result);
        break;
    case BENCH_OUTPUT_DETAILS:
        print_details(test_name, result);
        break;
    case BENCH_OUTPUT_HUMAN:
        print_human(test_name, result);
        break;
    default:
        fprintf(stderr, "result: unknown output mode %d\n", (int)mode);
        return 1;
    }
    return BENCH_OK;
}

bench_test *bench_test_start(bench_test_config config,
                             bench_engine_config engine) {
    if (!config.measurements || !config.name || !engine.name) {
        fprintf(stderr, "start: invalid suite or engine configuration "
                        "(measurements=%zu, suite=%s, engine=%s)\n",
                config.measurements, config.name ? config.name : "(null)",
                engine.name ? engine.name : "(null)");
        return NULL;
    }

    printf("%s %s\n", config.name, engine.name);
    if (config.output_mode == BENCH_OUTPUT_SUMMARY) {
        print_table_header();
    } else if (config.output_mode == BENCH_OUTPUT_HUMAN) {
        print_human_header();
    }

    char archive_base[BENCH_EXAMPLE_PATH_MAX];
    const char *archive_pattern = config.measurements > 1
                                      ? "out/%s_%s_%%zu"
                                      : "out/%s_%s";
    if (format_checked(archive_base, sizeof(archive_base), "archive base",
                       archive_pattern, config.name, engine.name)) {
        return NULL;
    }

    bench_test *test = (bench_test *)calloc(1, sizeof(*test));
    if (!test) {
        fprintf(stderr, "start: out of memory\n");
        return NULL;
    }
    test->config = config;
    test->engine = engine;
    test->data_seed = bench_derive_seed(config.seed, BENCH_SEED_DATA);
    test->run = bench_run_create(archive_base, engine.engine, &engine,
                                 config.measurements, config.seed);
    if (!test->run) {
        fprintf(stderr, "start: cannot create archives for %s\n", archive_base);
        free(test);
        return NULL;
    }
    return test;
}

int bench_run_operation(bench_test *test, bench_operation_config operation) {
    if (!test || !operation.name) {
        fprintf(stderr, "operation: invalid %s\n",
                !test ? "test handle" : "operation name");
        return 1;
    }
    free(test->raw_paths);
    test->raw_paths = NULL;
    test->raw_count = 0;

    char test_name[BENCH_EXAMPLE_PATH_MAX];
    if (build_test_name(test, operation.name, test_name,
                        sizeof(test_name)) != BENCH_OK) {
        fprintf(stderr, "operation: cannot build test name\n");
        return 1;
    }

    bench_data_source *source = NULL;
    if (bench_operation_uses_data(operation.test.operation)) {
        const bench_data_probabilities *probabilities =
            operation.override_probabilities ? &operation.probabilities
                                             : &test->config.data_probabilities;
        source = bench_data_source_create(&test->config.data, probabilities,
                                          test->data_seed);
        if (!source) {
            fprintf(stderr, "%s: cannot create data source from %zu files\n",
                    test_name, test->config.data.count);
            return 1;
        }
    }
    test->data_seed = bench_derive_seed(test->data_seed, BENCH_SEED_DATA);

    bench_test_config config = operation.test;
    config.operation_weights = operation.operation_weights;
    config.source = source;
    config.stop_mode =
        resolve_stop_mode(operation.stop_mode, test->config.stop_mode);
    config.operations = resolve_limit(operation.operations,
                                      test->config.operations);
    config.target_bytes = resolve_limit(operation.target_bytes,
                                        test->config.target_bytes);

    bench_test_result result;
    memset(&result, 0, sizeof(result));
    const int status = bench_run_execute(test->run, &config, &result);
    int output_status = BENCH_OK;
    if (status != BENCH_OK) {
        fprintf(stderr, "%s: %s\n", test_name, status_name(status));
    } else {
        output_status = print_result(test_name, test->config.output_mode,
                                     &result);
    }
    bench_test_result_free(&result);
    bench_data_source_destroy(source);
    return status != BENCH_OK || output_status != BENCH_OK;
}

static int ensure_raw_export(bench_test *test) {
    if (!test) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (test->raw_paths) {
        return BENCH_OK;
    }

    const size_t count = bench_run_archive_count(test->run);
    if (!count) {
        fprintf(stderr, "compare: test has no archives\n");
        return BENCH_INVALID_ARGUMENT;
    }
    char (*paths)[BENCH_EXAMPLE_PATH_MAX] = calloc(count, sizeof(*paths));
    if (!paths) {
        fprintf(stderr, "compare: out of memory\n");
        return BENCH_NO_MEMORY;
    }
    for (size_t i = 0; i < count; ++i) {
        if (build_raw_path(test, i, paths[i], sizeof(paths[i])) != BENCH_OK) {
            free(paths);
            return BENCH_INVALID_ARGUMENT;
        }
        const int status =
            export_stream(test->run, test->engine.engine, i, paths[i]);
        if (status != BENCH_OK) {
            free(paths);
            return status;
        }
    }
    test->raw_paths = paths;
    test->raw_count = count;
    return BENCH_OK;
}

int bench_test_compare_raw(bench_test *left, bench_test *right) {
    if (!left || !right) {
        fprintf(stderr, "compare: invalid test handle (%s)\n",
                !left ? "left" : "right");
        return 1;
    }
    const size_t left_count = bench_run_archive_count(left->run);
    const size_t right_count = bench_run_archive_count(right->run);
    if (left_count != right_count) {
        fprintf(stderr, "compare: archive count differs (%zu vs %zu)\n",
                left_count, right_count);
        return 1;
    }
    if (ensure_raw_export(left) != BENCH_OK ||
        ensure_raw_export(right) != BENCH_OK) {
        return 1;
    }

    int failures = 0;
    for (size_t i = 0; i < left->raw_count; ++i) {
        failures += compare_files(left->raw_paths[i], right->raw_paths[i]);
    }
    return failures;
}

int bench_test_end(bench_test *test) {
    (void)test;
    printf("\n");
    return 0;
}

int bench_test_finalize(bench_test *test) {
    if (!test) {
        return 0;
    }
    bench_run_destroy(test->run);
    free(test->raw_paths);
    free(test);
    return 0;
}

static int export_error(const char *path, size_t index, int status) {
    fprintf(stderr, "export %s (run %zu): %s\n", path, index,
            status_name(status));
    return status;
}

static int export_stream(bench_run *run, bench_engine engine, size_t index,
                         const char *path) {
    bench_archive *archive = bench_run_archive(run, index);
    if (!archive) {
        return export_error(path, index, BENCH_INVALID_ARGUMENT);
    }

    bench_archive_state state;
    uint8_t buffer[BENCH_EXAMPLE_EXPORT_CHUNK];
    FILE *file = NULL;
    int status = bench_archive_get_state(archive, &state);
    uint64_t remaining = state.uncompressed_bytes;

    if (status != BENCH_OK) {
        return export_error(path, index, status);
    }

    status = bench_archive_rewind(archive);
    if (status != BENCH_OK) {
        return export_error(path, index, status);
    }

    file = fopen(path, "wb");
    if (!file) {
        return export_error(path, index, BENCH_IO_ERROR);
    }

    while (remaining > 0) {
        const uint64_t chunk =
            remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        status = bench_op(archive, engine, BENCH_OP_READ, chunk, 0, buffer);
        if (status != BENCH_OK) {
            fclose(file);
            return export_error(path, index, status);
        }
        if (fwrite(buffer, 1, (size_t)chunk, file) != (size_t)chunk) {
            fclose(file);
            return export_error(path, index, BENCH_IO_ERROR);
        }
        remaining -= chunk;
    }

    if (fclose(file)) {
        return export_error(path, index, BENCH_IO_ERROR);
    }
    return BENCH_OK;
}

static int compare_files(const char *left_path, const char *right_path) {
    FILE *left = fopen(left_path, "rb");
    FILE *right = fopen(right_path, "rb");
    uint8_t left_chunk[BENCH_EXAMPLE_EXPORT_CHUNK];
    uint8_t right_chunk[BENCH_EXAMPLE_EXPORT_CHUNK];
    uint64_t offset = 0;
    int result = 0;

    if (!left || !right) {
        fprintf(stderr, "compare: cannot open %s or %s\n", left_path,
                right_path);
        if (left) fclose(left);
        if (right) fclose(right);
        return 1;
    }

    for (;;) {
        const size_t left_read =
            fread(left_chunk, 1, sizeof(left_chunk), left);
        const size_t right_read =
            fread(right_chunk, 1, sizeof(right_chunk), right);
        if (left_read != right_read) {
            printf("compare: %s and %s differ at offset %" PRIu64 "\n",
                   left_path, right_path, offset + left_read);
            result = 1;
            break;
        }
        if (!left_read) {
            break;
        }
        for (size_t i = 0; i < left_read; ++i) {
            if (left_chunk[i] != right_chunk[i]) {
                printf("compare: %s and %s differ at offset %" PRIu64 "\n",
                       left_path, right_path, offset + i);
                result = 1;
                break;
            }
        }
        if (result) {
            break;
        }
        offset += left_read;
    }

    const int left_closed = fclose(left);
    const int right_closed = fclose(right);
    if (left_closed || right_closed) {
        fprintf(stderr, "compare: close failed\n");
        return 1;
    }
    return result;
}
