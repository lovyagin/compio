#include "common_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

uint64_t bench_env_uint64(const char *name, uint64_t default_value,
                          uint64_t min, uint64_t max) {
    const char *value = getenv(name);
    if (value == NULL || value[0] == '\0') {
        return default_value;
    }

    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (value[0] < '0' || value[0] > '9' || errno != 0 || end == value ||
        *end != '\0' || parsed < min || parsed > max) {
        fprintf(stderr,
                "%s: invalid value '%s' (expected decimal uint64 in "
                "[%" PRIu64 ", %" PRIu64 "])\n",
                name, value, min, max);
        abort();
    }
    return (uint64_t)parsed;
}

int64_t bench_ins_del_target_bytes(void) {
    uint64_t percent =
        bench_env_uint64(BENCH_ENV_INS_DEL_PERCENT, 10, 0, 100);
    /* A negative scale of zero inherits the limit, so use one byte instead. */
    return percent == 0 ? 1 : -(int64_t)percent;
}

bench_test_config configure_test(uint64_t size) {
    bench_test_config config;
    bench_test_config_init(&config);

    /* One name buffer is enough: each test calls configure_test() once. */
    static char name[64];
    if (size % (UINT64_C(1024) * UINT64_C(1024)) == 0) {
        snprintf(name, sizeof(name), "bench_%" PRIu64 "MiB",
                 size / (UINT64_C(1024) * UINT64_C(1024)));
    } else if (size % UINT64_C(1024) == 0) {
        snprintf(name, sizeof(name), "bench_%" PRIu64 "KiB",
                 size / UINT64_C(1024));
    } else {
        snprintf(name, sizeof(name), "bench_%" PRIu64 "B", size);
    }
    config.name = name;

    config.seed = bench_env_uint64(BENCH_ENV_SEED, 1, 1, UINT64_MAX);
    config.measurements = 1;
    config.stop_mode = BENCH_STOP_BYTES;
    config.target_bytes = size;
    config.output_mode = BENCH_OUTPUT_HUMAN;

    config.data_probabilities.good = 0.55;
    config.data_probabilities.bad = 0.25;
    config.data_probabilities.incompressible = 0.10;
    config.data_probabilities.zeros = 0.10;

    bench_example_add_source(&config.data, "data/enwik9", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/dickens", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/mr", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/nci", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/osdb", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/reymont", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/samba", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/webster", BENCH_DATA_GOOD);
    bench_example_add_source(&config.data, "data/silesia/xml", BENCH_DATA_GOOD);

    bench_example_add_source(&config.data, "data/silesia/mozilla", BENCH_DATA_BAD);
    bench_example_add_source(&config.data, "data/silesia/ooffice", BENCH_DATA_BAD);
    bench_example_add_source(&config.data, "data/silesia/sao", BENCH_DATA_BAD);
    bench_example_add_source(&config.data, "data/silesia/x-ray", BENCH_DATA_BAD);

    bench_example_add_source(&config.data, "data/random.bin", BENCH_DATA_INCOMPRESSIBLE);

    return config;
}
