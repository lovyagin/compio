cmake_minimum_required(VERSION 3.15)

# Dependencies come from the bundled vcpkg (the vcpkg submodule and vcpkg.json)
# unless another toolchain is given. A toolchain only takes effect when it is
# set before project().
if (NOT DEFINED CMAKE_TOOLCHAIN_FILE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake")
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "CMake toolchain file")
endif()

project(compio VERSION 1.0.0 LANGUAGES C CXX)

# Inside another project only the library is built unless asked otherwise.
if (CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(COMPIO_TOP_LEVEL ON)
else()
    set(COMPIO_TOP_LEVEL OFF)
endif()

option(COMPIO_BUILD_TESTS      "compio: build the tests"                          ${COMPIO_TOP_LEVEL})
option(COMPIO_BUILD_BENCHMARKS "compio: build the benchmarks"                     ${COMPIO_TOP_LEVEL})
option(COMPIO_BUILD_EXAMPLES   "compio: build the examples"                       ${COMPIO_TOP_LEVEL})
option(COMPIO_BUILD_TOOLS      "compio: build compio_unpack and compio_repair"    ${COMPIO_TOP_LEVEL})
option(COMPIO_INSTALL          "compio: add the library to the install target"    ${COMPIO_TOP_LEVEL})

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# --- Preconfiguration

# build Release by default
if (COMPIO_TOP_LEVEL AND NOT MSVC AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

IF (MSVC)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS)
endif()


option(COMPIO_DEBUG_PRINT "compio: enable DEBUG prints" OFF)
option(COMPIO_WARNING_PRINT "compio: enable WARNING prints" ON)
option(COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER "compio: enable filesystem operations counting for benchmarking" OFF)
option(COMPIO_BENCHMARK_BLOCKS_COUNTER "compio: enable blocks counting for benchmarking" OFF)
option(COMPIO_BENCHMARK_COMPRESSION_BYTES "compio: enable compression bytes counting" OFF)
option(COMPIO_DISABLE_INSERT_ERASE "compio: disable insert/erase operations" OFF)

if (CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    if (NOT DEFINED COMPIO_DEBUG_PRINT)
        set(COMPIO_DEBUG_PRINT ON)
    endif()
    if (NOT DEFINED COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER)
        set(COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER ON)
    endif()
endif()

if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

if (COMPIO_WARNING_PRINT)
    message("Building with COMPIO_WARNING_PRINT")
    add_compile_definitions(COMPIO_WARNING_PRINT)
endif()

if (COMPIO_DEBUG_PRINT)
    message("Building with COMPIO_DEBUG_PRINT")
    add_compile_definitions(COMPIO_DEBUG_PRINT)
endif()

if (COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER)
    message("Building with COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER")
    add_compile_definitions(COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER)
endif()

if (COMPIO_BENCHMARK_BLOCKS_COUNTER)
    message("Building with COMPIO_BENCHMARK_BLOCKS_COUNTER")
    add_compile_definitions(COMPIO_BENCHMARK_BLOCKS_COUNTER)
endif()

if (COMPIO_BENCHMARK_COMPRESSION_BYTES)
    message("Building with COMPIO_BENCHMARK_COMPRESSION_BYTES")
    add_compile_definitions(COMPIO_BENCHMARK_COMPRESSION_BYTES)
endif()

if (COMPIO_DISABLE_INSERT_ERASE)
    message("Building with COMPIO_DISABLE_INSERT_ERASE")
    add_compile_definitions(COMPIO_DISABLE_INSERT_ERASE)
endif()


option(COMPIO_SANITIZE_ADDRESS   "compio: enable address sanitizer"   OFF)
option(COMPIO_SANITIZE_UNDEFINED "compio: enable undefined sanitizer" OFF)
option(COMPIO_SANITIZE_THREAD    "compio: enable thread sanitizer"    OFF)

if (NOT MSVC)
    if (COMPIO_SANITIZE_ADDRESS)
        message(STATUS "Using -fsanitize=address")

        add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
        link_libraries     (-fsanitize=address)
    endif()

    if (COMPIO_SANITIZE_UNDEFINED)
        message(STATUS "Using -fsanitize=undefined")

        add_compile_options(-fsanitize=undefined)
        link_libraries     (-fsanitize=undefined)
    endif()

    if (COMPIO_SANITIZE_THREAD)
        message(STATUS "Using -fsanitize=thread")

        add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
        link_libraries     (-fsanitize=thread)
    endif()
endif()

# --- Library target

add_library(compio STATIC
    src/allocator.cpp
    src/block_sharing.cpp
    src/btree.cpp
    src/byte_shuffle.cpp
    src/codec_chooser.cpp
    src/compio.cpp
    src/compressor.cpp
    src/file.cpp
    src/flat_map.cpp
    src/infile_object.cpp
    src/repair.cpp
    src/sha256.cpp
    src/storage_block_reader.cpp
    src/utils.cpp
    src/wal.cpp
)

add_library(compio::compio ALIAS compio)

set_target_properties(compio PROPERTIES PUBLIC_HEADER "compio.h;compio.hpp")

include(GNUInstallDirs)
# The headers in include/ are internal: the tests see them, an installed library does not have them.
target_include_directories(compio PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(compio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_definitions(compio PRIVATE
    $<$<BOOL:${COMPIO_DEBUG_PRINT}>:COMPIO_DEBUG_PRINT=1>
    $<$<BOOL:${COMPIO_WARNING_PRINT}>:COMPIO_WARNING_PRINT=1>
    $<$<BOOL:${COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER}>:COMPIO_BENCHMARK_FILE_OPERATIONS_COUNTER=1>
    $<$<BOOL:${COMPIO_BENCHMARK_BLOCKS_COUNTER}>:COMPIO_BENCHMARK_BLOCKS_COUNTER=1>
    $<$<BOOL:${COMPIO_BENCHMARK_COMPRESSION_BYTES}>:COMPIO_BENCHMARK_COMPRESSION_BYTES=1>
    $<$<BOOL:${COMPIO_DISABLE_INSERT_ERASE}>:COMPIO_DISABLE_INSERT_ERASE=1>
)

# --- Dependencies

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(compio PRIVATE Threads::Threads)

find_package(ZLIB REQUIRED)
target_link_libraries(compio PRIVATE ZLIB::ZLIB)

find_package(lz4 CONFIG REQUIRED)
target_link_libraries(compio PRIVATE lz4::lz4)

find_package(zstd CONFIG REQUIRED)
target_link_libraries(compio PRIVATE $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)

find_package(unofficial-brotli CONFIG QUIET)
set(COMPIO_BROTLI_PACKAGE brotli)
if(unofficial-brotli_FOUND)
    set(COMPIO_BROTLI_PACKAGE unofficial-brotli)
    target_link_libraries(compio PRIVATE 
        unofficial::brotli::brotlienc 
        unofficial::brotli::brotlidec 
        unofficial::brotli::brotlicommon
    )
else()
    find_package(brotli CONFIG REQUIRED)
    target_link_libraries(compio PRIVATE 
        brotli::brotlienc 
        brotli::brotlidec 
        brotli::brotlicommon
    )
endif()

# --- Subdirectories

if (COMPIO_BUILD_TOOLS)
    add_subdirectory(util)
endif()
if (COMPIO_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if (COMPIO_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
if (COMPIO_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# --- Installation

if (COMPIO_INSTALL)
    include(CMakePackageConfigHelpers)
    set(COMPIO_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/compio)

    install(TARGETS compio EXPORT compio-targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if (COMPIO_BUILD_TOOLS)
        install(TARGETS compio_unpack compio_repair RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    install(EXPORT compio-targets NAMESPACE compio:: DESTINATION ${COMPIO_CMAKE_DIR})

    configure_package_config_file(cmake/compio-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/compio-config.cmake INSTALL_DESTINATION ${COMPIO_CMAKE_DIR})
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/compio-config-version.cmake
        COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/compio-config.cmake ${CMAKE_CURRENT_BINARY_DIR}/compio-config-version.cmake
        DESTINATION ${COMPIO_CMAKE_DIR})
endif()
