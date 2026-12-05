api/
Test-facing harness used by test_*.c files in src/.

- bench_example_api.h: operation config with optional overrides for the global
  operation/byte stop limit, data class mix, BENCH_OP_RANDOM_AT weights and
  archive_position locality fields, opaque bench_test handle and helpers.
- bench_example_api.c: starts tests, runs operations, prints SUMMARY/DETAILS/
  HUMAN views, exports raw streams and compares them between engines. Test
  operation sequences are written in the individual src/test_*.c files.

This is test organization support, not a storage engine or low-level runner.
Tests live in src/ and include this API by basename.
