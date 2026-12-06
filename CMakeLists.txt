cmake_minimum_required(VERSION 3.20)
project(flexser VERSION 1.0.0 LANGUAGES CXX)

option(FLEXSER_NATIVE_ARCH "Tune the build for the host CPU microarchitecture" OFF)
option(FLEXSER_BENCH_PEERS "Compare installed JSON/XML parsers and toml++" OFF)
option(FLEXSER_BUILD_TESTS "Build Flexser unit, regression, and certification suites" OFF)
option(FLEXSER_BUILD_BENCHMARKS "Build standalone Flexser throughput & memory benchmarks" OFF)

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

function(flexser_apply_native_arch target_name)
    if(FLEXSER_NATIVE_ARCH AND NOT CMAKE_CROSSCOMPILING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target_name} PRIVATE -mcpu=native)
        else()
            target_compile_options(${target_name} PRIVATE -march=native)
        endif()
    endif()
endfunction()

add_library(flexser STATIC
    src/core/core_runtime.cpp
    src/core/brace_runtime.cpp
    src/core/block_runtime.cpp
    src/core/line_runtime.cpp
    src/core/markup_runtime.cpp
    src/core/xpath.cpp
    src/formats/xml.cpp
    src/formats/toml.cpp
    src/formats/yaml.cpp
)
add_library(flexser::flexser ALIAS flexser)

target_include_directories(flexser PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(flexser PUBLIC cxx_std_20)
if(TARGET hwy::hwy)
    target_link_libraries(flexser PRIVATE hwy::hwy)
else()
    target_link_libraries(flexser PRIVATE hwy)
endif()
flexser_apply_native_arch(flexser)

if(FLEXSER_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)

    add_executable(flexser_tests tests/test_flexser.cpp)
    target_link_libraries(flexser_tests PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_tests)
    add_test(NAME flexser_tests COMMAND flexser_tests)

    add_executable(flexser_redteam_regressions tests/test_redteam_regressions.cpp)
    target_link_libraries(flexser_redteam_regressions PRIVATE flexser::flexser Threads::Threads)
    flexser_apply_native_arch(flexser_redteam_regressions)
    add_test(NAME flexser_redteam_regressions COMMAND flexser_redteam_regressions)

    add_executable(flexser_certification certification/src/cert_main.cpp)
    target_link_libraries(flexser_certification PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_certification)
    add_test(NAME flexser_certification COMMAND flexser_certification)

    add_executable(flexser_conformance certification/src/conformance.cpp)
    target_link_libraries(flexser_conformance PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_conformance)

    add_executable(flexser_v1_regressions tests/test_v1_regressions.cpp)
    target_link_libraries(flexser_v1_regressions PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_v1_regressions)
    set(FLEXSER_DENSE_TEST_INCLUDE "" CACHE PATH "Directory containing ankerl/unordered_dense.h")
    if(FLEXSER_DENSE_TEST_INCLUDE)
        target_include_directories(flexser_v1_regressions PRIVATE "${FLEXSER_DENSE_TEST_INCLUDE}")
        target_compile_definitions(flexser_v1_regressions PRIVATE FLEXSER_TEST_DENSE)
    endif()
    add_test(NAME flexser_v1_regressions COMMAND flexser_v1_regressions)

    add_executable(flexser_dialect_tests tests/test_dialects_binary_arrow.cpp)
    target_link_libraries(flexser_dialect_tests PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_dialect_tests)
    add_test(NAME flexser_dialect_tests COMMAND flexser_dialect_tests)

    foreach(test_target IN ITEMS flexser_tests flexser_redteam_regressions flexser_certification flexser_dialect_tests)
        if(MSVC)
            target_compile_options(${test_target} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${test_target} PRIVATE -UNDEBUG)
        endif()
    endforeach()
endif()

if(FLEXSER_BUILD_BENCHMARKS)
    add_executable(flexser_bench benchmarks/bench_flexser.cpp)
    target_link_libraries(flexser_bench PRIVATE flexser::flexser)
    flexser_apply_native_arch(flexser_bench)

    find_package(PkgConfig QUIET)
    set(FLEXSER_YYJSON_TARGET "")
    set(FLEXSER_PUGIXML_TARGET "")
    if(PkgConfig_FOUND)
        pkg_check_modules(PC_YYJSON QUIET IMPORTED_TARGET yyjson)
        if(TARGET PkgConfig::PC_YYJSON)
            set(FLEXSER_YYJSON_TARGET PkgConfig::PC_YYJSON)
        endif()
        pkg_check_modules(PC_PUGIXML QUIET IMPORTED_TARGET pugixml)
        if(TARGET PkgConfig::PC_PUGIXML)
            set(FLEXSER_PUGIXML_TARGET PkgConfig::PC_PUGIXML)
        endif()
    endif()
    if(NOT FLEXSER_YYJSON_TARGET)
        include(FetchContent)
        set(YYJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(YYJSON_BUILD_DOC OFF CACHE BOOL "" FORCE)
        set(YYJSON_BUILD_MISC OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            yyjson
            GIT_REPOSITORY https://github.com/ibireme/yyjson.git
            GIT_TAG        0.10.0
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(yyjson)
        set(FLEXSER_YYJSON_TARGET yyjson)
    endif()
    if(NOT FLEXSER_PUGIXML_TARGET)
        include(FetchContent)
        set(PUGIXML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            pugixml
            GIT_REPOSITORY https://github.com/zeux/pugixml.git
            GIT_TAG        v1.15
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(pugixml)
        set(FLEXSER_PUGIXML_TARGET pugixml-static)
        if(NOT TARGET pugixml-static)
            set(FLEXSER_PUGIXML_TARGET pugixml)
        endif()
    endif()

    add_executable(flexser_bench_worker bench/worker.cpp)
    target_link_libraries(flexser_bench_worker PRIVATE
        flexser::flexser
        ${FLEXSER_YYJSON_TARGET}
        ${FLEXSER_PUGIXML_TARGET}
    )
    flexser_apply_native_arch(flexser_bench_worker)

    if(FLEXSER_BENCH_PEERS)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(FLEXSER_PEERS REQUIRED IMPORTED_TARGET pugixml simdjson yyjson)
        find_path(FLEXSER_TOMLPLUSPLUS_INCLUDE toml++/toml.hpp REQUIRED)
        target_include_directories(flexser_bench PRIVATE "${FLEXSER_TOMLPLUSPLUS_INCLUDE}")
        target_link_libraries(flexser_bench PRIVATE PkgConfig::FLEXSER_PEERS)
        target_compile_definitions(flexser_bench PRIVATE FLEXSER_BENCH_PEERS)
        add_executable(flexser_bench_yyjson benchmarks/bench_yyjson_4x4.cpp)
        target_link_libraries(flexser_bench_yyjson PRIVATE flexser::flexser PkgConfig::FLEXSER_PEERS)
        flexser_apply_native_arch(flexser_bench_yyjson)
    endif()
endif()
