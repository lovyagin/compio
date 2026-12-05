engine/
Storage engines exposed to the benchmark.

- engine_compio.cpp: compio archive engine and its bench_compio_ops vtable.
- engine_stdio.cpp: uncompressed stdio baseline and bench_stdio_ops.
- engine_zran.cpp: gzip/zran engine and bench_zran_ops.
- engine_seekable_zstd.cpp: zstd seekable-format engine and
  bench_seekable_zstd_ops.

Each file implements the internal vtable declared in bench/bench_internal.hpp.
Engine code is linked into article_bench and selected through bench.h constants.
