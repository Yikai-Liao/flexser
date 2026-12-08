# Rust Implementation Rules (`rust/`)

Follow root [`AGENTS.md`](../AGENTS.md) and [`conformance/semantics.md`](../conformance/semantics.md).

- **Zero `unsafe` & zero proc-macro dependencies**: `rust/flexser` enforces `#![forbid(unsafe_code)]` and keeps `fearless_simd` strictly inside `src/core/simd_scan.rs`.
- **Single-pass zero-staging decoding**: `JsonCursor` decodes RFC 8259 JSON and streaming NDJSON with a caller-reused scratch buffer (`0` per-record heap allocations) and enforces `ErrorCode::UnbufferedEscapeInView` on borrowed view requests encountering escapes.
