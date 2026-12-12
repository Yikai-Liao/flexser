# Flexser

Build a small, principled Safe Rust multi-format parsing, serialization, and Apache Arrow columnar bridge engine (`rust/flexser/`) where one shared core (`rust/flexser/src/core/`) powers concise, declarative format specifications (`rust/flexser/src/formats/`). Prefer fewer concepts, states, and independently maintained rules over bespoke per-format code. Code and documentation are in English.

## Task routing

| Working on | Read first |
|---|---|
| Public usage, Cargo setup, or end-to-end examples | [Getting started](docs/guide/getting-started.md) |
| Format wire rules, UTF-8, DOM tape, zero-copy lifetimes, or Arrow layout | [Format and engine semantics](conformance/semantics.md) |
| Current `core/` modules, format facades, and architectural invariants | [Engine reference](docs/design/engine.md) |
| Ratified 4-stratum `core/` purification (`core::prim` -> `core::model` -> `core::wire` -> `formats/*`) | [Proposal 0001](docs/proposals/0001-rust-core-meta-primitives.md) and [Proposal gate](docs/proposals/README.md) |
| Adding or modifying a format module | [Engine reference](docs/design/engine.md) and `rust/flexser/src/formats/` |
| Benchmarks, `serde_json` / `quick-xml` anchors, or Core SLOC tracking | [Benchmark protocol](docs/development/benchmarking.md) and `bench/catalog.toml` |
| Mechanical boundaries, file caps, or SPDX/symlink rules | [`policy.toml`](policy.toml) |
| Releases or compatibility guarantees | [Releasing](RELEASING.md) |

## Repository layout

- `rust/flexser/` — Shipped Safe Rust library crate (`flexser`, sole dependency `fearless_simd = "1.3"`) and differential conformance CLI (`flexser_conformance`).
  - `src/core/` — `#![forbid(unsafe_code)]` zero-copy 16-byte `TapeNode` DOM (`Document<'a>`), SoA `StructBatch` / `RecordBatchView<'a>`, `fearless_simd` scanners, compiled XPath, and shared structural parsers/emitters.
  - `src/formats/` — 15 `#![forbid(unsafe_code)]` byte-wire format facades (`json`, `json5`, `hjson`, `ndjson`, `ini`, `env`, `properties`, `gitconfig`, `deb822`, `toml`, `yaml`, `csv`, `xml`, `bencode`, `msgpack`) plus `formats/arrow.rs`.
  - `src/arrow_ffi.rs` — Sole module containing `unsafe` code, implementing ABI-stable Apache Arrow C Data Interface (`ArrowSchema` / `ArrowArray`) export/import with `// SAFETY:` proofs.
- `conformance/` — Format/lifetime specification (`semantics.md`) and Python differential/upstream oracle runners (`check_against_oracles.py`, `run_conformance.py`).
- `bench/` — Foundry benchmark catalog (`catalog.toml`), execution plans (`plans/*.toml`), and isolated `#![forbid(unsafe_code)]` Rust worker (`bench/rust/`, `publish = false`) comparing `flexser` against `serde_json` and `quick-xml`.
- `docs/` — Documentation index, user guide, engine reference, core meta-language proposals, and benchmark protocol.

## Non-negotiable architectural principles

- **Safe Core & Explicit FFI Containment.** `rust/flexser/src/core/` and all 15 byte-wire modules in `rust/flexser/src/formats/` enforce `#[forbid(unsafe_code)]`, and `fearless_simd` is strictly confined to `rust/flexser/src/core/` (`strict-rust-simd-containment` in `policy.toml`). `unsafe` is permitted solely in `src/arrow_ffi.rs` and `src/formats/arrow.rs` for the Arrow C Data Interface ABI.
- **Sole Shipped Dependency.** `rust/flexser/Cargo.toml` depends exclusively on `fearless_simd = "1.3"` (`flexser-sole-dependency` in `policy.toml`). External benchmark peers (`serde_json`, `quick-xml`) live strictly inside `bench/rust/Cargo.toml`.
- **Orthogonal Core Basis & Mandatory 6-Law Proposal Gate.** `core/` must converge onto the ratified 4-stratum hourglass in [`Proposal 0001`](docs/proposals/0001-rust-core-meta-primitives.md): (1) `core::prim` (`pub(super)` domain-blind 64-byte SIMD bitplanes, `ByteSet`/`Lut16`, UTF-8, and scalar arithmetic), (2) `core::model` (`ValueSink<'a>` / `ValueCursor<'c>` narrow waist, co-located `Document` / `RecordBatch` / `Validator` / `TapeSlab`, and universal 15-format Quotient-Tree `xpath`), and (3) `core::wire` (sealed single-definition bidirectional `Wire<'a>` calculus). Never introduce a new `core/` file, public type/trait, or config field/variant without an approved proposal in [`docs/proposals/`](docs/proposals/README.md) proving `>= 2` live shipped format consumers and whole-crate SLOC conservation (`Delta <= 0`).
- **Proportional Two-Tier Format Complexity.** Regular streaming and binary format modules stay concise single-file specifications (`<= 280` production SLOC in `rust/flexser/src/formats/*.rs`), while irreducible context-sensitive wire grammars (`toml`, `xml`, `yaml`) live honestly in bounded role modules under `rust/flexser/src/formats/<fmt>/` (`<= 380` production SLOC per file) with zero leaked optimization plumbing (`RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, `hash_key_bytes`, or SIMD masks).
- **Domain Naming & Zero Legacy Code.** Never add `fast` / `Fast` prefixes or suffixes to identifiers, and never leave dead code, parallel shims, or benchmark-shape branches in the tree.

## Verification before committing

Run mechanical governance, formatting, strict lints, tests, differential oracles, and paired benchmarks from the repository root:

```sh
bun run --silent tools check
cargo fmt --all -- --check
cargo clippy --workspace --all-targets -- -D warnings
cargo test --workspace
cargo build --release --workspace
./target/release/flexser-bench-worker
python3 conformance/check_against_oracles.py target/release/flexser_conformance
bun run --silent tools code origin/main --text
```

Use Conventional Commits (`<= 64`-character title, single scope) with DCO sign-off (`git commit -s`).
