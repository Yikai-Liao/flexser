# Rust Implementation Rules (`rust/flexser`)

Follow [`../AGENTS.md`](../AGENTS.md) and [`../conformance/semantics.md`](../conformance/semantics.md) first.

## Architectural Alignment with C++20

- **Single 16-Byte Zero-Copy `TapeNode`**: `TapeNode` (`#[repr(C, align(16))] { key_or_len: u32, meta: u32, val_or_end: u32, parent: u32 }`) and `OverflowSpan` match C++ `core/tape.hpp` bit-for-bit, storing one record per key-value pair and borrowing unescaped keys, strings, attributes, and numeric spans directly from `Document<'a>`'s `&'a [u8]` backing slice (`arena` is used strictly for escaped or normalized text).
- **Safe Core & Explicit FFI Containment**: `src/core/` enforces `#[forbid(unsafe_code)]` with portable `fearless_simd` kernels (`strict-rust-simd-containment` forbids `fearless_simd` imports outside `src/core/`). `unsafe` is permitted solely at the C ABI boundary in `src/arrow_ffi.rs` (`ArrowSchema` / `ArrowArray` C Data Interface callbacks), with explicit `// SAFETY:` proofs.
- **Format-Agnostic Meta-Language `core/` vs. Zero-Plumbing `formats/`**: `src/core/` owns only format-agnostic structural, staging, lexical, and SIMD primitives—never format-dedicated parsers (`yaml_engine`, `toml_engine`), format-named functions (`validate_yaml`, `parse_ini`), or dialect spec constants (`JSON5_SPEC`). Conversely, `src/formats/*.rs` (`<= 260` production SLOC) declares pure grammar specs without touching `fearless_simd`, `RawSpan`, `in_arena`, `OverflowSpan`, or hash-slot optimization plumbing. Extending or adding any `src/core/` meta-language primitive requires an approved proposal under [`../docs/proposals/`](../docs/proposals/README.md).
- **Domain Naming**: Never add meaningless `fast` / `Fast` prefixes or suffixes to types, modules, functions, constants, or variables; name identifiers by their representation, invariant, or domain role.
- **Verification**: Run `cargo fmt --all -- --check`, `cargo clippy --workspace --all-targets -- -D warnings`, `cargo test --workspace`, and `python3 conformance/check_against_oracles.py target/release/flexser_conformance` before opening any PR.
