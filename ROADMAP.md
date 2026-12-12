# Roadmap

This document tracks active architectural milestones for `flexser`. Current behavior belongs in the [user guide](docs/guide/getting-started.md), the [engine reference](docs/design/engine.md), and [format and engine semantics](conformance/semantics.md).

## Active milestones (`Proposal 0001 v6.1`)

Following the removal of the legacy C++20 implementation in favor of a pure Safe Rust codebase, work advances through the ratified 4-stratum architecture in [`docs/proposals/0001-rust-core-meta-primitives.md`](docs/proposals/0001-rust-core-meta-primitives.md):

1. **Stratum 1 — `core::prim` (`pub(super)` domain-blind hardware & scalar algebra):** Consolidate `bit64`, `scan` (`ByteSet`, `Lut16`, `BytePlan4` behind `OnceLock<PrimOps>` leaf-kernel `fearless_simd` dispatch), `utf8` (`Utf8Stream`), `num`, and `pack`, removing format-coupled helpers from `simd_scan.rs`.
2. **Stratum 2 — `core::model` (17-kind narrow waist & co-located targets):** Land `dyn`-compatible `ValueSink<'a>` and `ValueCursor<'c>` co-locating `Document<'a>`, 64-row L1 mini-batch `RecordBatch`, zero-heap `Validator`, and `'static` `TapeSlab` record-stream transcoding.
3. **Universal 15-format Quotient-Tree `core::model::xpath`:** Generalize compiled XPath from XML-only `Element` nodes to all 15 DOM formats (`Element` / `Object` / `Array`) via the transparent named-array carrier quotient (`is_carrier`) while preserving 100% W3C XML 1.0 XPath compatibility.
4. **Stratum 3 & 4 — Sealed `core::wire::Wire<'a>` & retirement of monolithic `*_engine.rs`:** Migrate all 15 byte-wire formats to single-definition `formats/*` specifications (`<= 280` SLOC for regular/binary formats; allowlisted `<= 380`-SLOC role modules for `toml`, `xml`, `yaml`), retiring all seven legacy `core/*_engine.rs` files and reducing `core/` below `2,600` production SLOC.
