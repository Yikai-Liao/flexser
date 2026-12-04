cmake_minimum_required(VERSION 3.20)
project(velori VERSION 1.0.0 LANGUAGES C CXX)

option(VELORI_NATIVE_ARCH "Tune the benchmark for the build host" OFF)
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

add_library(velori INTERFACE)
add_library(velori::velori ALIAS velori)

target_include_directories(velori INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(velori INTERFACE cxx_std_20)
if(TARGET hwy::hwy)
    target_link_libraries(velori INTERFACE hwy::hwy)
else()
    target_link_libraries(velori INTERFACE hwy)
endif()

include(FetchContent)
find_package(EXPAT 2.7.2 QUIET)
if(EXPAT_FOUND)
    set(velori_expat_target EXPAT::EXPAT)
else()
    set(EXPAT_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(EXPAT_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(EXPAT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(EXPAT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(EXPAT_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(expat
        GIT_REPOSITORY https://github.com/libexpat/libexpat.git
        GIT_TAG R_2_11_0
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR expat)
    FetchContent_MakeAvailable(expat)
    set(velori_expat_target expat::expat)
endif()
target_link_libraries(velori INTERFACE ${velori_expat_target})
target_compile_definitions(velori INTERFACE VELORI_WITH_EXPAT)

find_path(VELORI_FYAML_INCLUDE_DIR libfyaml/libfyaml-core.h)
find_library(VELORI_FYAML_LIBRARY fyaml)
if(VELORI_FYAML_INCLUDE_DIR AND VELORI_FYAML_LIBRARY)
    target_include_directories(velori INTERFACE ${VELORI_FYAML_INCLUDE_DIR})
    target_link_libraries(velori INTERFACE ${VELORI_FYAML_LIBRARY})
else()
    set(BUILD_TESTING OFF CACHE BOOL "Build dependency tests")
    set(ENABLE_PORTABLE_TARGET ON CACHE BOOL "Build portable libfyaml")
    FetchContent_Declare(fyaml
        GIT_REPOSITORY https://github.com/pantoniou/libfyaml.git
        GIT_TAG v0.9.6
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(fyaml)
    set_property(DIRECTORY "${fyaml_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
    target_link_libraries(velori INTERFACE fyaml_static)
endif()
target_compile_definitions(velori INTERFACE VELORI_WITH_FYAML)

if(VELORI_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)

    add_executable(velori_tests tests/test_velori.cpp)
    target_link_libraries(velori_tests PRIVATE velori::velori)
    add_test(NAME velori_tests COMMAND velori_tests)

    add_executable(velori_redteam_regressions tests/test_redteam_regressions.cpp)
    target_link_libraries(velori_redteam_regressions PRIVATE velori::velori Threads::Threads)
    add_test(NAME velori_redteam_regressions COMMAND velori_redteam_regressions)

    add_executable(velori_certification certification/src/cert_main.cpp)
    target_link_libraries(velori_certification PRIVATE velori::velori)
    add_test(NAME velori_certification COMMAND velori_certification)

    add_executable(velori_conformance certification/src/conformance.cpp)
    target_link_libraries(velori_conformance PRIVATE velori::velori)

    add_executable(velori_v1_regressions tests/test_v1_regressions.cpp)
    target_link_libraries(velori_v1_regressions PRIVATE velori::velori)
    set(VELORI_DENSE_TEST_INCLUDE "" CACHE PATH "Directory containing ankerl/unordered_dense.h")
    if(VELORI_DENSE_TEST_INCLUDE)
        target_include_directories(velori_v1_regressions PRIVATE "${VELORI_DENSE_TEST_INCLUDE}")
        target_compile_definitions(velori_v1_regressions PRIVATE VELORI_TEST_DENSE)
    endif()
    add_test(NAME velori_v1_regressions COMMAND velori_v1_regressions)

    foreach(test_target IN ITEMS velori_tests velori_redteam_regressions velori_certification)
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
    endif()
    if(VELORI_NATIVE_ARCH AND NOT CMAKE_CROSSCOMPILING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(velori_bench PRIVATE -march=native)
    endif()
endif()
