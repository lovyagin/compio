#include "bench.h"

#include <cmath>
#include <cstdint>
#include <random>

/**
 * The C API exposes an opaque pointer, so the generator lives in a tiny C++
 * struct and never leaks into the caller's translation unit.
 */
struct bench_rng {
    explicit bench_rng(uint64_t seed) : engine(seed) {}

    std::mt19937_64 engine;
};

bench_rng *bench_rng_create(uint64_t seed) {
    try {
        return new bench_rng(seed);
    } catch (...) {
        return nullptr;
    }
}

void bench_rng_destroy(bench_rng *rng) {
    delete rng;
}

/**
 * Draw one value according to spec.
 *
 * percent == true scales every field by reference_size / 100.0. This makes the
 * same spec reusable for data-file positions, logical positions, and sizes.
 */
static double draw_value(bench_rng *rng, const bench_random_spec *spec,
                         uint64_t reference_size) {
    if (rng == nullptr || spec == nullptr) {
        return 0.0;
    }

    const double scale =
        spec->percent ? static_cast<double>(reference_size) / 100.0 : 1.0;

    if (spec->kind == BENCH_RANDOM_FIXED) {
        return std::floor(spec->value * scale);
    }

    if (spec->kind == BENCH_RANDOM_UNIFORM) {
        double low = spec->min * scale;
        double high = spec->max * scale;
        if (low > high) {
            const double tmp = low;
            low = high;
            high = tmp;
        }
        if (low == high) {
            return low;
        }
        std::uniform_real_distribution<double> distribution(low, high);
        return std::floor(distribution(rng->engine));
    }

    const double mean = spec->mean * scale;
    const double stddev = spec->stddev * scale;
    double value = mean;
    if (stddev > 0.0) {
        std::normal_distribution<double> distribution(mean, stddev);
        value = distribution(rng->engine);
    }

    /*
     * For Gaussian specs min < max enables a hard clamp. The default zeros
     * (and any reversed range) mean "do not clamp", which avoids silently
     * truncating a Gaussian to zero when only mean/stddev were configured.
     */
    if (spec->min < spec->max) {
        const double low = spec->min * scale;
        const double high = spec->max * scale;
        if (value < low) {
            value = low;
        }
        if (value > high) {
            value = high;
        }
    }
    return std::floor(value + 0.5);
}

/**
 * Convert a draw to an unsigned byte count and clamp to [0, limit].
 * The limit itself is allowed: it is the EOF position / empty tail size.
 */
static uint64_t clamp_to_limit(double value, uint64_t limit) {
    if (!(value > 0.0)) {
        return 0;
    }
    if (value >= static_cast<double>(limit)) {
        return limit;
    }
    return static_cast<uint64_t>(value);
}

uint64_t bench_random_size(bench_rng *rng, const bench_random_spec *spec,
                           uint64_t logical_size) {
    return clamp_to_limit(draw_value(rng, spec, logical_size), logical_size);
}

uint64_t bench_random_position(bench_rng *rng, const bench_random_spec *spec,
                               uint64_t logical_size,
                               uint64_t previous_position) {
    if (rng == nullptr || spec == nullptr || logical_size == 0) {
        return 0;
    }
    if (!(spec->local_probability > 0.0) ||
        (!spec->local_fixed && previous_position == UINT64_MAX)) {
        return bench_random_size(rng, spec, logical_size);
    }

    const double probability = spec->local_probability >= 1.0
                                   ? 1.0
                                   : spec->local_probability;
    std::uniform_real_distribution<double> pick(0.0, 1.0);
    if (pick(rng->engine) >= probability) {
        return bench_random_size(rng, spec, logical_size);
    }

    const double scale =
        spec->percent ? static_cast<double>(logical_size) / 100.0 : 1.0;
    const double span = spec->local_span * scale;
    double value = 0.0;
    if (spec->local_fixed) {
        /* Fixed hot window: local draws stay in one non-drifting region so
         * local_probability is the share of requests aimed at the cached set.
         * Reflect to avoid edge pile-up and EOF. */
        const double center = static_cast<double>(logical_size) / 2.0;
        value = center;
        if (spec->local_kind == BENCH_RANDOM_UNIFORM) {
            std::uniform_real_distribution<double> distribution(center - span,
                                                                center + span);
            value = distribution(rng->engine);
        } else if (spec->local_kind == BENCH_RANDOM_GAUSSIAN) {
            std::normal_distribution<double> distribution(center, span);
            value = distribution(rng->engine);
        }
        const double limit = static_cast<double>(logical_size);
        if (value < 0.0) {
            value = -value;
        }
        if (value > limit) {
            value = limit - (value - limit);
        }
        if (value < 0.0) {
            value = 0.0;
        }
        if (value > limit) {
            value = limit;
        }
    } else {
        /* Classic locality: step from the previous position (may drift). */
        double step = 0.0;
        if (spec->local_kind == BENCH_RANDOM_UNIFORM) {
            std::uniform_real_distribution<double> distribution(-span, span);
            step = distribution(rng->engine);
        } else if (spec->local_kind == BENCH_RANDOM_GAUSSIAN) {
            std::normal_distribution<double> distribution(0.0, span);
            step = distribution(rng->engine);
        }
        return clamp_to_limit(
            std::floor(static_cast<double>(previous_position) + step + 0.5),
            logical_size);
    }
    return static_cast<uint64_t>(std::floor(value + 0.5));
}

int bench_random_choose(bench_rng *rng, const bench_operation_weights *weights,
                        bench_operation *operation) {
    if (rng == nullptr || weights == nullptr || operation == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }

    const double values[] = {weights->overwrite_at, weights->read_at,
                             weights->insert_at, weights->delete_at};
    const bench_operation operations[] = {
        BENCH_OP_OVERWRITE_AT, BENCH_OP_READ_AT, BENCH_OP_INSERT_AT,
        BENCH_OP_DELETE_AT};
    const size_t count = sizeof(values) / sizeof(values[0]);

    double total = 0.0;
    size_t last_positive = count;
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(values[i]) || values[i] < 0.0) {
            return BENCH_INVALID_ARGUMENT;
        }
        if (values[i] > 0.0) {
            last_positive = i;
            total += values[i];
        }
    }
    if (!(total > 0.0)) {
        return BENCH_INVALID_ARGUMENT;
    }

    std::uniform_real_distribution<double> distribution(0.0, total);
    const double draw = distribution(rng->engine);
    double cumulative = 0.0;
    for (size_t i = 0; i < count; ++i) {
        if (values[i] <= 0.0) {
            continue;
        }
        cumulative += values[i];
        if (draw < cumulative) {
            *operation = operations[i];
            return BENCH_OK;
        }
    }
    *operation = operations[last_positive];
    return BENCH_OK;
}
