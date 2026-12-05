data/
Input data and random value generation.

- bench_data.cpp: data set registration, seed derivation and data sources that
  fill operation buffers from good/bad/incompressible/zero classes.
- bench_random.cpp: deterministic RNG, fixed/uniform/Gaussian size and position
  distributions, weighted choice for BENCH_OP_RANDOM_AT, and optional local
  position steps for cache-locality studies.

Callers use the public declarations from bench/bench.h. No test policy or output
formatting lives here.
