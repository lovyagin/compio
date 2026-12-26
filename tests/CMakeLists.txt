find_package(GTest REQUIRED)

add_executable(compio_gtest
    test_runner.cpp
    src/test_allocator.cpp
    src/test_allocator_comprehensive.cpp
    src/test_allocator_advanced.cpp
    src/test_allocator_edge_cases.cpp
    src/test_allocator_serialization.cpp
    src/test_deferred_free.cpp
    src/test_allocator_strategies.cpp
    src/test_allocator_drift.cpp
    src/test_api_limits.cpp
    src/test_block_codec.cpp
    src/test_compression_goal.cpp
    src/test_object_reads.cpp
    src/test_compression_type.cpp
    src/test_compressor.cpp
    src/test_damaged_archive.cpp
    src/test_data_integrity.cpp
    src/test_deduplication.cpp
    src/test_defragmentation.cpp
    src/test_defragmentation_advanced.cpp
    src/test_library.cpp
    src/test_file_removal.cpp
    src/test_files_table_lifecycle.cpp
    src/test_files_table_v6.cpp
    src/test_files_table_compression.cpp
    src/test_flat_map.cpp
    src/test_shiftable_map.cpp
    src/test_byte_shuffle.cpp
    src/test_btree.cpp
    src/test_btree_advanced.cpp
    src/test_btree_edge_cases.cpp
    src/test_btree_range_add.cpp
    src/test_btree_get_block.cpp
    src/test_insert_erase.cpp
    src/test_free_space_manager.cpp
    src/test_feature_flags.cpp
    src/test_sync.cpp
    src/test_max_files.cpp
    src/test_concurrency.cpp
    src/test_concurrency_advanced.cpp
    src/test_header_validation.cpp
    src/test_golden_archives.cpp
    src/test_hole_punching.cpp
    src/test_max_files_scalability.cpp
    src/test_crash_protection.cpp
    src/test_crash_sigkill.cpp
    src/test_wal_table_delta.cpp
    src/test_flush_files_table.cpp
    src/test_flush_durability.cpp
    src/test_flush_unchanged.cpp
    src/test_batch_durability.cpp
    src/test_wal_recovery.cpp
    src/test_wal_format.cpp
    src/test_auto_checkpoint.cpp
    src/test_block_cache.cpp
    src/test_data_integrity_strict.cpp
    src/test_concurrency_stress.cpp
    src/test_concurrency_maintenance.cpp
    src/test_parallel_compression.cpp
    src/test_transactions.cpp
    src/test_checksums.cpp
    src/test_repair.cpp
    src/test_wal_sync_mode.cpp
    src/test_dynamic_files_table.cpp
    src/test_archive_lock.cpp
    src/test_archive_paths.cpp
    src/test_auto_batching.cpp
    src/test_range_cache.cpp
    src/test_cpp_wrapper.cpp
    src/test_refused_calls.cpp
)

