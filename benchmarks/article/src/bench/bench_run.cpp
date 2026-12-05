#include "bench_run.h"
#include "bench_internal.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

struct bench_run {
    bench_engine engine = BENCH_ENGINE_COMPIO;
    bench_engine_config config{};
    std::string archive_base;
    uint64_t seed = 0;
    std::vector<bench_archive *> archives;
    std::vector<bench_rng *> size_rng;
    std::vector<bench_rng *> position_rng;
    std::vector<bench_rng *> operation_rng;
};

static std::string archive_path(const std::string &base, size_t index,
                                size_t archive_count) {
    std::string pattern = base;
    if (archive_count > 1 && pattern.find('%') == std::string::npos) {
        pattern += "_%zu";
    }
    char path[1024];
    const int written = std::snprintf(path, sizeof(path), pattern.c_str(),
                                      index);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(path)) {
        return std::string();
    }
    return std::string(path, static_cast<size_t>(written));
}

static int ensure_buffer(std::vector<uint8_t> *buffer, uint64_t size) {
    if (size <= buffer->size()) {
        return BENCH_OK;
    }
    try {
        buffer->resize(static_cast<size_t>(size));
        return BENCH_OK;
    } catch (const std::bad_alloc &) {
        return BENCH_NO_MEMORY;
    }
}

static uint64_t draw_size(bench_rng *rng, const bench_random_spec *spec,
                          uint64_t reference) {
    if (spec->kind == BENCH_RANDOM_FIXED) {
        const double scale =
            spec->percent ? static_cast<double>(reference) / 100.0 : 1.0;
        const double value = spec->value * scale;
        return value > 0.0 ? static_cast<uint64_t>(value) : 0;
    }
    return bench_random_size(rng, spec, reference);
}

static bool stop_reached(const bench_test_config *test, uint64_t io_bytes,
                         uint64_t io_operations) {
    return test->stop_mode == BENCH_STOP_BYTES
               ? io_bytes >= test->target_bytes
               : io_operations >= test->operations;
}

static bool operation_weights_valid(const bench_operation_weights *weights) {
    if (weights == nullptr) {
        return false;
    }
    const double values[] = {weights->overwrite_at, weights->read_at,
                             weights->insert_at, weights->delete_at};
    double total = 0.0;
    for (double value : values) {
        if (!std::isfinite(value) || value < 0.0) {
            return false;
        }
        total += value;
    }
    return total > 0.0;
}

static double ratio(uint64_t numerator, uint64_t denominator) {
    return denominator == 0 ? 0.0
                            : static_cast<double>(numerator) /
                                  static_cast<double>(denominator);
}

static void set_sample_metrics(bench_test_sample *sample) {
    const bench_archive_state &s = sample->state;
    sample->io_bytes_per_second =
        s.elapsed_seconds > 0.0
            ? static_cast<double>(sample->io_bytes) / s.elapsed_seconds
            : 0.0;
    sample->io_operations_per_second =
        s.elapsed_seconds > 0.0
            ? static_cast<double>(sample->io_operations) / s.elapsed_seconds
            : 0.0;
    sample->compression_efficiency =
        ratio(s.uncompressed_bytes, s.archive_bytes);
    sample->compression_efficiency_actual =
        ratio(s.uncompressed_bytes, s.disk_bytes);
    sample->metadata_overhead = ratio(s.metadata_bytes, s.archive_bytes);
    sample->metadata_overhead_actual = ratio(s.metadata_bytes, s.disk_bytes);
    sample->free_space_ratio = ratio(s.free_bytes, s.uncompressed_bytes);
    const double fragmentation = ratio(s.free_bytes, s.archive_bytes);
    sample->allocator_fragmentation = fragmentation > 1.0 ? 1.0 : fragmentation;
    sample->sparse_hole_ratio = ratio(s.sparse_hole_bytes, s.disk_bytes);
    const double cache_hit = s.cache_hit_ratio;
    sample->cache_hit_ratio =
        cache_hit < 0.0 ? 0.0 : (cache_hit > 1.0 ? 1.0 : cache_hit);
}

