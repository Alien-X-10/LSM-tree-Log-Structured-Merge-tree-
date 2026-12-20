cmake_minimum_required(VERSION 3.20)

project(lsm_tree
    VERSION 0.1.0
    DESCRIPTION "C++20 LSM-Tree Storage Engine"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(lsm_engine STATIC
    src/status.cc
    src/coding.cc
    src/fault_injection.cc
    src/wal/wal.cc
    src/memtable/arena.cc
    src/memtable/memtable.cc
    src/storage/internal_key.cc
    src/storage/merging_iterator.cc
    src/storage/version_set.cc
    src/storage/compaction.cc
    src/sstable/bloom_filter.cc
    src/sstable/block.cc
    src/sstable/sstable.cc
    src/db.cc
)

target_include_directories(lsm_engine
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(lsm_engine PUBLIC cxx_std_20)
target_link_libraries(lsm_engine PUBLIC Threads::Threads)
target_compile_options(lsm_engine
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

enable_testing()

include(FetchContent)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googletest)

add_executable(lsm_tests
    tests/sanity_test.cc
    tests/coding_test.cc
    tests/wal_test.cc
    tests/skiplist_test.cc
    tests/db_recovery_test.cc
    tests/bloom_and_block_test.cc
    tests/sstable_test.cc
    tests/differential_test.cc
    tests/manifest_test.cc
    tests/compaction_test.cc
    tests/crash_fault_injection_test.cc
    tests/metrics_test.cc
)

target_link_libraries(lsm_tests
    PRIVATE
        lsm_engine
        GTest::gtest_main
)

target_compile_options(lsm_tests
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

include(GoogleTest)
gtest_discover_tests(lsm_tests)

add_executable(lsm_crash_worker
    tools/lsm_crash_worker.cc
)
target_include_directories(lsm_crash_worker
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
)
target_link_libraries(lsm_crash_worker
    PRIVATE
        lsm_engine
)
target_compile_options(lsm_crash_worker
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

add_executable(lsm_crash_harness
    tools/lsm_crash_harness.cc
)
target_include_directories(lsm_crash_harness
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
)
target_link_libraries(lsm_crash_harness
    PRIVATE
        lsm_engine
)
target_compile_options(lsm_crash_harness
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(NOT CMAKE_CXX_FLAGS MATCHES "fsanitize=thread")
    add_test(
        NAME CrashHarnessSmoke
        COMMAND lsm_crash_harness
            --worker $<TARGET_FILE:lsm_crash_worker>
            --cycles 10
            --sync-mode sync
    )
    set_tests_properties(CrashHarnessSmoke PROPERTIES TIMEOUT 120)
endif()

add_executable(lsm_bench
    tools/lsm_bench.cc
)
target_link_libraries(lsm_bench
    PRIVATE
        lsm_engine
)
target_compile_options(lsm_bench
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(NOT CMAKE_CXX_FLAGS MATCHES "fsanitize=thread")
    add_test(
        NAME LsmBenchSmoke
        COMMAND lsm_bench
            --num-keys 200
            --ops 200
            --value-size 128
            --workload balanced
            --dist zipfian
            --memtable-kb 64
            --l0-trigger 2
            --l1-mb 1
            --max-sst-kb 64
            --bloom-bits 10
            --label smoke_balanced_zipf
    )
    set_tests_properties(LsmBenchSmoke PROPERTIES TIMEOUT 60)
endif()