target_link_libraries(compio_gtest PRIVATE compio GTest::GTest GTest::Main)
target_include_directories(compio_gtest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(compio_gtest PRIVATE COMPIO_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden")

# Checks that are run by hand and are not part of the test suite: they report
# how an archive survives a SIGKILL (crash_consistency) and a damaged index
# node (index_corruption).
if (UNIX)
    add_executable(crash_consistency crash/crash_consistency.cpp)
    target_link_libraries(crash_consistency PRIVATE compio)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_definitions(crash_consistency PRIVATE COMPIO_CRASH_HEADER_CUT)
        target_link_options(crash_consistency PRIVATE -Wl,--wrap=fseeko -Wl,--wrap=fsync)
    endif()

    find_package(Python3 3.9 COMPONENTS Interpreter QUIET)
    if (Python3_Interpreter_FOUND)
        add_test(NAME crash_consistency_harness
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/crash/test_crash_consistency.py
                    $<TARGET_FILE:crash_consistency>)
        set_tests_properties(crash_consistency_harness PROPERTIES TIMEOUT 400)

        add_executable(sample_archive tools/sample_archive.cpp)
        target_link_libraries(sample_archive PRIVATE compio)
        add_test(NAME dump_tools
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_dump_tools.py
                    $<TARGET_FILE:sample_archive> ${CMAKE_SOURCE_DIR}/tools)
        add_test(NAME utilities
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_utilities.py
                    $<TARGET_FILE:sample_archive> $<TARGET_FILE:compio_unpack> $<TARGET_FILE:compio_repair>)
    endif()

    add_executable(mixed_kill crash/mixed_kill.cpp)
    target_link_libraries(mixed_kill PRIVATE compio)
    add_test(NAME mixed_kill_short COMMAND mixed_kill 15 1 1 200)
    set_tests_properties(mixed_kill_short PROPERTIES TIMEOUT 120)

    add_executable(dedup_kill crash/dedup_kill.cpp)
    target_link_libraries(dedup_kill PRIVATE compio)
    add_test(NAME dedup_kill_short COMMAND dedup_kill 15 1 200)
    set_tests_properties(dedup_kill_short PROPERTIES TIMEOUT 120)

    add_executable(index_corruption crash/index_corruption.cpp)
    target_link_libraries(index_corruption PRIVATE compio)

    add_executable(compaction_crash crash/compaction_crash.cpp)
    target_link_libraries(compaction_crash PRIVATE compio)
    target_include_directories(compaction_crash PRIVATE ${PROJECT_SOURCE_DIR})
    foreach (wal 0 1)
        add_test(NAME compaction_crash_wal${wal}
            COMMAND compaction_crash 25 ${wal} 2 4096 1 4000)
        set_tests_properties(compaction_crash_wal${wal} PROPERTIES TIMEOUT 120)
    endforeach()
endif()

enable_testing()

add_test(NAME compio_gtest_tests COMMAND compio_gtest)

# The library built again with its system calls replaced by ones that can fail, see stress/.
get_target_property(compio_sources compio SOURCES)
list(TRANSFORM compio_sources PREPEND "${PROJECT_SOURCE_DIR}/")
get_target_property(compio_libraries compio LINK_LIBRARIES)
add_library(compio_faulty STATIC ${compio_sources})
target_include_directories(compio_faulty PUBLIC ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(compio_faulty PRIVATE ${compio_libraries})
if (MSVC)
    target_compile_options(compio_faulty PRIVATE /FI${CMAKE_CURRENT_SOURCE_DIR}/stress/faulty_calls.h)
else()
    target_compile_options(compio_faulty PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/stress/faulty_calls.h)
endif()

add_executable(compio_stress
    stress/main.cpp
    stress/faults.cpp
    stress/operations.cpp
    stress/threads.cpp
    stress/damage.cpp
    stress/failures.cpp
    stress/large.cpp
)
target_link_libraries(compio_stress PRIVATE compio_faulty)
foreach (scenario operations threads damage failures failures_in_threads)
    add_test(NAME stress_${scenario} COMMAND compio_stress ${scenario} --seconds=10 --verbose)
    set_tests_properties(stress_${scenario} PROPERTIES TIMEOUT 120)
endforeach()

# Link-time I/O faults stay confined to this executable and out of the library. The wrapped names are
# those of 64-bit systems: with 32 bits and large files fseeko is fseeko64.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_executable(header_publication_tests src/test_header_publication.cpp)
    target_link_libraries(header_publication_tests PRIVATE compio GTest::GTest GTest::Main)
    target_include_directories(header_publication_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(header_publication_tests PRIVATE
        -Wl,--wrap=fseeko -Wl,--wrap=fwrite -Wl,--wrap=fflush -Wl,--wrap=fsync -Wl,--wrap=ftruncate)
    add_test(NAME header_publication_tests COMMAND header_publication_tests)

    add_executable(read_error_tests src/test_read_errors.cpp)
    target_link_libraries(read_error_tests PRIVATE compio GTest::GTest GTest::Main)
    target_include_directories(read_error_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(read_error_tests PRIVATE -Wl,--wrap=fseeko -Wl,--wrap=fread)
    add_test(NAME read_error_tests COMMAND read_error_tests)

    # Replaces operator new, which the other tests must not share.
    add_executable(out_of_memory_tests src/test_out_of_memory.cpp)
    target_link_libraries(out_of_memory_tests PRIVATE compio GTest::GTest GTest::Main)
    target_include_directories(out_of_memory_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME out_of_memory_tests COMMAND out_of_memory_tests)

    # Builds the disk images a power cut may leave and opens them.
    add_executable(power_loss crash/power_loss.cpp)
    target_link_libraries(power_loss PRIVATE compio)
    target_link_options(power_loss PRIVATE
        -Wl,--wrap=fopen -Wl,--wrap=fclose -Wl,--wrap=fwrite -Wl,--wrap=fflush -Wl,--wrap=fseeko
        -Wl,--wrap=fsync -Wl,--wrap=ftruncate -Wl,--wrap=fallocate)
    add_test(NAME power_loss_mixed COMMAND power_loss --seeds=8 --cuts=100)
    add_test(NAME power_loss_no_journal COMMAND power_loss --seeds=10 --sync=nowal --cuts=100)
    # Every cut of short workloads: some gaps are a single change wide.
    add_test(NAME power_loss_every_cut COMMAND power_loss --seeds=9 --sync=always --ops=4 --cuts=0 --images=5)
    foreach (fault no-data-sync no-journal-sync no-directory-sync late-data)
        add_test(NAME power_loss_notices_${fault} COMMAND power_loss --seeds=4 --sync=always --cuts=60 --fault=${fault})
        set_tests_properties(power_loss_notices_${fault} PROPERTIES PASS_REGULAR_EXPRESSION "failed [1-9]" TIMEOUT 120)
    endforeach()
    set_tests_properties(power_loss_mixed power_loss_no_journal power_loss_every_cut PROPERTIES TIMEOUT 120)
endif()

# Another project must be able to use the library, installed or as a subdirectory.
if (COMPIO_INSTALL)
    set(package_dependencies ${CMAKE_PREFIX_PATH})
    if (VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
        list(APPEND package_dependencies ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET})
    endif()
    list(REMOVE_DUPLICATES package_dependencies)
    foreach (mode installed subdirectory)
        # On Windows the programs would not find the DLLs of the dependencies.
        add_test(NAME package_${mode}
            COMMAND ${CMAKE_COMMAND} -DMODE=${mode} -DBUILD_DIR=${PROJECT_BINARY_DIR} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
                    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/package_${mode} -DCONFIG=$<CONFIG> "-DGENERATOR=${CMAKE_GENERATOR}"
                    "-DDEPENDENCIES=${package_dependencies}" -DRUN=$<NOT:$<BOOL:${WIN32}>>
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/package/check_package.cmake)
        set_tests_properties(package_${mode} PROPERTIES TIMEOUT 300)
    endforeach()
endif()
