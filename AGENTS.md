# Working on Flexser

Build a small, principled multi-format parsing, serialization, and columnar bridge engine where one deep core engine (`cpp/include/flexser/core/`, `cpp/src/core/`, and planned `rust/flexser/`) powers thin, declarative format bindings (`formats/`). Prefer fewer concepts, states, and independently maintained rules over bespoke per-format code. Code and documentation are in English.

## Start with the task

| Task | Read |
|---|---|
| Wire-format contracts, lifetimes, UTF-8, or Arrow C Data Interface | [Shared semantics](conformance/semantics.md) |
| Core structural engines, sinks, or architectural invariants | [Engine reference](docs/design/engine.md) |
| Extending `core/` meta-language primitives or `Spec` surfaces | [Meta-language proposals](docs/proposals/README.md) |
| C++20 implementation, Highway SIMD isolation, or sanitizers | [C++ guide](cpp/AGENTS.md) |
| Adding or modifying a format binding | [Engine reference](docs/design/engine.md#core-structural-engines) and `cpp/include/flexser/formats/` |
| Paired benchmarks or peer anchor comparisons (`yyjson`, `pugixml`) | [Benchmark protocol](docs/development/benchmarking.md) |
| Governance rules, Core SLOC scopes, or boundary checks | [`policy.toml`](policy.toml) |
| Commit, PR validation, or release | [Contributing](CONTRIBUTING.md) or [Releases](RELEASING.md) |

Read the relevant sections as needed. [The task index](docs/README.md) covers every owner in the repository.

## Development loop

Use the maintained Foundry CLI from the repository root. Its compact output serves agents first; reports and SVGs provide the human view.

- Check mechanical boundaries and SPDX/symlink rules: `bun run --silent tools check`.
- Inspect handwritten Core Engine Production SLOC delta: `bun run --silent tools code origin/main --text`.
- Preview a benchmark plan: `bun run --silent tools plan local`.
- Compare working tree against a baseline commit: `bun run --silent tools compare commit HEAD --pairs 12 --out target/flexser-commit`.
- Compare against `yyjson` and `pugixml` anchors: `bun run --silent tools compare peers --blocks 4 --out target/flexser-peers`.

Start performance work with `local`, verify Core Engine SLOC alongside speedups, and keep raw measurements (`target/`, `build/`, `bench/results/`) outside Git.

## Core vs. format design discipline

Judge maintainability by change amplification, cognitive load, and hidden dependencies, not by line or file count alone.

- **Derive format bindings from shared core engines.** Every format builds on shared `core/` primitives (`BraceDialect<Spec>`, `DelimitedTlvDialect<Spec>`, `BinaryTagDialect<Spec>`, `FlatLineKvDialect<Spec>`, `SectionKvDialect<Spec>`, `StanzaKvDialect<Spec>`, `TabularDialect<Spec>`, `core::markup` + `core::xpath`, `core::columnar`, `ScopeKeyGuard`, `RawTapeEmitter`, and `shape_cache.hpp`). Format-specific state machines (TOML 1.0 tables/timestamps, YAML 1.2 block/flow/anchors/merges, XML 1.0 DTDs) stay strictly in `formats/` and execute in a single forward pass with zero whole-file pre-scan veto and zero `out = T{}` rollback.
- **One authority per rule.** Google Highway SIMD kernels, hex nibble decoding, `\uXXXX`/`\UXXXXXXXX` escapes, Shift-Table UTF-8 DFA validation, SWAR/Clinger/Eisel-Lemire number conversion, quoted-string scanning, `ScopeKeyGuard`, `RawTapeEmitter`, `WireShapeCache`, and public facades each have **one** owner in `core/`. Format files never copy-paste these mechanisms.
- **Optimize the shared core, never overfit a format or benchmark.** Trace redundant branches, memory traffic, or cursor spills to the `core/` primitive that owns them so optimizing once accelerates every dialect. Strictly forbid bespoke single-format fast paths or hardcoded benchmark-shape branches (such as unrolling specific struct field counts `2/4/5/6` instead of general `2x` pipelining).
- **Proportional two-tier binding complexity.** Regular streaming and binary adapters stay concise single-file bindings (`<= 260` production SLOC in `cpp/include/flexser/formats/*.hpp`, `<= 280` in `rust/flexser/src/formats/*.rs`), while irreducible context-sensitive wire grammars (`toml`, `xml`, `yaml`) live honestly in `cpp/src/formats/*.cpp` or bounded role modules under `rust/flexser/src/formats/<fmt>/` (`<= 380` production SLOC per file) rather than being smuggled into `core/`.
- **Clean mechanism naming.** Name `core/` primitives strictly by orthogonal data-plane, model/query, or bidirectional wire mechanism (`ByteSet`, `ValueSink`, `ValueCursor`, `PathStream`, `PathPolicy`, `Wire`), never after a single consumer format, disguised 1-format "meta-engine", or marketing adjective (`parse_fast_*`).
- **Mandatory meta-language proposal gate.** Never smuggle format-specific wire parsers, single-format query dialects, keyword tables, or single-format state transitions into `core/` (`core::model::xpath` is a universal 15-format Quotient-Tree `Document` query engine over `Element`/`Object`/`Array`), and never leak SIMD/SWAR, `RawSpan`/`in_arena`, hash-slot plumbing, or byte-by-byte payload loops into `formats/`. Extending or adding any `core/` primitive or `policy.toml` boundary requires explicit approval on a proposal under [`docs/proposals/`](docs/proposals/README.md) satisfying all 6 anti-disguise laws (`>= 2` live shipped format consumers, zero vaporware excuses) first.

## Quality boundaries

- Each language implementation follows its own idioms while sharing [`conformance/semantics.md`](conformance/semantics.md) and the `conformance/` Python oracle runners. Language-specific rules live in that directory (currently [`cpp/AGENTS.md`](cpp/AGENTS.md); future Rust rules will live in `rust/AGENTS.md`).
- Keep zero Highway SIMD leakage outside `cpp/src/core/` (`strict-simd-containment` in `policy.toml`).
- Every format header under `cpp/include/flexser/formats/` must be wired into `<flexser/flexser.hpp>`, compiled by `ctest`, and covered by round-trip, malformed-input rejection, and rvalue `std::string&&` lifetime guard tests (`ErrorCode::UnbufferedEscapeInView`).
- Every fact has one owner in [`docs/README.md`](docs/README.md#who-owns-what); edit the owner and link from everywhere else instead of duplicating rules or tables. Track unfinished work in [`ROADMAP.md`](ROADMAP.md).

## Commands

Run checks for the affected boundary from the repository root:

```sh
bun run --silent tools check
bun run --silent tools code origin/main --text
cmake -B build -DCMAKE_BUILD_TYPE=Release -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/flexser_bench_worker
python3 conformance/check_against_oracles.py build/cpp/flexser_conformance
```

ASan/UBSan and full upstream conformance suites (`JSONTestSuite`, `toml-test`, `yaml-test-suite`, W3C XMLTS) are documented in [`cpp/AGENTS.md`](cpp/AGENTS.md#validation) and [`conformance/semantics.md`](conformance/semantics.md#running-conformance-checks). Use Conventional Commits (64-character title limit) with DCO sign-off (`git commit -s`).
