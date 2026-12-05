cmake_minimum_required(VERSION 3.15)

project(article_bench LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(COMPOIO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(BIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bin")
set(OUT_DIR "${BIN_DIR}/out")
set(DEPS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.deps")
file(MAKE_DIRECTORY "${BIN_DIR}")
file(MAKE_DIRECTORY "${OUT_DIR}")
set(ZSTD_ROOT "${DEPS_ROOT}/zstd")
set(ZLIB_ROOT "${DEPS_ROOT}/zlib")
set(ZRAN_ROOT "${DEPS_ROOT}/zran")

foreach(path "${ZSTD_ROOT}/build/cmake/CMakeLists.txt" "${ZLIB_ROOT}/CMakeLists.txt" "${ZRAN_ROOT}/zran.c")
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Missing ${path}. Run ./fetch_deps.sh from benchmarks/article.")
    endif()
endforeach()

add_compile_definitions(COMPIO_WARNING_PRINT=1)

set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${ZLIB_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/zlib" EXCLUDE_FROM_ALL)

set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
add_subdirectory("${ZSTD_ROOT}/build/cmake" "${CMAKE_CURRENT_BINARY_DIR}/zstd" EXCLUDE_FROM_ALL)

find_package(lz4 CONFIG REQUIRED)
find_package(unofficial-brotli CONFIG QUIET)
if(NOT unofficial-brotli_FOUND)
    find_package(brotli CONFIG REQUIRED)
endif()

add_library(compio STATIC
    "${COMPOIO_ROOT}/src/allocator.cpp"
    "${COMPOIO_ROOT}/src/btree.cpp"
    "${COMPOIO_ROOT}/src/compio.cpp"
    "${COMPOIO_ROOT}/src/compressor.cpp"
    "${COMPOIO_ROOT}/src/file.cpp"
    "${COMPOIO_ROOT}/src/flat_map.cpp"
    "${COMPOIO_ROOT}/src/infile_object.cpp"
    "${COMPOIO_ROOT}/src/sha256.cpp"
    "${COMPOIO_ROOT}/src/storage_block_reader.cpp"
    "${COMPOIO_ROOT}/src/utils.cpp"
    "${COMPOIO_ROOT}/src/wal.cpp"
)
target_include_directories(compio
    PUBLIC
        "${COMPOIO_ROOT}"
        "${COMPOIO_ROOT}/include"
    PRIVATE
        "${COMPOIO_ROOT}/src"
)
target_link_libraries(compio
    PUBLIC
        zlibstatic
        libzstd_static
        lz4::lz4
)
if(unofficial-brotli_FOUND)
    target_link_libraries(compio PUBLIC
        unofficial::brotli::brotlienc
        unofficial::brotli::brotlidec
        unofficial::brotli::brotlicommon
    )
else()
    target_link_libraries(compio PUBLIC
        brotli::brotlienc
        brotli::brotlidec
        brotli::brotlicommon
    )
endif()
if(NOT MSVC)
    target_compile_options(compio PRIVATE -include climits)
endif()

add_library(article_zran STATIC "${ZRAN_ROOT}/zran.c")
target_include_directories(article_zran PUBLIC "${ZRAN_ROOT}")
target_link_libraries(article_zran PUBLIC zlibstatic)
target_compile_definitions(article_zran PRIVATE _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)

add_library(article_seekable_zstd STATIC
    "${ZSTD_ROOT}/contrib/seekable_format/zstdseek_compress.c"
    "${ZSTD_ROOT}/contrib/seekable_format/zstdseek_decompress.c"
)
target_include_directories(article_seekable_zstd
    PUBLIC
        "${ZSTD_ROOT}/contrib/seekable_format"
    PRIVATE
        "${ZSTD_ROOT}/lib"
        "${ZSTD_ROOT}/lib/common"
)
target_link_libraries(article_seekable_zstd PUBLIC libzstd_static)

add_library(article_bench STATIC
    "${SRC_DIR}/common_config.c"
    "${SRC_DIR}/bench/bench.cpp"
    "${SRC_DIR}/data/bench_data.cpp"
    "${SRC_DIR}/data/bench_random.cpp"
    "${SRC_DIR}/bench/bench_run.cpp"
    "${SRC_DIR}/bench/bench_stats.cpp"
    "${SRC_DIR}/engine/engine_compio.cpp"
    "${SRC_DIR}/engine/engine_stdio.cpp"
    "${SRC_DIR}/engine/engine_zran.cpp"
    "${SRC_DIR}/engine/engine_seekable_zstd.cpp"
)
target_link_libraries(article_bench
    PUBLIC
        compio
        article_zran
        article_seekable_zstd
)
target_include_directories(article_bench
    PUBLIC
        "${SRC_DIR}"
        "${SRC_DIR}/bench"
        "${SRC_DIR}/data"
        "${SRC_DIR}/engine"
        "${SRC_DIR}/api"
        "${COMPOIO_ROOT}"
    PRIVATE
        "${COMPOIO_ROOT}/include"
)
target_compile_definitions(article_bench PRIVATE _FILE_OFFSET_BITS=64)

file(GLOB ARTICLE_TEST_SOURCES CONFIGURE_DEPENDS "${SRC_DIR}/test*.c")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(ARTICLE_TEST_SUFFIX "_debug")
else()
    set(ARTICLE_TEST_SUFFIX "")
endif()

enable_testing()
set(ARTICLE_TEST_TARGETS)
foreach(source IN LISTS ARTICLE_TEST_SOURCES)
    get_filename_component(name "${source}" NAME_WE)
    add_executable(${name}
        "${source}"
        "${SRC_DIR}/api/bench_example_api.c"
    )
    target_link_libraries(${name} PRIVATE article_bench)
    set_target_properties(${name} PROPERTIES
        LINKER_LANGUAGE CXX
        OUTPUT_NAME "${name}${ARTICLE_TEST_SUFFIX}"
        RUNTIME_OUTPUT_DIRECTORY "${BIN_DIR}"
    )
    if(NOT MSVC AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        target_link_options(${name} PRIVATE -static)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${BIN_DIR}")
    list(APPEND ARTICLE_TEST_TARGETS ${name})
endforeach()

set(ARTICLE_TARGETS compio article_zran article_seekable_zstd article_bench ${ARTICLE_TEST_TARGETS})
if(NOT MSVC)
    foreach(target IN LISTS ARTICLE_TARGETS)
        target_compile_options(${target} PRIVATE
            $<$<CONFIG:Release>:-O2>
            $<$<CONFIG:Debug>:-O0>
            $<$<CONFIG:Debug>:-g>
        )
    endforeach()
endif()