bench_run *bench_run_create(const char *archive_base, bench_engine engine,
                            const bench_engine_config *config,
                            size_t archive_count, uint64_t seed) {
    if (archive_base == nullptr || archive_base[0] == '\0' ||
        !archive_count) {
        return nullptr;
    }

    bench_run *run = new (std::nothrow) bench_run();
    if (run == nullptr) {
        return nullptr;
    }
    run->engine = engine;
    run->archive_base = archive_base;
    run->seed = seed;
    if (config != nullptr) {
        run->config = *config;
    } else {
        bench_engine_config_default(engine, &run->config);
    }

    try {
        run->archives.reserve(archive_count);
        run->size_rng.reserve(archive_count);
        run->position_rng.reserve(archive_count);
        run->operation_rng.reserve(archive_count);
    } catch (const std::bad_alloc &) {
        bench_run_destroy(run);
        return nullptr;
    }

    for (size_t i = 0; i < archive_count; ++i) {
        const std::string path =
            archive_path(run->archive_base, i, archive_count);
        if (path.empty()) {
            bench_run_destroy(run);
            return nullptr;
        }
        bench_archive *archive =
            bench_archive_create(path.c_str(), engine, &run->config);
        bench_rng *size_rng = bench_rng_create(
            bench_derive_seed(seed, BENCH_SEED_SIZE + static_cast<unsigned>(i * 2)));
        bench_rng *position_rng = bench_rng_create(
            bench_derive_seed(seed, BENCH_SEED_POSITION +
                                        static_cast<unsigned>(i * 2)));
        bench_rng *operation_rng = bench_rng_create(
            bench_derive_seed(seed, BENCH_SEED_OPERATION +
                                        static_cast<unsigned>(i)));
        if (archive == nullptr || size_rng == nullptr ||
            position_rng == nullptr || operation_rng == nullptr) {
            if (archive != nullptr) {
                bench_archive_close(archive);
            }
            bench_rng_destroy(size_rng);
            bench_rng_destroy(position_rng);
            bench_rng_destroy(operation_rng);
            bench_run_destroy(run);
            return nullptr;
        }
        run->archives.push_back(archive);
        run->size_rng.push_back(size_rng);
        run->position_rng.push_back(position_rng);
        run->operation_rng.push_back(operation_rng);
    }
    return run;
}

void bench_run_destroy(bench_run *run) {
    if (run == nullptr) {
        return;
    }
    for (bench_archive *archive : run->archives) {
        bench_archive_close(archive);
    }
    for (bench_rng *rng : run->size_rng) {
        bench_rng_destroy(rng);
    }
    for (bench_rng *rng : run->position_rng) {
        bench_rng_destroy(rng);
    }
    for (bench_rng *rng : run->operation_rng) {
        bench_rng_destroy(rng);
    }
    delete run;
}

size_t bench_run_archive_count(const bench_run *run) {
    return run == nullptr ? 0 : run->archives.size();
}

bench_archive *bench_run_archive(bench_run *run, size_t index) {
    if (run == nullptr || index >= run->archives.size()) {
        return nullptr;
    }
    return run->archives[index];
}

void bench_test_config_init(bench_test_config *config) {
    if (config == nullptr) {
        return;
    }
    std::memset(config, 0, sizeof(*config));
    config->name = "bench";
    config->seed = UINT64_C(0x123456789abcdef0);
    bench_data_set_init(&config->data);
    config->data_probabilities.good = 0.55;
    config->data_probabilities.bad = 0.25;
    config->data_probabilities.incompressible = 0.10;
    config->data_probabilities.zeros = 0.10;
    config->stop_mode = BENCH_STOP_OPERATIONS;
    config->operations = 1000;
    config->target_bytes = 16 * 1024 * 1024;
    config->output_mode = BENCH_OUTPUT_SUMMARY;
}

