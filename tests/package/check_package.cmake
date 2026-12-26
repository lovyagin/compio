# cmake -DBUILD_DIR= -DSOURCE_DIR= -DWORK_DIR= -DCONFIG= -DGENERATOR= -DDEPENDENCIES= -DMODE=installed|subdirectory [-DRUN=ON] -P
# Builds tests/package against an installation of BUILD_DIR or with SOURCE_DIR as a subdirectory.

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE result)
    if (NOT result EQUAL 0)
        message(FATAL_ERROR "failed: ${ARGN}")
    endif()
endfunction()

file(REMOVE_RECURSE ${WORK_DIR})
set(prefix ${DEPENDENCIES})
if (MODE STREQUAL "installed")
    run(${CMAKE_COMMAND} --install ${BUILD_DIR} --config ${CONFIG} --prefix ${WORK_DIR}/prefix)
    list(APPEND prefix ${WORK_DIR}/prefix)
else()
    set(source -DCOMPIO_SOURCE_DIR=${SOURCE_DIR})
endif()

# A list does not survive the way through a command line.
file(WRITE ${WORK_DIR}/prefix.cmake "set(CMAKE_PREFIX_PATH \"${prefix}\" CACHE STRING \"\")\n")
run(${CMAKE_COMMAND} -S ${SOURCE_DIR}/tests/package -B ${WORK_DIR}/build -G ${GENERATOR} -C ${WORK_DIR}/prefix.cmake
    -DCMAKE_BUILD_TYPE=${CONFIG} ${source})
run(${CMAKE_COMMAND} --build ${WORK_DIR}/build --config ${CONFIG} --parallel 4)
if (RUN)
    run(${CMAKE_COMMAND} -E chdir ${WORK_DIR}/build ${CMAKE_CTEST_COMMAND} -C ${CONFIG} --output-on-failure)
endif()
