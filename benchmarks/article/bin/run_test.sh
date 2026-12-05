#!/bin/bash
# Uncomment the required test. Run from benchmarks/article/bin.

#export COMPIO_BENCH_SEED=1                # random seed (default=1)
# Default size for the selected tests below (4MiB). Override to increase volume:
#   COMPIO_BENCH_SIZE=$((16*1024*1024)) ./run_test.sh
export COMPIO_BENCH_SIZE=${COMPIO_BENCH_SIZE:-$((4*1024*1024))}
#export COMPIO_BENCH_MEASUREMENTS=3        # archives per test (default=1 compare, 5 performance/stability)
#export COMPIO_BENCH_INS_DEL_PERCENT=10    # insert/delete percent (default: 10; compare and test_stdio_performance only; 0 stops after the first operation)


# Set to non-empty to save to ../results/<testname>.{csv,err}, empty - all to stdout

unset SAVE_TO_FILE
SAVE_TO_FILE=yes


## function to run test, do not edit
TESTDIR=$(cd "$(dirname "$0")" && pwd)
BASEDIR=$(dirname "$TESTDIR")
RESDIR=$BASEDIR/results
[[ $SAVE_TO_FILE ]] && mkdir -p "$RESDIR"
function run () {
    if [[ $SAVE_TO_FILE ]]; then
        "$TESTDIR/$1" >"$RESDIR/$1.csv" 2>"$RESDIR/$1.err"
    else
        "$TESTDIR/$1"
    fi
}


### Compare - short correctness tests, then RAW data comparison (compio vs stdio)

#run test_block_compare                  # Block I/O versus stdio.
#run test_alloc_compare                  # Allocation strategies versus stdio.
#run test_cache_compare                  # Cache hit/local workloads versus stdio.
#run test_compressors_compare            # Compressors versus stdio.
#run test_threads_compare                # Compression threads versus stdio.
#run test_wal_compare                    # WAL modes versus stdio.


### Performance - speed, ratio and other benchmarks

## Block layout
#run test_block_performance               # Block I/O performance.
#run test_block_bounds_performance        # Block minimum/maximum bounds matrix performance.

## Other libraries (comparison)
#run test_stdio_performance               # stdio versus compio dummy compressor.
#run test_zran_performance                # zran random-access performance.
#run test_zstd_performance                # seekable zstd random-access performance.

## Compressors and levels comparison
#run test_compressor_levels_performance   # Compressor and compression level matrix performance.
#run test_compressors_performance         # Compressor matrix performance.

## Config ablation
#run test_alloc_performance               # Allocation strategy performance.
#run test_cache_performance               # Cache hit/local performance.
#run test_threads_performance             # Compression thread matrix performance.
#run test_wal_performance                 # WAL mode and auto-batch matrix performance.

## Stability
#run test_alloc_stability                 # Allocation strategy degradation over repeated random steps.
#run test_block_bounds_stability          # Block bounds degradation over repeated random steps.
#run test_fragmentation_stability         # Auto-compaction threshold degradation over repeated random steps.
#run test_wal_stability                   # WAL mode degradation over repeated random steps on sparse files.
