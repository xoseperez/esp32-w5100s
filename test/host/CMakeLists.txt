# SPDX-FileCopyrightText: 2026 Xose Pérez
# SPDX-License-Identifier: Apache-2.0
#
# Unit tests of the driver's hardware-independent code, built for the development machine with the
# Unity copy inside ESP-IDF:
#   cmake -S test/host -B build/host && cmake --build build/host && ctest --test-dir build/host
cmake_minimum_required(VERSION 3.16)
project(w5100s_host_tests C)

if(NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "IDF_PATH must point to an ESP-IDF tree (for Unity)")
endif()
set(IDF_PATH $ENV{IDF_PATH})
set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

set(CMAKE_C_STANDARD 11)
add_compile_options(-Wall -Wextra -Werror -g)

include(CheckCSourceCompiles)
set(CMAKE_REQUIRED_FLAGS -fsanitize=address,undefined)
set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=address,undefined)
check_c_source_compiles("int main(void) { return 0; }" HOST_HAS_SANITIZERS)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
if(HOST_HAS_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(unity STATIC ${IDF_PATH}/components/unity/unity/src/unity.c)
target_include_directories(unity PUBLIC ${IDF_PATH}/components/unity/unity/src)
target_compile_options(unity PRIVATE -w)

enable_testing()
add_executable(test_w5100s_ring test_w5100s_ring.c ${SRC}/w5100s_ring.c)
target_include_directories(test_w5100s_ring PRIVATE ${SRC})
target_link_libraries(test_w5100s_ring PRIVATE unity)
add_test(NAME test_w5100s_ring COMMAND test_w5100s_ring)
