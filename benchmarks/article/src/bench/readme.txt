bench/
Core benchmark API and runner.

- bench.h: public low-level API: statuses, engines, operations, configs,
  archives, data/source types, samples and metrics.
- bench_internal.hpp: internal C++ contract shared with engine implementations:
  engine vtable, archive layout and helper declarations.
- bench.cpp: config defaults, archive lifecycle, operation dispatch, state and
  timing helpers.
- bench_run.h/cpp: high-level run API: creates archives, executes one operation
  batch on all archives, resolves BENCH_OP_RANDOM_AT weights per iteration,
  tracks the previous *_AT position for local draws, derives samples and
  aggregates metrics.
- bench_stats.cpp: mean, standard error, min and max for every metric.

This directory does not contain tests or result formatting.
