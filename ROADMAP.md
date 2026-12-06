# Roadmap

This document tracks unfinished work and planned language implementations. Current behavior belongs in the [user guide](docs/guide/getting-started.md), the [engine reference](docs/design/engine.md), and [shared semantics](conformance/semantics.md).

## C++20 core (`cpp/`)

- **Expanded dialect & columnar coverage:** evaluate Arrow dictionary-encoded and nested list/map column views without introducing a `libarrow` dependency.
- **Core engine simplification:** keep shrinking `cpp/include/flexser/core/` and `cpp/src/core/` Production SLOC while maintaining or improving `yyjson` and `pugixml` anchor ratios on `compare peers`.
- **Formatter & clang-tidy CI lane:** adopt `.clang-format` and `.clang-tidy` checks cleanly across `cpp/` as existing code aligns with the naming and static-analysis rules in [`cpp/AGENTS.md`](cpp/AGENTS.md).

## Native Rust implementation (`rust/flexser/`, planned)

A native Rust implementation under `rust/flexser/` will mirror Flexser's core structural engines and pass the shared [`conformance/semantics.md`](conformance/semantics.md) contracts and Python oracle runners (`conformance/run_conformance.py`, `conformance/check_against_oracles.py`):

1. **Core engine & tape (`rust/flexser/src/core/`):** portable SIMD structural scanner, shift-table UTF-8 DFA, 16-byte preorder tape, and zero-copy `'de` streaming sink traits.
2. **Declarative format adapters (`rust/flexser/src/formats/`):** JSON, XML 1.0 + XPath, TOML 1.0, YAML 1.2.2, Bencode, MessagePack, line/tabular formats, and Arrow C Data Interface FFI.
3. **Shared conformance & benchmarks:** wire `conformance/rust/` to the existing Python conformance scripts, add `[code.languages.rust]` in `policy.toml`, and add a Rust benchmark worker under `bench/rust/`.

## Not planned

- **Runtime dependencies on external C parsers or `libarrow`:** Flexser stays self-contained above Google Highway (C++) or portable SIMD (Rust).
- **Per-format bespoke fast paths:** optimizations belong in shared `core/` primitives so every format benefits.
