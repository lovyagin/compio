find_package(benchmark REQUIRED)

add_executable(compio_benchmarks
    src/benchmark_util.cpp
    src/benchmarks_main.cpp
    src/consecutive_read.cpp
    src/consecutive_write.cpp
    src/random_read.cpp
    src/random_write.cpp
    src/optimal_usage.cpp
    src/allocator_benchmark.cpp
    src/defragmentation_benchmark.cpp
    src/lookup_benchmark.cpp
    src/checksum_benchmark.cpp
    src/concurrent_read.cpp
    src/wal_sync_benchmark.cpp
    src/scatter.cpp
)
target_link_libraries(compio_benchmarks PRIVATE compio benchmark::benchmark)
target_include_directories(compio_benchmarks PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(fsize_benchmark custom/fsize_benchmark.cpp)
target_link_libraries(fsize_benchmark PRIVATE compio)
target_include_directories(fsize_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(blocks_benchmark custom/blocks_benchmark.cpp)
target_link_libraries(blocks_benchmark PRIVATE compio)
target_include_directories(blocks_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(random_usage custom/random_usage.cpp)
target_link_libraries(random_usage PRIVATE compio)
target_include_directories(random_usage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(random_modification custom/random_modification.cpp)
target_link_libraries(random_modification PRIVATE compio)

add_executable(free_space_scaling custom/free_space_scaling.cpp)
target_link_libraries(free_space_scaling PRIVATE compio)

add_executable(fragmentation_benchmark custom/fragmentation_benchmark.cpp)
target_link_libraries(fragmentation_benchmark PRIVATE compio)
target_include_directories(fragmentation_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(compression_drift_benchmark custom/compression_drift_benchmark.cpp)
target_link_libraries(compression_drift_benchmark PRIVATE compio)
target_include_directories(compression_drift_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(index_benchmark_custom src/index_benchmark_custom.cpp)
target_link_libraries(index_benchmark_custom PRIVATE compio)

add_executable(io_overhead custom/io_overhead.cpp)
target_link_libraries(io_overhead PRIVATE compio)


add_executable(cantor_set custom/cantor_set.cpp)
target_link_libraries(cantor_set PRIVATE compio
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)

add_executable(parallel_compression custom/parallel_compression.cpp)
target_link_libraries(parallel_compression PRIVATE compio)

# Comparison with other random-access libraries. Seekable Zstd and zran are not part of the
# repository: evaluation/fetch_baselines.sh downloads them, and each is built in when present.
# POSIX only.
if (NOT WIN32)
add_executable(compare_libs custom/compare_libs.cpp)
target_link_libraries(compare_libs PRIVATE compio)
set(BASELINES ${CMAKE_CURRENT_SOURCE_DIR}/baselines)
if (EXISTS ${BASELINES}/zran.c)
    target_sources(compare_libs PRIVATE ${BASELINES}/zran.c)
    set_source_files_properties(${BASELINES}/zran.c PROPERTIES COMPILE_DEFINITIONS _POSIX_C_SOURCE=200809L)
    target_compile_definitions(compare_libs PRIVATE HAVE_ZRAN)
    target_include_directories(compare_libs PRIVATE ${BASELINES})
endif()
if (EXISTS ${BASELINES}/zstdseek_compress.c)
    find_library(XXHASH_LIBRARY xxhash)
    find_path(XXHASH_INCLUDE_DIR xxhash.h)
    if (XXHASH_LIBRARY AND XXHASH_INCLUDE_DIR)
        target_sources(compare_libs PRIVATE ${BASELINES}/zstdseek_compress.c ${BASELINES}/zstdseek_decompress.c)
        target_compile_definitions(compare_libs PRIVATE HAVE_ZSTD_SEEKABLE)
        target_include_directories(compare_libs PRIVATE ${BASELINES} ${XXHASH_INCLUDE_DIR})
        target_link_libraries(compare_libs PRIVATE ${XXHASH_LIBRARY})
    else()
        message(STATUS "xxhash not found: compare_libs is built without Seekable Zstd")
    endif()
endif()
endif()

if (COMPIO_BUILD_TESTS)
    # That they still run and find what they measure, not how fast.
    add_test(NAME benchmark_random_modification
        COMMAND random_modification --file-mb=2 --ops=200 --window=100 --insert=20 --erase=20 --dir=.)
    add_test(NAME benchmark_fsize COMMAND fsize_benchmark 1 50 4096 100000 fsize.csv)
endif()