void bench_test_config_default(bench_operation operation,
                               bench_test_config *config) {
    if (config == nullptr) {
        return;
    }
    bench_test_config_init(config);
    config->operation = operation;
    config->size.kind = BENCH_RANDOM_FIXED;
    config->size.value = 16 * 1024;
    config->archive_position.kind = BENCH_RANDOM_FIXED;
    config->archive_position.value = 0;
    if (config->operations == 0) {
        config->operations = 1000;
    }
    config->measurements = 1;
    config->prepare_before_measurement =
        operation == BENCH_OP_WRITE || operation == BENCH_OP_INSERT_AT
            ? BENCH_PREPARE_CONTINUE
            : BENCH_PREPARE_REWIND;
    if (operation == BENCH_OP_RANDOM_AT) {
        config->prepare_before_measurement = BENCH_PREPARE_REOPEN;
    }
}

int bench_run_execute(bench_run *run, const bench_test_config *test,
                      bench_test_result *result) {
    bench_test_result local{};
    bench_test_result &out = result != nullptr ? *result : local;
    out = bench_test_result{};
    if (run == nullptr || test == nullptr) {
        out.status = BENCH_INVALID_ARGUMENT;
        return out.status;
    }

    out.archives = run->archives.size();
    out.operations =
        test->stop_mode == BENCH_STOP_OPERATIONS ? test->operations : 0;
    out.status = BENCH_OK;

    if ((test->stop_mode != BENCH_STOP_OPERATIONS &&
         test->stop_mode != BENCH_STOP_BYTES) ||
        (test->stop_mode == BENCH_STOP_OPERATIONS && test->operations == 0) ||
        (test->stop_mode == BENCH_STOP_BYTES && test->target_bytes == 0) ||
        (test->operation == BENCH_OP_RANDOM_AT &&
         !operation_weights_valid(&test->operation_weights)) ||
        (bench_operation_uses_data(test->operation) &&
         test->source == nullptr)) {
        out.status = BENCH_INVALID_ARGUMENT;
        return out.status;
    }

    std::vector<bench_test_sample> samples;
    std::vector<uint8_t> buffer;
    try {
        samples.reserve(out.archives);
    } catch (const std::bad_alloc &) {
        out.status = BENCH_NO_MEMORY;
        return out.status;
    }

    int status = BENCH_OK;
    for (size_t archive_index = 0;
         archive_index < run->archives.size() && status == BENCH_OK;
         ++archive_index) {
        bench_archive *archive = run->archives[archive_index];
        switch (test->prepare_before_measurement) {
        case BENCH_PREPARE_CONTINUE:
            break;
        case BENCH_PREPARE_REWIND:
            status = bench_archive_rewind(archive);
            break;
        case BENCH_PREPARE_REOPEN:
            status = bench_archive_reopen(archive);
            break;
        default:
            status = BENCH_INVALID_ARGUMENT;
            break;
        }
        if (status != BENCH_OK) {
            break;
        }

        bench_archive_state before{};
        status = bench_archive_get_state(archive, &before);
        if (status != BENCH_OK) {
            break;
        }
        uint64_t logical_size = before.uncompressed_bytes;
        uint64_t read_cursor = 0;
        uint64_t previous_position = UINT64_MAX;
        uint64_t io_operations = 0;
        uint64_t io_bytes = 0;
        bench_archive_reset_timer(archive);

        bench_rng *size_rng = run->size_rng[archive_index];
        bench_rng *position_rng = run->position_rng[archive_index];
        bench_rng *operation_rng = run->operation_rng[archive_index];

        for (uint64_t iteration = 0;
             status == BENCH_OK &&
             !stop_reached(test, io_bytes, io_operations);
             ++iteration) {
            bench_operation operation = test->operation;
            if (operation == BENCH_OP_RANDOM_AT) {
                status = bench_random_choose(operation_rng,
                                             &test->operation_weights,
                                             &operation);
                if (status != BENCH_OK) {
                    break;
                }
            }

            const uint64_t reference =
                bench_operation_uses_data(operation)
                    ? bench_data_source_size(test->source)
                    : logical_size;
            uint64_t size = draw_size(size_rng, &test->size, reference);
            uint64_t position = 0;
            if (operation == BENCH_OP_OVERWRITE_AT ||
                operation == BENCH_OP_READ_AT ||
                operation == BENCH_OP_INSERT_AT ||
                operation == BENCH_OP_DELETE_AT) {
                position = bench_random_position(
                    position_rng, &test->archive_position, logical_size,
                    previous_position);
                /* Never start a non-insert op exactly at EOF: the size clamp
                 * below would yield a zero-byte request. Move one byte back. */
                if (operation != BENCH_OP_INSERT_AT && logical_size > 0 &&
                    position >= logical_size) {
                    position = logical_size - 1;
                }
            }

            switch (operation) {
            case BENCH_OP_WRITE:
            case BENCH_OP_INSERT_AT:
                break;
            case BENCH_OP_READ:
                if (logical_size == 0) {
                    size = 0;
                } else {
                    if (read_cursor >= logical_size) {
                        status = bench_archive_rewind(archive);
                        read_cursor = 0;
                        if (status != BENCH_OK) {
                            break;
                        }
                    }
                    if (size > logical_size - read_cursor) {
                        size = logical_size - read_cursor;
                    }
                }
                break;
            case BENCH_OP_OVERWRITE_AT:
            case BENCH_OP_READ_AT:
            case BENCH_OP_DELETE_AT:
                if (size > logical_size - position) {
                    size = logical_size - position;
                }
                break;
            case BENCH_OP_RANDOM_AT:
                break;
            }
            if (status != BENCH_OK) {
                break;
            }
            if (test->stop_mode == BENCH_STOP_BYTES && size == 0) {
                if (test->operation == BENCH_OP_RANDOM_AT) {
                    continue;
                }
                status = BENCH_INVALID_ARGUMENT;
                break;
            }

            status = ensure_buffer(&buffer, size);
            if (status != BENCH_OK) {
                break;
            }
            void *data = size > 0 ? buffer.data() : nullptr;
            if (bench_operation_uses_data(operation) && size > 0) {
                status = bench_data_source_fill(test->source, data, size);
                if (status != BENCH_OK) {
                    break;
                }
            }

            status = bench_op(archive, run->engine, operation, size,
                              static_cast<bench_file_position>(position), data);
            if (status != BENCH_OK) {
                break;
            }
            ++io_operations;
            previous_position = position;
            if (size > UINT64_MAX - io_bytes) {
                io_bytes = UINT64_MAX;
            } else {
                io_bytes += size;
            }

            switch (operation) {
            case BENCH_OP_WRITE:
            case BENCH_OP_INSERT_AT:
                logical_size += size;
                break;
            case BENCH_OP_DELETE_AT:
                logical_size -= size;
                break;
            case BENCH_OP_READ:
                read_cursor += size;
                break;
            case BENCH_OP_OVERWRITE_AT:
                if (position + size > logical_size) {
                    logical_size = position + size;
                }
                break;
            case BENCH_OP_READ_AT:
            case BENCH_OP_RANDOM_AT:
                break;
            }
        }

        if (status != BENCH_OK) {
            break;
        }

        bench_archive_state after{};
        status = bench_archive_get_state(archive, &after);
        if (status != BENCH_OK) {
            break;
        }

        bench_test_sample sample{};
        sample.state = after;
        sample.io_bytes = (after.io_read_bytes - before.io_read_bytes) +
                          (after.io_written_bytes - before.io_written_bytes);
        sample.io_operations = io_operations;
        set_sample_metrics(&sample);
        samples.push_back(sample);
    }

    out.status = status;
    out.snapshots = samples.size();
    bench_metric_stats(samples.data(), samples.size(), &out.metrics);

    if (result != nullptr && !samples.empty()) {
        const size_t bytes = samples.size() * sizeof(bench_test_sample);
        result->samples =
            static_cast<bench_test_sample *>(std::malloc(bytes));
        if (result->samples == nullptr) {
            out.status = BENCH_NO_MEMORY;
            out.snapshots = 0;
            out.metrics = bench_test_metrics{};
            return out.status;
        }
        std::memcpy(result->samples, samples.data(), bytes);
    }
    return status;
}

void bench_test_result_free(bench_test_result *result) {
    if (result == nullptr) {
        return;
    }
    std::free(result->samples);
    std::memset(result, 0, sizeof(*result));
}
