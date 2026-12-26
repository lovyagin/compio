# A project that uses compio, installed or as a subdirectory. Built by check_package.cmake.
cmake_minimum_required(VERSION 3.15)
project(compio_user LANGUAGES C CXX)

if (COMPIO_SOURCE_DIR)
    add_subdirectory(${COMPIO_SOURCE_DIR} compio)
else()
    find_package(compio 1.0 CONFIG REQUIRED)
endif()

add_executable(user_c user.c)
target_link_libraries(user_c PRIVATE compio::compio)

add_executable(user_cpp user.cpp)
target_link_libraries(user_cpp PRIVATE compio::compio)

enable_testing()
add_test(NAME user_c COMMAND user_c)
add_test(NAME user_cpp COMMAND user_cpp)
