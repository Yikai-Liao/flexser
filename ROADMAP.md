# Roadmap

This document tracks unfinished work and planned enhancements. Current behavior across C++20 (`cpp/`) and Safe Rust (`rust/flexser/`) belongs in the [user guide](docs/guide/getting-started.md), the [engine reference](docs/design/engine.md), and [shared semantics](conformance/semantics.md).

## C++20 core (`cpp/`)

- **Expanded dialect & columnar coverage:** evaluate Arrow dictionary-encoded and nested list/map column views without introducing a `libarrow` dependency.
- **Core engine simplification:** keep shrinking `cpp/include/flexser/core/` and `cpp/src/core/` Production SLOC while maintaining or improving `yyjson` and `pugixml` anchor ratios on `compare peers`.
- **Formatter & clang-tidy CI lane:** adopt `.clang-format` and `.clang-tidy` checks cleanly across `cpp/` as existing code aligns with the naming and static-analysis rules in [`cpp/AGENTS.md`](cpp/AGENTS.md).

## Safe Rust core (`rust/flexser/`)

With 17/17 `Format` parity, the 16-byte zero-copy `TapeNode` / `Document<'a>` tape, read-only compiled XPath 1.0, `ArrowSchema` / `ArrowArray` C Data Interface FFI, and `flexser_conformance` differential modes in place:

1. **Zero-intermediate-tree typed decoding (`DirectSink`):** add zero-copy `'de` typed struct/collection decoding and streaming dialect-to-dialect transcoding without materializing a DOM tape.
2. **Cross-language benchmark worker (`bench/rust/`):** add a native Rust benchmark worker alongside `bench/cpp/` for direct paired C++20 vs. Safe Rust throughput tracking.

## Not planned

- **Runtime dependencies on external C parsers or `libarrow`:** Flexser stays self-contained above Google Highway (C++) or portable SIMD (Rust).
- **Per-format bespoke fast paths:** optimizations belong in shared `core/` primitives so every format benefits.
