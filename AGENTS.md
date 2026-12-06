# Working on Flexser

Build a small, principled C++20 multi-format parsing, serialization, and columnar bridge engine (`libflexser.a`) where one deep core engine (`include/flexser/core/`, `src/core/`) powers thin, declarative format bindings (`include/flexser/formats/`, `src/formats/`). Prefer fewer concepts, states, and independently maintained rules over bespoke per-format code. Code and documentation are in English.

## Start with the task

| Task | Read |
|---|---|
| Core primitives, sinks, or cursor contracts | [`ARCHITECTURE.md`](ARCHITECTURE.md), `include/flexser/core/` |
| Adding or modifying a format binding | [`ARCHITECTURE.md`](ARCHITECTURE.md#core-structural-engines), the matching core engine (`brace_engine.hpp`, `block_engine.hpp`, `line_engine.hpp`, `tabular_engine.hpp`, `tlv_engine.hpp`, `markup_engine.hpp`, `columnar.hpp`), and `include/flexser/formats/` |
| Performance-sensitive engine changes | [`ARCHITECTURE.md`](ARCHITECTURE.md#architectural-invariants) and the paired benchmark loop below |
| Specification conformance or adversarial safety | [`certification/README.md`](certification/README.md), `tests/` |

## Core engine design and simplification discipline

Use the `software-design-philosophy` discipline for every structural or performance decision. Judge maintainability by change amplification, cognitive load, and hidden dependencies.

- **Uniform directory layout (`core/` vs `formats/`).** `include/flexser/` contains only `flexser.hpp`, `core/`, and `formats/`; `src/` contains only `core/` and `formats/`. Never introduce standalone format subdirectories (such as `include/flexser/xml/` or `src/xml/`) or private `*_parser_impl.hpp` files inside `src/formats/`.
- **Derive format bindings from shared core engines without leaking format state into `core/` or optimization hooks into `formats/`.** Every format uses shared `core/` primitives (`BraceDialect<Spec>`, `DelimitedTlvDialect<Spec>`, `BinaryTagDialect<Spec>`, `FlatLineKvDialect<Spec>`, `SectionKvDialect<Spec>`, `StanzaKvDialect<Spec>`, `TabularDialect<Spec>`, `core::markup` + `core::xpath`, `core::columnar`, `ScopeKeyGuard`, `RawTapeEmitter`, and `shape_cache.hpp` scope combinators). Format-specific grammar state machines (TOML 1.0 tables/timestamps in `formats/toml.{hpp,cpp}`, YAML 1.2 block/flow/anchors/merges in `formats/yaml.{hpp,cpp}`, XML DTDs in `formats/xml.{hpp,cpp}`) live strictly in `formats/` and run in a single forward pass with zero whole-file pre-scan veto and zero `out = T{}` rollback.
- **One authority per rule.** Google Highway SIMD kernels, hex nibble decoding, `\uXXXX`/`\UXXXXXXXX` escapes, UTF-8 DFA validation, SWAR/Clinger/Eisel-Lemire number conversion, quoted-string scanning/unescaping, 4-slot SWAR scope key deduplication (`ScopeKeyGuard`), pre-reserved `RawTapeEmitter`, adaptive `WireShapeCache`, and public API facades each have **one** authoritative owner in `core/`. Format files never copy-paste or re-implement these mechanisms.
- **Optimize the shared core, never overfit a format or benchmark.** Trace redundant branches, memory traffic, or cursor spills to the `core/` primitive that owns them so **optimizing once accelerates every format**. Strictly forbid:
  - Bespoke typed or DOM fast paths confined to a single format header.
  - Hardcoded benchmark-shape branches (such as unrolling specific struct field counts `2/4/5/6` instead of general `2x` loop pipelining, or hardcoding 2-element `[lon, lat]` arrays instead of general contiguous numeric sequences).
- **Proportional binding complexity.** Public format headers in `include/flexser/formats/*.hpp` must remain thin declarative specifications (`~50–250` lines), and `src/formats/*.cpp` may exist **only** for formats with genuine non-streaming specification state (`toml.cpp`, `xml.cpp`, `yaml.cpp`). Complexity inversion—where a simpler grammar like JSON requires more code than YAML or XML—is an immediate architectural defect.
- **Clean domain and mechanism naming.**
  - Inside `core/`, name primitives by the mechanism or contract they own (`num::parse_i64`, `escape::decode_backslash_step`, `dsl::scan_quoted`, `dsl::scan_number`, `simd::scan_block_lines64`, `core::ScopeKeyGuard`), **never** after a single consumer format (`scan_json_quoted`, `kJsonStopLut` in `core/`) and **never** with marketing adjectives (`parse_fast_...`).
  - Inside `flexser::<fmt>`, do not repeat `<fmt>` in internal or public identifiers (`parse_i64`, not `parse_fast_yaml_i64`).

## Quality and safety boundaries

- **Zero Highway SIMD leakage outside `src/core/`.** Neither `include/` nor `src/formats/` may `#include <hwy/highway.h>` or `simd_hwy_internal.hpp`. Public headers use portable inline SWAR for short safe-zone operations and delegate wide vector loops to `src/core/*.cpp`.
- **Zero dead or unverified headers.** Every header under `include/flexser/formats/` must be wired into `<flexser/flexser.hpp>`, compiled by `ctest`, and covered by round-trip, malformed-input rejection, and rvalue `std::string&&` lifetime guard tests (`ErrorCode::UnbufferedEscapeInView`).
- **Zero intermediate staging allocations on streaming formats.** Formats without forward references or reopened DAG merges stream directly into `ScopedValueSink` (`ValidateSink`, `TapeValueSink`, `DirectSink<T>`, `TranscodeSink<Emitter>`).

## Development and verification loop

Develop structural changes in a dedicated Git worktree, advancing in complete, independently verifiable slices:

```sh
# 1. Configure and run full unit, regression, certification, and dialect suites (Release)
cmake -S . -B /tmp/flexser-build -DCMAKE_BUILD_TYPE=Release \
  -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build /tmp/flexser-build -j
ctest --test-dir /tmp/flexser-build --output-on-failure

# 2. Verify zero leaks / UB under AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B /tmp/flexser-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DFLEXSER_BUILD_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build /tmp/flexser-asan -j
ctest --test-dir /tmp/flexser-asan --output-on-failure

# 3. Run Foundry AST governance gates & Core Engine LOC delta
bun run --silent tools check
bun run --silent tools code HEAD

# 4. Run paired A/B regression gate vs HEAD & peer anchors vs yyjson / pugixml
bun run --silent tools compare commit HEAD --pairs 12
bun run --silent tools compare peers --blocks 4
```

Use Conventional Commits (`refactor(core): ...`, `perf(core): ...`, `docs: ...`) with DCO sign-off (`git commit -s`) and keep structural unifications cleanly attributable.
