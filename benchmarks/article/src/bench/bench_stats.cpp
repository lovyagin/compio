#include "bench.h"

#include <cmath>

/**
 * Generic helper: compute mean, sample standard error, min and max.
 *
 * The standard error is sqrt(sum((x - mean)^2) / (n - 1) / n). This is the
 * standard error of the mean for independent benchmark runs. A single run has
 * no measurable spread, so its standard error is reported as zero.
 */
template <typename Sample, typename Getter>
static bench_value_stats compute_value_stats(const Sample *states,
                                             size_t count, Getter get) {
    bench_value_stats result{};
    result.samples = count;
    if (states == nullptr || !count) {
        return result;
    }

    double mean = 0.0;
    double minimum = get(states[0]);
    double maximum = minimum;
    for (size_t i = 0; i < count; ++i) {
        const double value = get(states[i]);
        mean += value;
        if (value < minimum) {
            minimum = value;
        }
        if (value > maximum) {
            maximum = value;
        }
    }
    mean /= static_cast<double>(count);

    double standard_error = 0.0;
    if (count > 1) {
        double squared_deviations = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const double delta = get(states[i]) - mean;
            squared_deviations += delta * delta;
        }
        const double sample_variance =
            squared_deviations / static_cast<double>(count - 1);
        standard_error = std::sqrt(sample_variance / static_cast<double>(count));
    }

    result.mean = mean;
    result.standard_error = standard_error;
    result.min = minimum;
    result.max = maximum;
    return result;
}

void bench_metric_stats(const bench_test_sample *samples, size_t count,
                        bench_test_metrics *stats) {
    if (stats == nullptr) {
        return;
    }

    stats->io_bytes = compute_value_stats(
        samples, count, [](const bench_test_sample &s) { return s.io_bytes; });
    stats->io_operations = compute_value_stats(
        samples, count,
        [](const bench_test_sample &s) { return s.io_operations; });
    stats->io_bytes_per_second = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.io_bytes_per_second;
        });
    stats->io_operations_per_second = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.io_operations_per_second;
        });
    stats->compression_efficiency = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.compression_efficiency;
        });
    stats->compression_efficiency_actual = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.compression_efficiency_actual;
        });
    stats->metadata_overhead = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.metadata_overhead;
        });
    stats->metadata_overhead_actual = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.metadata_overhead_actual;
        });
    stats->free_space_ratio = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.free_space_ratio;
        });
    stats->allocator_fragmentation = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.allocator_fragmentation;
        });
    stats->sparse_hole_ratio = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.sparse_hole_ratio;
        });
    stats->cache_hit_ratio = compute_value_stats(
        samples, count, [](const bench_test_sample &s) {
            return s.cache_hit_ratio;
        });
}
