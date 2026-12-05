#ifndef ARTICLE_COMMON_CONFIG_H
#define ARTICLE_COMMON_CONFIG_H

#include "bench_example_api.h"

#include <inttypes.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BENCH_ENV_SEED "COMPIO_BENCH_SEED"
#define BENCH_ENV_SIZE "COMPIO_BENCH_SIZE"
#define BENCH_ENV_MEASUREMENTS "COMPIO_BENCH_MEASUREMENTS"
#define BENCH_ENV_INS_DEL_PERCENT "COMPIO_BENCH_INS_DEL_PERCENT"

uint64_t bench_env_uint64(const char *name, uint64_t default_value,
                          uint64_t min, uint64_t max);
int64_t bench_ins_del_target_bytes(void);
bench_test_config configure_test(uint64_t size);

#ifdef __cplusplus
}
#endif

#endif
