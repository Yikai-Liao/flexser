cmake_minimum_required(VERSION 3.20)
project(velori VERSION 1.0.0 LANGUAGES CXX)

option(VELORI_NATIVE_ARCH "Tune the build for the host CPU microarchitecture" OFF)
option(VELORI_BENCH_PEERS "Compare installed JSON/XML parsers and toml++" OFF)
option(VELORI_BUILD_TESTS "Build Velori unit, regression, and certification suites" OFF)
option(VELORI_BUILD_BENCHMARKS "Build standalone Velori throughput & memory benchmarks" OFF)

find_package(hwy CONFIG QUIET)
if(NOT hwy_FOUND)
    include(FetchContent)
    set(HWY_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(HWY_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(HWY_ENABLE_CONTRIB OFF CACHE BOOL "" FORCE)
    set(HWY_CMAKE_RVV OFF CACHE BOOL "Require RVV in all Highway RISC-V code")
    FetchContent_Declare(
        highway
        GIT_REPOSITORY https://github.com/google/highway.git
        GIT_TAG        1.2.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(highway)
    set_property(DIRECTORY "${highway_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
endif()

function(velori_apply_native_arch target_name)
    if(VELORI_NATIVE_ARCH AND NOT CMAKE_CROSSCOMPILING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target_name} PRIVATE -mcpu=native)
        else()
            target_compile_options(${target_name} PRIVATE -march=native)
        endif()
    endif()
endfunction()

add_library(velori STATIC
    src/core/core_runtime.cpp
    src/formats/json.cpp
    src/formats/toml.cpp
    src/formats/yaml.cpp
    src/formats/config.cpp
    src/formats/csv_simd.cpp
    src/xml/xml.cpp
    src/xml/xpath.cpp
)
add_library(velori::velori ALIAS velori)

target_include_directories(velori PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(velori PUBLIC cxx_std_20)
if(TARGET hwy::hwy)
    target_link_libraries(velori PRIVATE hwy::hwy)
else()
    target_link_libraries(velori PRIVATE hwy)
endif()
velori_apply_native_arch(velori)

if(VELORI_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)

    add_executable(velori_tests tests/test_velori.cpp)
    target_link_libraries(velori_tests PRIVATE velori::velori)
    velori_apply_native_arch(velori_tests)
    add_test(NAME velori_tests COMMAND velori_tests)

    add_executable(velori_redteam_regressions tests/test_redteam_regressions.cpp)
    target_link_libraries(velori_redteam_regressions PRIVATE velori::velori Threads::Threads)
    velori_apply_native_arch(velori_redteam_regressions)
    add_test(NAME velori_redteam_regressions COMMAND velori_redteam_regressions)

    add_executable(velori_certification certification/src/cert_main.cpp)
    target_link_libraries(velori_certification PRIVATE velori::velori)
    velori_apply_native_arch(velori_certification)
    add_test(NAME velori_certification COMMAND velori_certification)

    add_executable(velori_conformance certification/src/conformance.cpp)
    target_link_libraries(velori_conformance PRIVATE velori::velori)
    velori_apply_native_arch(velori_conformance)

    add_executable(velori_v1_regressions tests/test_v1_regressions.cpp)
    target_link_libraries(velori_v1_regressions PRIVATE velori::velori)
    velori_apply_native_arch(velori_v1_regressions)
    set(VELORI_DENSE_TEST_INCLUDE "" CACHE PATH "Directory containing ankerl/unordered_dense.h")
    if(VELORI_DENSE_TEST_INCLUDE)
        target_include_directories(velori_v1_regressions PRIVATE "${VELORI_DENSE_TEST_INCLUDE}")
        target_compile_definitions(velori_v1_regressions PRIVATE VELORI_TEST_DENSE)
    endif()
    add_test(NAME velori_v1_regressions COMMAND velori_v1_regressions)

    add_executable(velori_dialect_tests tests/test_dialects_binary_arrow.cpp)
    target_link_libraries(velori_dialect_tests PRIVATE velori::velori)
    velori_apply_native_arch(velori_dialect_tests)
    add_test(NAME velori_dialect_tests COMMAND velori_dialect_tests)

    foreach(test_target IN ITEMS velori_tests velori_redteam_regressions velori_certification velori_dialect_tests)
        if(MSVC)
            target_compile_options(${test_target} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${test_target} PRIVATE -UNDEBUG)
        endif()
    endforeach()
endif()

if(VELORI_BUILD_BENCHMARKS)
    add_executable(velori_bench benchmarks/bench_velori.cpp)
    target_link_libraries(velori_bench PRIVATE velori::velori)
    if(VELORI_BENCH_PEERS)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(VELORI_PEERS REQUIRED IMPORTED_TARGET pugixml simdjson yyjson)
        find_path(VELORI_TOMLPLUSPLUS_INCLUDE toml++/toml.hpp REQUIRED)
        target_include_directories(velori_bench PRIVATE "${VELORI_TOMLPLUSPLUS_INCLUDE}")
        target_link_libraries(velori_bench PRIVATE PkgConfig::VELORI_PEERS)
        target_compile_definitions(velori_bench PRIVATE VELORI_BENCH_PEERS)
        add_executable(velori_bench_yyjson benchmarks/bench_yyjson_4x4.cpp)
        target_link_libraries(velori_bench_yyjson PRIVATE velori::velori PkgConfig::VELORI_PEERS)
        velori_apply_native_arch(velori_bench_yyjson)
    endif()
    velori_apply_native_arch(velori_bench)
endif()
