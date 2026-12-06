cmake_minimum_required(VERSION 3.20)
project(ChronoStore VERSION 0.1.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(CHRONO_BUILD_TESTS "Build ChronoStore unit and integration tests" ON)
option(CHRONO_BUILD_CLI "Build ChronoStore CLI tool" ON)
option(CHRONO_BUILD_BENCHMARKS "Build ChronoStore benchmark suite" ON)

# ── Core Library ──────────────────────────────────────────────────────────────
add_library(chronostore STATIC
    src/mmap_file.cpp
    src/wal.cpp
    src/segment.cpp
    src/engine.cpp
    src/chrono_c.cpp
)
add_library(ChronoStore::chronostore ALIAS chronostore)

target_include_directories(chronostore
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(MSVC)
    target_compile_options(chronostore PRIVATE /utf-8 /W4 /permissive-)
    target_compile_definitions(chronostore PUBLIC _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(chronostore PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ── CLI Tool ──────────────────────────────────────────────────────────────────
if(CHRONO_BUILD_CLI)
    add_executable(chrono_cli tools/chrono_cli.cpp)
    target_link_libraries(chrono_cli PRIVATE chronostore)
    if(MSVC)
        target_compile_options(chrono_cli PRIVATE /utf-8 /W4)
    else()
        target_compile_options(chrono_cli PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

# ── Benchmarks ────────────────────────────────────────────────────────────────
if(CHRONO_BUILD_BENCHMARKS)
    add_executable(chrono_bench benchmarks/chrono_bench.cpp)
    target_link_libraries(chrono_bench PRIVATE chronostore)
    if(MSVC)
        target_compile_options(chrono_bench PRIVATE /utf-8 /W4)
    else()
        target_compile_options(chrono_bench PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

# ── Tests (GoogleTest via FetchContent + Pure C11 ABI Test) ───────────────────
if(CHRONO_BUILD_TESTS)
    enable_testing()
    include(FetchContent)

    if(WIN32)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    endif()

    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(googletest)

    add_executable(chronostore_tests
        tests/test_crc32.cpp
        tests/test_bitstream.cpp
        tests/test_gorilla.cpp
        tests/test_wal.cpp
        tests/test_segment.cpp
        tests/test_engine.cpp
        tests/test_edge_cases.cpp
    )
    target_link_libraries(chronostore_tests PRIVATE chronostore GTest::gtest_main)
    if(MSVC)
        target_compile_options(chronostore_tests PRIVATE /utf-8 /W4)
    else()
        target_compile_options(chronostore_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    include(GoogleTest)
    gtest_discover_tests(chronostore_tests)

    # Pure C11 compilation & runtime test of chrono_c.h
    add_executable(chronostore_c_api_test tests/test_c_api.c)
    target_link_libraries(chronostore_c_api_test PRIVATE chronostore)
    set_target_properties(chronostore_c_api_test PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    if(MSVC)
        target_compile_options(chronostore_c_api_test PRIVATE /utf-8 /W4)
    else()
        target_compile_options(chronostore_c_api_test PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME C11AbiTest COMMAND chronostore_c_api_test)
endif()
