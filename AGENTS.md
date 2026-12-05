# Working on Flexser

Build a small, principled C++20 multi-format parsing, serialization, and columnar bridge engine (`libflexser.a`) where one deep core engine powers thin, declarative format bindings. Prefer fewer concepts, states, and independently maintained rules over bespoke per-format code. Code and documentation are in English.

## Start with the task

| Task | Read |
|---|---|
| Core primitives, sinks, or cursor contracts | [`ARCHITECTURE.md`](ARCHITECTURE.md), `include/flexser/core/` |
| Adding or modifying a format binding | [`ARCHITECTURE.md`](ARCHITECTURE.md#knowledge-boundaries), the shared engine (`brace_engine.hpp`, `line_engine.hpp`, `dialect.hpp`), and existing bindings in `include/flexser/formats/` |
| Performance-sensitive engine changes | [`ARCHITECTURE.md`](ARCHITECTURE.md#performance-and-fast-path-ownership) and the paired benchmark loop below |
| Specification conformance or adversarial safety | [`certification/README.md`](certification/README.md), `tests/` |

## Core engine design and simplification discipline

Use the `software-design-philosophy` discipline for every structural or performance decision. Judge maintainability by change amplification, cognitive load, and hidden dependencies.

- **Derive format bindings from shared core engines.** Every format is a projection of shared lexical, structural, and semantic primitives (`dsl`, `BraceDialect<Spec>`, `LineDialect<Spec>`, `ScopedValueSink`, `PreFormattedKeys`, `Emitter`). Before writing a parser or emitter loop in `formats/<fmt>.hpp`, ask which core engine owns that structure and express the format as compile-time policy traits plus only the irreducible syntax hooks unique to `<fmt>`.
- **One authority per rule.** Hex nibble decoding, `\uXXXX` UTF-16 surrogate pairs, UTF-8 validation, SWAR/Eisel-Lemire number conversion, quoted-string scanning/unescaping, trivia/comment skipping, compile-time key framing, adaptive wire-shape prediction, linear `TapeView` emission, and public API facades each have **one** authoritative owner in `core/`. Format files never copy-paste or re-implement these rules.
- **Optimize the shared core, never overfit a format or benchmark.** Trace redundant branches, memory traffic, or cursor spills to the `core/` primitive that owns them so **optimizing once accelerates every format**. Strictly forbid:
  - Bespoke typed or DOM fast paths confined to a single format (such as private struct decoders in `json.hpp` that leave `json5`, `msgpack`, `bencode`, `toml`, or `yaml` on slower paths).
  - Hardcoded benchmark-shape branches (such as unrolling specific struct field counts `2/4/5/6`, hardcoding 2-element `[lon, lat]` arrays instead of general contiguous numeric sequences, or tuning branches to specific benchmark string lengths).
- **Proportional binding complexity.** Binding complexity must match grammar complexity. Simple delimited, binary, or line-oriented formats (`json`, `json5`, `hjson`, `bencode`, `msgpack`, `csv`, `ini`, `env`, `properties`, `gitconfig`, `deb822`) must remain thin declarative specifications (`~80-200` lines). Complexity inversion—where a simpler grammar like JSON requires more code than YAML—is an immediate architectural defect.
- **Generalize, don't delete.** Retire a specialized path only when the general core primitive preserves the physical invariant that made it fast (register-resident safe-zone pointers, 8-byte word key comparison, in-place `std::string`/`std::vector` capacity reuse, SWAR numeric folding, single-pass UTF-8 bit accumulation). State the cost model before measuring.
- **Deep operations, not wrappers.** Public format facades are generated once through `core/facade.hpp`. Do not hand-copy `Parser`, `parse`, `parse_into`, `read_direct`, `to_string`, or rvalue `std::string&&` lifetime wrappers across format headers.
- **Clean domain and mechanism naming.**
  - Inside `core/`, name primitives by the mechanism or contract they own (`num::parse_i64`, `escape::decode_utf16_escape`, `dsl::scan_quoted`, `dsl::scan_number`, `dsl::skip_trivia`, `simd::copy_escaped_fast`), **never** after a single consumer format (`scan_json_quoted`, `kJsonStopLut` in `core/`) and **never** with marketing adjectives (`parse_fast_...`).
  - Inside `flexser::<fmt>`, do not repeat `<fmt>` in internal or public identifiers (`parse_i64`, not `parse_fast_yaml_i64`).

## Quality and safety boundaries

- **Zero `<hwy/highway.h>` in public headers.** Public headers under `include/flexser/` must remain pure C++20 using portable inline SWAR for short safe-zone operations and delegating wide vector loops to compiled translation units in `src/` (`libflexser.a`).
- **Zero dead or unverified headers.** Every header under `include/flexser/` must be included by `<flexser/flexser.hpp>` (or its umbrella), compiled by `ctest`, and covered by behavioral round-trip tests, malformed-input rejection tests, and rvalue `std::string&&` lifetime guard tests (`ErrorCode::UnbufferedEscapeInView` on borrowed `std::string_view` / `std::span<const std::byte>`).
- **Zero intermediate staging allocations on streaming formats.** Formats without forward references or reopened DAG merges must stream directly into `ScopedValueSink` (`ValidateSink`, `TapeValueSink`, `DirectSink<T>`, `TranscodeSink<Emitter>`) without materializing temporary `std::vector` or `std::string` trees.
- **Documentation hygiene.** Keep enduring architecture, vocabulary, and ownership tables in [`ARCHITECTURE.md`](ARCHITECTURE.md). Record conclusions, invariants, and trade-offs—not volatile line counts or raw benchmark dumps. Keep raw benchmark outputs outside Git.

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

# 3. Verify zero Highway header leakage in public headers
! grep -rn "hwy/highway.h" include/

# 4. Run paired throughput benchmarks against baseline
/tmp/flexser-build/flexser_bench 150
```

Use Conventional Commits (`refactor(core): ...`, `perf(core): ...`, `docs: ...`) and keep structural unifications cleanly attributable.
