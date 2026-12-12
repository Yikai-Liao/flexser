# Flexser Core Engine Reference

Flexser is a pure Safe Rust workspace centered on `rust/flexser/`, separating **shared physical data-movement and DOM/columnar mechanisms** (`rust/flexser/src/core/`) from **declarative format facades** (`rust/flexser/src/formats/`) and isolating C ABI `unsafe` strictly inside `rust/flexser/src/arrow_ffi.rs` and `rust/flexser/src/formats/arrow.rs`.

```text
rust/flexser/
├── Cargo.toml               # Shipped crate (sole dependency: fearless_simd = "1.3")
├── src/
│   ├── lib.rs               # Unified format-dispatch umbrella (parse, parse_into, validate)
│   ├── arrow_ffi.rs         # Sole C ABI unsafe boundary (ArrowSchema / ArrowArray +s export/import)
│   ├── core/                # #[forbid(unsafe_code)] DOM tape, columnar buffers, fearless_simd, XPath & engines
│   ├── formats/             # 15 #[forbid(unsafe_code)] wire-format facades + arrow.rs columnar facade
│   └── bin/
│       └── flexser_conformance.rs  # Differential conformance CLI invoked by conformance/*.py
└── tests/                   # Polyglot parity, JSON5/Hjson, TOML/YAML, line/tabular, and XPath suites
```

> **Active 4-Stratum Migration (`Proposal 0001`):** The sections below document the **currently implemented** modules on `HEAD`. The ratified target architecture replacing the seven `core/*_engine.rs` modules with `core::prim` -> `core::model` (including universal 15-format Quotient-Tree `xpath`) -> `core::wire` -> single-definition `formats/*` is specified in [`docs/proposals/0001-rust-core-meta-primitives.md`](../proposals/0001-rust-core-meta-primitives.md).

## Current `core/` modules (`HEAD`)

| Module | Current Responsibility | Downstream Format Facades |
|---|---|---|
| `core/prim/` (`bit64`, `scan`, `utf8`, `num`, `pack`) | Stratum 1 (`pub(super)` inside `core/`): domain-blind `GF(2)^64` parity/odd-follower algebra, `ByteSet` / `Lut16` / `BytePlan4` behind leaf-kernel `fearless_simd` dispatch, RFC 3629 `Utf8Stream` & hex codecs, radix/float/Hinnant calendar math, and endian slice readers | All `core/` parsers, validators, and serializers (`M = 1` SIMD monomorphization outside `core::prim`) |
| `core/model/` (`mod`, `tape`, `columnar`, `validate`, `sink`, `cursor`) + `core/error.rs` | Stratum 2 narrow waist (`ValueSink<'a>`, `ValueCursor<'c>`, 128B `CoalescedChunks`, `PathStream` + `PathPolicy`) and co-located physical targets (16-byte `TapeNode` `Document<'a>`, `DocBuilder`, 256-level 0-heap `Validator`, `'static` `TapeSlab`, iterative zero-per-container-`Vec` `DocCursor`, and Arrow `StructBatch` / `RecordBatchView<'a>`) | All 15 byte-wire formats + `formats/arrow.rs` + `arrow_ffi.rs` |
| `core/model/xpath.rs` | Universal 15-format Quotient-Tree compiled read-only XPath evaluator (`CompiledXPath`, `XPathHit`, `xpath`, `xpath_count`) over `Document<'a>` (`Element`, `Object`, named-array carrier `Array`) | All 15 DOM-producing formats via root `flexser::*` and `formats/xml.rs` |
| `core/brace_engine.rs` | Delimited brace/bracket and newline-record parsing, validation, and JSON emission | `formats/json.rs`, `formats/json5.rs`, `formats/hjson.rs`, `formats/ndjson.rs` |
| `core/line_engine.rs` | Key-value line, section, and stanza parsing, validation, and emission | `formats/ini.rs`, `formats/env.rs`, `formats/properties.rs`, `formats/gitconfig.rs`, `formats/deb822.rs` |
| `core/tabular_engine.rs` | RFC 4180 CSV row/cell parsing, validation, and emission | `formats/csv.rs` |
| `core/tlv_engine.rs` | Binary MessagePack tag and canonical BEP-0003 Bencode parsing, validation, and emission | `formats/msgpack.rs`, `formats/bencode.rs` |
| `core/markup_engine.rs` | Strict W3C XML 1.0 Fifth Edition well-formedness validation, DOM parsing, and canonical serialization | `formats/xml.rs` |
| `core/toml_engine.rs` | TOML v1.0.0 table/inline-table/temporal validation, DOM parsing, and emission | `formats/toml.rs` |
| `core/yaml_engine.rs` | YAML 1.2.2 Core Schema (`<<` merge keys, anchors/aliases, block scalars) validation, DOM parsing, and emission | `formats/yaml.rs` |

## Architectural invariants

1. **Memory-Safe Core & Wire Formats (`#[forbid(unsafe_code)]`)**: `rust/flexser/src/core/` and all 15 byte-wire modules in `rust/flexser/src/formats/` forbid `unsafe` at both the Rust compiler level and via `zero-unsafe-core-and-wire-formats` in [`policy.toml`](../../policy.toml). Raw pointer operations exist exclusively in `src/arrow_ffi.rs` and `src/formats/arrow.rs` to satisfy the external Apache Arrow C Data Interface ABI.
2. **Strict `fearless_simd` Containment (`core/prim/` Only) & Sole Dependency**: No file outside `rust/flexser/src/core/prim/` may reference `fearless_simd`, `core::arch`, or `std::arch` (`strict-rust-simd-containment` in `policy.toml`), keeping all higher strata and format modules at `M = 1` SIMD monomorphization, and `rust/flexser/Cargo.toml` carries `fearless_simd` as its sole external crate (`flexser-sole-dependency`).
3. **Strict `core/` vs `formats/` Purification & Mandatory 6-Law Proposal Gate**: `formats/` modules must expose zero low-level optimization plumbing (`RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, `hash_key_bytes`, or SIMD bitmasks, enforced by `rust-formats-zero-perf-plumbing`). Any new `core/` primitive or `Spec` extension requires an approved proposal under [`docs/proposals/`](../proposals/README.md) proving `>= 2` live shipped format consumers and whole-crate SLOC conservation (`Delta <= 0`).
4. **Two-Tier Grammar-Entropy Complexity Budgets**: Regular streaming and binary formats live as concise single-file modules (`<= 280` production SLOC in `rust/flexser/src/formats/*.rs`); context-sensitive wire grammars (`toml`, `xml`, `yaml`) may split into allowlisted role modules under `rust/flexser/src/formats/{toml,xml,yaml}/*.rs` (`<= 380` production SLOC per file) rather than placing single-format engines inside `core/`.

## Core Engine SLOC accounting

Foundry tracks handwritten **Core Engine Production SLOC** across `rust/flexser/src/core/**/*.rs` (`[code]` and `[code.languages.rust]` in [`policy.toml`](../../policy.toml)), grouped on `HEAD` into:

- `prim`: `core/prim/{mod,bit64,scan,utf8,num,pack}.rs` (Stratum 1 domain-blind hardware & scalar algebra)
- `model`: `mod.rs`, `error.rs`, and `core/model/{mod,tape,columnar,validate,sink,cursor,xpath}.rs` (Stratum 2 narrow waist & co-located targets)
- `simd_and_engines`: the seven legacy `*_engine.rs` modules scheduled for retirement under [`Proposal 0001`](../proposals/0001-rust-core-meta-primitives.md)
