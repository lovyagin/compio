# Compio Benchmarks

Comprehensive benchmark suite for testing Compio library performance and fragmentation characteristics.

## Available Benchmarks

### 1. **Main Performance Benchmarks** (`compio_benchmarks`)
Google Benchmark-based performance tests for core operations.

**What it tests:**
- Consecutive read/write performance
- Random read/write performance
- Allocator performance across different strategies

**Run:**
```bash
cd build/benchmarks
./compio_benchmarks
```

### Cantor set generation (`cantor_set`, `cantor_compare.py`)
Generates a random Cantor set in R^n: the cube [-1, 1]^n is split into m^n subcubes, each
survives with probability p, the step repeats k times, and the last generation is replaced
by one random point per cube. Every generation is a logical file read sequentially while the
next one is appended, so the working set is the files, not memory. Backends: `stdio` (with
`--fsync=1`, every file is synced once complete), `zstd-stream` (every file is one Zstandard
stream at compio's default level), `ram` and `compio` (any compressor, WAL on or off). All
backends consume the same random stream and print the same checksum. The run reports both
the size of the files and the space allocated to them, which is smaller where a file has
holes.

```bash
cd build/benchmarks
./cantor_set --backend=compio --compressor=zstd --n=3 --m=4 --p=0.1 --k=9 --keep=1
python3 ../../benchmarks/cantor_compare.py ./cantor_set --runs 5 --dir /path/on/disk -- --k=9
```

The expected dimension is `ln(m^n p) / ln(m)`; the run prints it next to the measured one.
Wall time depends on the disk, so compare the `cpu_seconds` line as well.

### Evaluation sweeps (`evaluation/evaluate.py`)
Runs the evaluation experiments as sweeps of `random_modification`
(sequential speed per compressor, cache on and off, allocation strategies, defragmentation
threshold, block size against file size; each configuration is repeated `--reps` times and the
median is reported) and plots them. Each experiment writes a summary CSV
(one row per run) and a series CSV (one row per window of modifications, so the degradation
is visible over time).

```bash
python3 benchmarks/evaluation/evaluate.py run --bin build/benchmarks/random_modification \
    --out results --dir /path/on/disk --data webster --file-mb 256 --ops 100000
python3 benchmarks/evaluation/evaluate.py plot --out results
```

`--data` takes any file (webster from the Silesia corpus, enwik9); the sweeps built on
`random_modification` use its first 32 MiB as the payload. Run on a real disk, not tmpfs. The `cold` experiment and the cold rows of the comparison drop the file
from the page cache before each read measurement (`--cold=1`, via `posix_fadvise`, no root needed).
The defragmentation sweep uses a mix of overwrites, inserts and erases and publishes the header
twice per interval (`--flush-every`), because compaction runs only at a publication that finds
space unused over a whole interval. `random_modification` also reports the share of metadata in the container after the initial
fill (container size minus the bytes the compressor produced).

### Comparison with other libraries (`compare_libs`)
Builds a container with one library from the first `--file-mb` MiB of `--data`, then measures
sequential read, random 4 KiB read and, for the libraries that can modify data in place,
random overwrites and the read speeds after them. Every read is checked against the payload.
Libraries: `stdio`, `compio`, `zstd-seekable` (Seekable Zstd, read only) and `zran` (gzip with
an access-point index, read only; the index size is counted into the container).

```bash
benchmarks/evaluation/fetch_baselines.sh      # sources of Seekable Zstd and zran, then re-run cmake
./build/benchmarks/compare_libs --header
./build/benchmarks/compare_libs --lib=compio --compressor=zstd --data=enwik9 --file-mb=1024 --dir=/path/on/disk
```

`--pattern=hot` reads with the profile of the optimal-usage experiment: gamma distributed read sizes
(shape 2, scale 4096) inside a 128 KiB hot region that moves every `--switch` reads. `evaluate.py`
runs it as the `hotregion` experiment, and the `sparse` experiment compares defragmentation with and
without hole punching (`--punch-holes=1`), where the container size and the disk usage differ.
On macOS cold reads fall back to warm ones: there is no `posix_fadvise` there.

Each row also has the memory a library takes while it builds, reads and overwrites the container: the growth
of the resident size at its peak, without the payload and without the page cache of the system (Linux only).
`--cache-blocks` and `--threads` set the two options that decide it for compio. The `memory` experiment of
`evaluate.py` compares the libraries for three file sizes and compio with several caches.

Seekable Zstd needs the xxhash development package. Pass `--compare-bin` to `evaluate.py run`
to include this comparison in the sweeps. Without `--cold=1` the files stay in the page cache, so read speeds
compare the libraries' own overhead, not the disk; with it every read measurement starts from the disk.

### 2. **Fragmentation Benchmark** (`fragmentation_benchmark`)
Advanced parametric grid testing for memory fragmentation under realistic workloads.

**What it tests:**
- 4 allocation strategies (FIRST_FIT, BEST_FIT, WORST_FIT, NEXT_FIT)
- 6 block sizes (512B - 16KB)
- 5 compression ratios (10% - 90% compressible data)
- 6 deletion patterns (which sizes are deleted, from the middle or at random)
- **Total: 720 test configurations**

**Key metrics:**
- Overhead percentage (wasted space)
- Fragmentation level (0-100)
- Free region count
- Files created/deleted/rewritten

**Run:**
```bash
cd build/benchmarks
./fragmentation_benchmark                    # default: fragmentation_results.*
./fragmentation_benchmark my_test            # custom: my_test.csv, my_test_report.txt
```

**Output:**
- `fragmentation_results.csv` - detailed data for all 720 tests
- `fragmentation_results_report.txt` - human-readable summary with rankings

**Key findings:**
- The allocation strategies differ by a few tenths of a percent of overhead, **BEST_FIT** has the lowest
- Blocks of 2-16 KB have the lowest overhead, blocks of 512 bytes about twice as much

### 3. **File Size Benchmark** (`fsize_benchmark`)
Size of the archive and of a plain file after each of `n_blocks` writes of `block_size` bytes, as CSV.
Type 0 appends, type 1 writes at random positions inside `filesize` bytes. The caches are as small as possible.

**Run:**
```bash
cd build/benchmarks
./fsize_benchmark 0 1000 4096 0 sizes.csv          # appends
./fsize_benchmark 1 1000 4096 1000000 sizes.csv    # random positions
```

### 4. **Random Usage Benchmark** (`random_usage`)
Simulates realistic mixed workload patterns.

**Run:**
```bash
cd build/benchmarks
./random_usage
```

### 5. **Random Modification Benchmark** (`random_modification`)
Sustained random overwrites / inserts / erases of one logical file. Shows whether
throughput and the container size degrade as modifications accumulate.

**Key metrics** (one CSV row per window of operations):
- operations per second and MiB/s
- container size and space actually allocated on disk (they differ with hole punching)
- free bytes, number of free regions, fragmentation percent
- container / data ratio

Sequential and random read speed are reported before and after the modifications.

**Run:**
```bash
cd build/benchmarks
./random_modification --file-mb=256 --ops=40000 --window=10000 --cache-blocks=1024
./random_modification --strategy=first --threshold=30 --overwrite=60 --insert=20 --erase=20
./random_modification --data=/path/to/enwik9 --file-mb=1024 --compressor=zstd
```

All options are listed at the top of `custom/random_modification.cpp`.

### 6. **Free Space Scaling** (`free_space_scaling`)
Cost of the free space manager against the number of free regions, without any
file I/O: time to build the set of regions (paid when an archive is opened), one
allocation and one release, for each placement strategy. Output is CSV.

**Run:**
```bash
cd build/benchmarks
./free_space_scaling            # 1000 ... 256000 regions
./free_space_scaling 4096000
```

### 7. **Parallel Compression** (`parallel_compression`)
Write throughput of one file against `compression_threads`, for each built-in
compressor, with and without the write-ahead log. Text-like data is written in
1 MiB calls; the time includes closing the archive. Best of three runs. Output is CSV.

**Run:**
```bash
cd build/benchmarks
./parallel_compression            # 256 MiB
./parallel_compression 1024 /path/on/target/disk.compio
```

## Quick Start

### Build all benchmarks:
```bash
cd build
cmake ..
make compio_benchmarks fragmentation_benchmark fsize_benchmark random_usage
```

### Run fragmentation benchmark:
```bash
cd build/benchmarks
./fragmentation_benchmark
```

### Analyze results:
```bash
cd benchmarks
./analyze_fragmentation.sh
```

Or specify custom CSV file:
```bash
./analyze_fragmentation.sh /path/to/custom_results.csv
```

## Interpreting Results

### Fragmentation Benchmark Results

**Overhead Percentage:**
- `< 20%`: Excellent - minimal wasted space
- `20-40%`: Good - acceptable fragmentation
- `40-60%`: Poor - significant waste
- `> 60%`: Critical - severe fragmentation

**Free Regions Count:**
- Lower is better (more contiguous free space)
- High count indicates scattered small gaps

**Strategy Selection Guide:**
- **BEST_FIT**: Best for minimizing wasted space (recommended for most cases)
- **FIRST_FIT**: Fast, reasonable overhead
- **WORST_FIT**: Useful when future large allocations expected
- **NEXT_FIT**: Generally worst, but can help in cyclic access patterns

## Output Files

All benchmarks output to `build/benchmarks/`:
- `fragmentation_results.csv` - raw data (720 rows)
- `fragmentation_results_report.txt` - formatted analysis
- Performance benchmark results go to stdout (redirect to save)
