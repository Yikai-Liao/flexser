cmake_minimum_required(VERSION 3.21)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(flexser VERSION 1.0.0 LANGUAGES CXX)
endif()

option(FLEXSER_NATIVE_ARCH "Tune the build for the host CPU microarchitecture" OFF)
option(FLEXSER_BUILD_TESTS "Build Flexser unit, regression, and conformance suites" OFF)
option(FLEXSER_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

find_package(hwy 1.2.0 CONFIG QUIET)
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
    if(NOT TARGET hwy::hwy AND TARGET hwy)
        add_library(hwy::hwy ALIAS hwy)
    endif()
endif()

find_package(stria CONFIG QUIET)
if(NOT TARGET stria::stria)
    set(_flexser_stria_dir "")
    foreach(_cand
        "${CMAKE_CURRENT_SOURCE_DIR}/../../stria"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../../stria"
        "$ENV{FOUNDRY_REPO_ROOT}/../stria")
        if(EXISTS "${_cand}/cpp/CMakeLists.txt")
            set(_flexser_stria_dir "${_cand}")
            break()
        endif()
    endforeach()
    set(_flexser_saved_bt "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    set(STRIA_ENABLE_IPO OFF)
    set(STRIA_WARNINGS_AS_ERRORS OFF)
    set(STRIA_SANITIZE OFF)
    if(_flexser_stria_dir)
        add_subdirectory("${_flexser_stria_dir}/cpp" "${CMAKE_CURRENT_BINARY_DIR}/stria_build" EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(
            stria_ext
            GIT_REPOSITORY https://github.com/Yikai-Liao/stria.git
            GIT_TAG        main
            GIT_SHALLOW    TRUE
            SOURCE_SUBDIR  cpp
            EXCLUDE_FROM_ALL
        )
        FetchContent_MakeAvailable(stria_ext)
    endif()
    set(BUILD_TESTING "${_flexser_saved_bt}")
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

function(flexser_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /utf-8 /permissive-)
        if(FLEXSER_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        if(FLEXSER_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
    endif()
endfunction()

set(FLEXSER_SOURCES
    src/core/core_runtime.cpp
    src/core/brace_runtime.cpp
    src/core/block_runtime.cpp
    src/core/line_runtime.cpp
    src/core/xpath.cpp
    src/formats/xml.cpp
    src/formats/toml.cpp
    src/formats/yaml.cpp
)
foreach(_opt_src
    src/core/markup_runtime.cpp
    src/core/markup/dom_simd.cpp
    src/core/markup/pull_writer.cpp
)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_opt_src}")
        list(APPEND FLEXSER_SOURCES "${_opt_src}")
    endif()
endforeach()

add_library(flexser STATIC ${FLEXSER_SOURCES})
add_library(flexser::flexser ALIAS flexser)

target_include_directories(flexser PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(flexser PUBLIC cxx_std_20)
set_target_properties(flexser PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
if(TARGET hwy::hwy)
    target_link_libraries(flexser PRIVATE hwy::hwy)
else()
    target_link_libraries(flexser PRIVATE hwy)
endif()
target_link_libraries(flexser PUBLIC stria::stria)
if(TARGET stria)
    set_target_properties(stria PROPERTIES POSITION_INDEPENDENT_CODE ON)
    flexser_apply_native_arch(stria)
endif()
flexser_apply_native_arch(flexser)
flexser_apply_warnings(flexser)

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

    set(_flexser_conformance_dir "${CMAKE_CURRENT_SOURCE_DIR}/../conformance/cpp")
    set(_flexser_assert_targets flexser_tests flexser_redteam_regressions flexser_dialect_tests)
    if(EXISTS "${_flexser_conformance_dir}/cert_main.cpp")
        add_executable(flexser_certification "${_flexser_conformance_dir}/cert_main.cpp")
        target_link_libraries(flexser_certification PRIVATE flexser::flexser)
        flexser_apply_native_arch(flexser_certification)
        add_test(NAME flexser_certification COMMAND flexser_certification)
        list(APPEND _flexser_assert_targets flexser_certification)
    endif()
    if(EXISTS "${_flexser_conformance_dir}/conformance.cpp")
        add_executable(flexser_conformance "${_flexser_conformance_dir}/conformance.cpp")
        target_link_libraries(flexser_conformance PRIVATE flexser::flexser)
        flexser_apply_native_arch(flexser_conformance)
    endif()

    foreach(test_target IN LISTS _flexser_assert_targets)
        if(MSVC)
            target_compile_options(${test_target} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${test_target} PRIVATE -UNDEBUG)
        endif()
    endforeach()
endif()
