# Working on the C++20 implementation

The C++20 library in `cpp/` builds `flexser::flexser` (`STATIC`) with public headers under `cpp/include/flexser/` and compiled runtimes under `cpp/src/`. It satisfies the shared contracts in [`conformance/semantics.md`](../conformance/semantics.md) and the repository rules in [`AGENTS.md`](../AGENTS.md).

## Toolchain, formatting, and lint

- **Compiler & CMake floor:** C++20 (`cxx_std_20`, GCC 11+, Clang 15+, MSVC 2022, macOS 13.0+ libc++), CMake 3.21+. Never mutate global `CMAKE_CXX_FLAGS_*` or embed machine-local paths (`/opt/homebrew`, `/Users/`, `/home/`).
- **Formatting & static analysis:** [`.clang-format`](../.clang-format) owns layout (LLVM-based, 4-space indent, 100 columns, `PointerAlignment: Left`, `SortIncludes: Never`, `Standard: c++20`); [`.clang-tidy`](../.clang-tidy) enforces static safety across `cpp/include/`, `cpp/src/`, and `cpp/tests/`.
- **Default warnings:** target `-Wall -Wextra -Wpedantic` (MSVC `/W4 /utf-8 /permissive-`) on new or modified translation units; keep public headers free of warnings when compiled standalone with `-Icpp/include` only.

## Highway SIMD containment and header hygiene

- **Strict SIMD isolation:** neither `cpp/include/` nor `cpp/src/formats/` may `#include <hwy/highway.h>` or `simd_hwy_internal.hpp`. All wide Google Highway kernels live exclusively inside `cpp/src/core/*.cpp` and link `hwy` `PRIVATE` to `flexser`. Public headers use portable inline SWAR for short safe-zone operations and delegate wide vector scans to `cpp/src/core/`.
- **Header structure:** use `#pragma once` in C++ headers (no `#ifndef` include guards; pure C ABI headers use `#ifndef FLEXSER_*_H`). No `using namespace` in headers and no `namespace std` injection. Order includes in 4 blank-line-separated alphabetical groups: (1) own header, (2) C/C++ standard library `<...>`, (3) third-party `<...>`, (4) project `"..."`. Avoid `<iostream>` in core headers (`<iosfwd>` if needed).
- **Uniform layout:** `cpp/include/flexser/` contains only `flexser.hpp`, `core/`, and `formats/`; `cpp/src/` contains only `core/` and `formats/`. Only non-streaming grammar resolvers (`toml.cpp`, `xml.cpp`, `yaml.cpp`) may live in `cpp/src/formats/`.

## Ownership, zero-copy lifetimes, and safety

- **Values own; views borrow:** `Document` owns a heap-pinned `DocumentStorage` (16-byte preorder `TapeNode` array + `StringArena`). Moving `Document` preserves `Node` handles; destroying or overwriting it invalidates them.
- **Zero-copy view guard:** `std::string_view` and `std::span<const std::byte>` fields borrow caller-pinned input memory. Never return dangling views from rvalue `std::string&&` buffers or unbuffered escapes: enforce `forbid_views` and fail with `ErrorCode::UnbufferedEscapeInView`.
- **Single-pass local deopt:** optimistic type-prior paths (`dialect::fast`, `WireShapeCache`, `shape_cache.hpp`) verify exact wire framing locally at container/item boundaries and step into general grammar rules on complex items—never whole-file pre-scan veto and never `out = T{}` rollback.
- **C++20 engineering discipline:**
  - Prefer Rule of Zero and value semantics; keep raw allocation inside encapsulated arena/tape/Arrow-buffer primitives.
  - Mark single-argument constructors `explicit` and forbid implicit conversion operators.
  - Use checked arithmetic (`std::in_range` / explicit bounds checks) before narrowing or unsigned subtraction; zero C-style casts and zero union/`reinterpret_cast` type punning (only `reinterpret_cast` at explicit byte or Arrow C Data Interface ABI boundaries with alignment/aliasing comments).
  - Use `noexcept` only where throwing is impossible (moves, `swap`, destructors, infallible kernels). Core library code never prints to `stdout`/`stderr`.
  - Prefer templates, concepts, `if constexpr`, and fold expressions over macros; reserve `FLEXSER_*` macros for compiler/platform conditionals and public API facade registration. Zero mutable global state, zero RTTI/`dynamic_cast`, zero virtual inheritance, zero C++20 modules.
  - Naming for new code: `PascalCase` for types/concepts/enums/enumerators/template parameters; `snake_case` for functions/variables/public struct fields; `snake_case_` for private class members; `UPPER_CASE` for constants; `FLEXSER_UPPER_CASE` for macros. Never name `core/` primitives after a single consumer format (`scan_json_quoted`) or with marketing adjectives (`parse_fast_*`).

## Validation

Run from the repository root:

```sh
# Release unit, regression, dialect, and certification suites
cmake -B build -DCMAKE_BUILD_TYPE=Release -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/flexser_bench_worker

# ASan + UBSan suite
cmake -B build-san -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFLEXSER_BUILD_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
cmake --build build-san -j
ASAN_OPTIONS=abort_on_error=0:halt_on_error=1:print_stacktrace=1:strict_string_checks=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir build-san --output-on-failure

# Differential oracle check
python3 conformance/check_against_oracles.py build/cpp/flexser_conformance
```
