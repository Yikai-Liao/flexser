cmake_minimum_required(VERSION 3.21)
project(flexser VERSION 1.0.0 LANGUAGES C CXX)

option(FLEXSER_NATIVE_ARCH "Tune the build for the host CPU microarchitecture" OFF)
option(FLEXSER_BUILD_TESTS "Build Flexser unit, regression, and conformance suites" OFF)
option(FLEXSER_BUILD_BENCHMARKS "Build Flexser benchmark worker" OFF)
option(FLEXSER_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

if(FLEXSER_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(cpp)

if(FLEXSER_BUILD_BENCHMARKS)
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

    add_executable(flexser_bench_worker bench/cpp/worker.cpp)
    target_link_libraries(flexser_bench_worker PRIVATE
        flexser::flexser
        ${FLEXSER_YYJSON_TARGET}
        ${FLEXSER_PUGIXML_TARGET}
    )
    flexser_apply_native_arch(flexser_bench_worker)
endif()
