# File: CMakeLists.txt
# Author: modelTR (mxtian_ran@163.com)
# Brief Serval implemention of concurrent quene (descriptions need to be enriched)
# Version 0.3
# Date 2026-11-24
# Copyright MIT License (c) 2026

cmake_minimum_required(VERSION 4.0.0)

cmake_policy(SET CMP0141 NEW)

set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT
    "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")

project(CoucurrentCpp LANGUAGES CXX)

option(USE_CACHE "Enable sccache or ccache" ON)
option(USE_SYSTEM_DEPS
    "Prefer system benchmark/googletest/absl packages on non-MSVC toolchains" ON)

if(USE_CACHE)
    find_program(SCCACHE_EXECUTABLE NAMES sccache)
    if(SCCACHE_EXECUTABLE)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${SCCACHE_EXECUTABLE}")
        set(CMAKE_C_COMPILER_LAUNCHER "${SCCACHE_EXECUTABLE}")
        message(STATUS "sccache launcher: ${SCCACHE_EXECUTABLE}")
    else()
        find_program(CCACHE_PROGRAM ccache)
        if(CCACHE_PROGRAM AND NOT MSVC)
            set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            message(STATUS "Using ccache: ${CCACHE_PROGRAM}")
        else()
            message(WARNING "Can't find sccache or ccache")
        endif()
    endif()
endif()



set(CMAKE_CXX_STANDARD 20)

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
    if(WIN32)
        #static flag is not valid on Linux or macOS.
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -static")
    endif()
    if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_link_options(-fuse-ld=lld)
    endif()
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Every configure preset owns build/<preset slug>, so several configurations can
# be built at the same time.  Keep one stable database at
# build/compile_commands.json for clangd (.clangd: CompilationDatabase: build/)
# so the editor follows the configuration that was built most recently without
# hard-coding a preset name.  Only a direct child of build/ updates the entry
# point; the PGO bootstrap sub-build must not overwrite it.
get_filename_component(_coucurrent_build_parent "${CMAKE_BINARY_DIR}" DIRECTORY)
if(CMAKE_EXPORT_COMPILE_COMMANDS
   AND _coucurrent_build_parent STREQUAL "${CMAKE_SOURCE_DIR}/build"
   AND NOT CMAKE_GENERATOR MATCHES "Visual Studio")
    add_custom_target(compile_commands_entrypoint ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/build/compile_commands.json"
        COMMENT "Updating build/compile_commands.json (clangd entry point)"
        VERBATIM)
endif()

