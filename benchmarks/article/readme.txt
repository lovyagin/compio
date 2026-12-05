Article benchmark source layout

The CMake project and test sources live in benchmarks/article. Build and test
authoring instructions are in build.txt.

report/             Log parser and figure/table/report generator. See build.txt.

src/
  common_config.h   Declarations of shared suite configurations.
  common_config.c   Definitions of shared suite configurations; compiled once
                    in article_bench and linked into every test.
  test_example.c    Example test with its own main(). Files named test*.c are
                    discovered by CMake and built as separate executables.

src/bench/          Core API and runner. See bench/readme.txt.
  bench.h
  bench_internal.hpp
  bench.cpp
  bench_run.h
  bench_run.cpp
  bench_stats.cpp

src/engine/         Storage engines. See engine/readme.txt.
  engine_compio.cpp
  engine_stdio.cpp
  engine_zran.cpp
  engine_seekable_zstd.cpp

src/data/           Input data and random generation. See data/readme.txt.
  bench_data.cpp
  bench_random.cpp

src/api/            Test-facing harness and output. See api/readme.txt.
  bench_example_api.h
  bench_example_api.c

Dependencies point from tests to api/ and bench/, then to engine/ and data/.
Engine vtables are linked into article_bench and selected through bench.h
constants. No test-specific policy lives in the core library.