# PGO is supported for Clang, MSVC and GCC.  GCC uses its .gcda profile
# mechanism and does not need lld; keep LTO disabled for GCC by default.
if(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"
   OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    option(PGO "Enable PGO for the benchmark build" OFF)
    if(NOT PGO)
        set(PGO OFF CACHE BOOL "Disable PGO" FORCE)
        set(PGO_MODE OFF CACHE STRING "Disable PGO mode" FORCE)
    endif()
    if(PGO OR PGO_MODE STREQUAL "GENERATE")
        if(NOT DEFINED PGO_LTO)
            if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
                set(PGO_LTO OFF)
            elseif(MSVC OR WIN32)
                set(PGO_LTO FULL)
            else()
                find_program(PGO_LLD_EXECUTABLE NAMES ld.lld lld)
                if(PGO_LLD_EXECUTABLE)
                    set(PGO_LTO FULL)
                else()
                    set(PGO_LTO OFF)
                    message(STATUS
                        "PGO/LTO: lld not found; default LTO disabled on this "
                        "platform (pass -DPGO_LTO=FULL to force it)")
                endif()
            endif()
        endif()
        set(PGO_SCOPE GLOBAL)
        # Set -DPGO_TRAINING_FILTER=.* to train on every benchmark.
        set(PGO_TRAINING_FILTER ".*" CACHE STRING
            "Google Benchmark filter for the PGO training workload")
        # Forward the filter to the AUTO bootstrap sub-build; PGO_ variables are
        # otherwise excluded from automatic cache forwarding.
        set(PGO_FORWARD_VARS PGO_TRAINING_FILTER)
        include(cmake/pgo.cmake)
    endif()
else()
    message(STATUS
        "PGO is enabled only for Clang, GCC and MSVC; "
        "skipping for ${CMAKE_CXX_COMPILER_ID}")
endif()
# ---------------------------------------------------------------------------

include(FetchContent)
include(cmake/CPM.cmake)
include(cmake/runtime-dlls.cmake)

file(GLOB SRC_FILES src/*.cpp)

# On MSYS2, keep system dependency lookup inside the compiler's own prefix.
# A mingw64 compiler linked against ucrt64 shared libraries produces binaries
# whose runtime DLLs are not on the compiler's PATH (0xc0000135), and mixes
# msvcrt/ucrt runtimes.  When no package exists in that prefix, CPM is used and
# the dependencies are built statically with the same compiler.
set(_coucurrent_system_package_args)
if(CMAKE_CXX_COMPILER)
    set(_coucurrent_compiler "${CMAKE_CXX_COMPILER}")
    if(NOT EXISTS "${_coucurrent_compiler}")
        find_program(_coucurrent_compiler NAMES "${CMAKE_CXX_COMPILER}" NO_CACHE)
    endif()
    if(_coucurrent_compiler)
        get_filename_component(_coucurrent_cxx_bin "${_coucurrent_compiler}" DIRECTORY)
        get_filename_component(_coucurrent_cxx_prefix "${_coucurrent_cxx_bin}" DIRECTORY)
        file(TO_CMAKE_PATH "${_coucurrent_cxx_prefix}" _coucurrent_cxx_prefix)
        if(_coucurrent_cxx_prefix MATCHES
           "msys64/(ucrt64|mingw64|clang64|clang32|mingw32|clangarm64)$")
            set(_coucurrent_system_package_args
                PATHS "${_coucurrent_cxx_prefix}" NO_DEFAULT_PATH)
        endif()
    endif()
endif()

# --- google::benchmark ----------------------------------------------------
if(NOT MSVC AND USE_SYSTEM_DEPS)
    find_package(benchmark CONFIG QUIET ${_coucurrent_system_package_args})
endif()

if(MSVC OR NOT TARGET benchmark::benchmark)
    CPMAddPackage(
        NAME benchmark
        GIT_REPOSITORY https://v4.gh-proxy.org/https://github.com/google/benchmark.git
        GIT_TAG v1.10.0
        GIT_SHALLOW
        SYSTEM
        OPTIONS
        "BENCHMARK_ENABLE_TESTING OFF"
        "BENCHMARK_ENABLE_INSTALL OFF"
        "BENCHMARK_ENABLE_WERROR OFF"
    )
endif()

# --- googletest ------------------------------------------------------------
if(NOT MSVC AND USE_SYSTEM_DEPS)
    find_package(GTest CONFIG QUIET ${_coucurrent_system_package_args})
    if(NOT TARGET GTest::gtest_main)
        find_package(gtest CONFIG QUIET ${_coucurrent_system_package_args})
    endif()
endif()

if(MSVC OR NOT TARGET GTest::gtest_main)
    CPMAddPackage(
        NAME googletest
        GIT_REPOSITORY https://v4.gh-proxy.org/https://github.com/google/googletest.git
        GIT_TAG v1.18.0
        GIT_SHALLOW
        SYSTEM
        OPTIONS
        "INSTALL_GTEST OFF"
        "gtest_build_tests OFF"
        "gmock_build_tests OFF"
    )
endif()



# --- absl ------------------------------------------------------------------
if(NOT MSVC AND USE_SYSTEM_DEPS)
    find_package(absl CONFIG QUIET ${_coucurrent_system_package_args})
endif()

if(MSVC OR NOT TARGET absl::synchronization)
    CPMAddPackage(
        NAME absl
        GIT_REPOSITORY https://v4.gh-proxy.org/https://github.com/abseil/abseil-cpp.git
        GIT_TAG 20260817.0
        GIT_SHALLOW
        OPTIONS
        "ABSL_BUILD_TESTING OFF"
        "ABSL_ENABLE_INSTALL OFF"
    )
    # Windows hasn't O_NONBLOCK
    if(TARGET absl_time_zone)
        target_compile_definitions(absl_time_zone PRIVATE O_NONBLOCK=0)
    endif()
endif()

# ---------------------------------------------------------------------------

add_executable(CoucurrentCpp
  main.cpp
  ${SRC_FILES}
)

target_include_directories(CoucurrentCpp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(CoucurrentCpp PRIVATE
    absl::synchronization
)

if(NOT MSVC)
    target_link_libraries(CoucurrentCpp PRIVATE atomic)
endif()


if(MSVC OR WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(MSVC)
    target_compile_options(CoucurrentCpp PRIVATE /W4 /Zc:preprocessor)
else()
    target_compile_options(CoucurrentCpp PRIVATE
        -Wall -Wextra)
endif()


# Benchmark

find_package(Threads REQUIRED)

option(BENCH_COUNT_ALLOCS
    "Replace the global allocator to report heap volume/count (disturbs timing)" OFF)

# Preset name used in benchmark/bench_logs/<date>-<preset>-<profile>-BENCH.md.
# CMake does not export the active preset name, so the build-tree name is a
# stable stand-in; override with -DBENCH_PRESET_NAME=<name>.
get_filename_component(_bench_preset_default "${CMAKE_BINARY_DIR}" NAME)
set(BENCH_PRESET_NAME "${_bench_preset_default}" CACHE STRING
    "Name used in benchmark report filenames")

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    file(TO_CMAKE_PATH "${Python3_EXECUTABLE}" _bench_python)
else()
    set(_bench_python "python")
endif()

add_executable(ConcurrentBench benchmark/benchmark.cpp)
target_include_directories(ConcurrentBench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/benchmark
)
target_link_libraries(ConcurrentBench PRIVATE
    absl::synchronization
    benchmark::benchmark
    Threads::Threads
)
target_compile_definitions(ConcurrentBench PRIVATE
    BENCH_COUNT_ALLOCS=$<BOOL:${BENCH_COUNT_ALLOCS}>
    "BENCH_PRESET_NAME=\"${BENCH_PRESET_NAME}\""
    "BENCH_REPORT_SCRIPT=\"${CMAKE_CURRENT_SOURCE_DIR}/scripts/benchmark_report.py\""
    "BENCH_PYTHON=\"${_bench_python}\"")
target_compile_features(ConcurrentBench PRIVATE cxx_std_20)

if(NOT MSVC)
    target_compile_options(ConcurrentBench PRIVATE -Wall -Wextra)
    target_link_libraries(ConcurrentBench PRIVATE atomic)
    # Emits benchmark.cpp.su for the static peak-stack report.  MSVC has no
    # equivalent, so the report script reports "n/a" there.
    target_compile_options(ConcurrentBench PRIVATE -fstack-usage)
else()
    target_compile_options(ConcurrentBench PRIVATE /W4 /Zc:preprocessor)
    target_compile_definitions(ConcurrentBench PRIVATE 
        _AMD64_=1 
        _M_X64=100
    )
endif()


# --- PGO training workload -------------------------------------------------
# The regular benchmark defaults (9 repetitions, full console report) are intentionally overridden with 3.
# The default filter keeps training fast and deterministic.
if((MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"
    OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
   AND (PGO OR PGO_MODE STREQUAL "GENERATE"))
    pgo_apply(ConcurrentBench)
    # pgo.cmake puts the compiler directory on PATH for the training process
    # (needed for pgort140.dll on MSVC and the MSYS2 runtime DLLs on Clang)
    pgo_add_training_target(
    NAME concurrent-bench
    EXECUTABLE ConcurrentBench
    COMMAND
        --benchmark_filter=${PGO_TRAINING_FILTER}
        --benchmark_repetitions=3
        --benchmark_min_time=0.01s
    REPEAT 1
    )
endif()
# ---------------------------------------------------------------------------

# --- Tests ----------------------------------------------------------------
# include(CTest) calls enable_testing() and adds the BUILD_TESTING option.
include(CTest)

if(BUILD_TESTING)
    file(GLOB TEST_FILES tests/*_test.cpp)

    enable_testing()

    add_executable(ConcurrentTests ${TEST_FILES})
    target_include_directories(ConcurrentTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(ConcurrentTests PRIVATE
        GTest::gtest_main
        absl::synchronization
        Threads::Threads
    )

    if(NOT MSVC)
        target_link_libraries(ConcurrentTests PRIVATE atomic)
        target_compile_options(ConcurrentTests PRIVATE -Wall -Wextra)
    else()
        target_compile_options(ConcurrentTests PRIVATE /W4 /Zc:preprocessor)
    endif()


    include(GoogleTest)
    # cmake/runtime-dlls.cmake copies the DLLs with a POST_BUILD command that is
    # registered at the end of this directory, so discovering tests at ctest
    # time avoids running ConcurrentTests before its DLLs are in place.
    set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)
    if(NOT MSVC)
        # System benchmark/gtest/absl are DLLs on MSYS2.  Put the compiler's
        # runtime directory first so ctest works from any shell, not only from
        # an UCRT64 shell or the verify script.
        get_filename_component(_test_runtime_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
        gtest_discover_tests(ConcurrentTests
            PROPERTIES TIMEOUT 60 LABELS unit
                ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:${_test_runtime_dir}"
        )
    else()
        gtest_discover_tests(ConcurrentTests
            PROPERTIES TIMEOUT 60 LABELS unit
        )
    endif()
endif()
# ---------------------------------------------------------------------------