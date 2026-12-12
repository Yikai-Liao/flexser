# Flexser Core Engine Reference

Flexser strictly separates **physical data-movement and structural mechanisms** (`cpp/include/flexser/core/`, `cpp/src/core/`) from **thin wire-grammar bindings** (`cpp/include/flexser/formats/`, `cpp/src/formats/`).

```text
cpp/
├── CMakeLists.txt           # Builds flexser::flexser (STATIC) and CTest / conformance targets
├── AGENTS.md                # C++20 implementation, Highway SIMD isolation, and sanitizer rules
├── include/flexser/
│   ├── flexser.hpp          # Unified multi-format & columnar public umbrella
│   ├── core/                # All SIMD/SWAR, cursor, sink, reflection, and structural engines
│   └── formats/             # 15 thin declarative format bindings (zero standalone format folders)
├── src/
│   ├── core/                # Sole owner of Google Highway SIMD kernels & compiled fast-tape runtimes
│   └── formats/             # Only irreducible non-streaming grammar resolvers (toml.cpp, xml.cpp, yaml.cpp)
└── tests/                   # Unit, red-team regression, v1 regression, and dialect/Arrow suites
```

Every performance primitive—64-byte Google Highway SIMD scanning, 8-byte SWAR safe-zone parsing, Shift-Table UTF-8 DFA validation, escape decoding, Clinger/Eisel-Lemire float parsing, 16-byte flat DOM tape construction, compile-time wire-key framing, and optimistic type-prior register struct decoding—has **one authoritative owner in `core/`**.

## Core structural engines

| Core Engine | Authority | Downstream Format Bindings |
|---|---|---|
| **Delimited-Tree Engine** (`BraceDialect<Spec>`, `BraceEmitterBase`, `WireShapeCache`) | `cpp/include/flexser/core/brace_engine.hpp`, `cpp/include/flexser/core/shape_cache.hpp`, `cpp/src/core/brace_runtime.cpp` | `formats/json.hpp`, `formats/json5.hpp`, `formats/hjson.hpp` |
| **Block & Sectioned-DAG Primitives** (`ScopeKeyGuard`, `RawTapeEmitter`, `try_decode_flat_struct_scope`, `try_drain_shaped_struct_seq`, `try_drain_keyed_struct_map`) | `cpp/include/flexser/core/block_engine.hpp`, `cpp/include/flexser/core/shape_cache.hpp`, `cpp/src/core/block_runtime.cpp` | `formats/toml.hpp` (+ `cpp/src/formats/toml.cpp`), `formats/yaml.hpp` (+ `cpp/src/formats/yaml.cpp`) |
| **Line / Section / Stanza Engine** (`FlatLineKvDialect<Spec>`, `SectionKvDialect<Spec>`, `StanzaKvDialect<Spec>`) | `cpp/include/flexser/core/line_engine.hpp`, `cpp/src/core/line_runtime.cpp` | `formats/ini.hpp`, `formats/env.hpp`, `formats/properties.hpp`, `formats/gitconfig.hpp`, `formats/deb822.hpp` |
| **Tabular Row/Cell Engine** (`TabularDialect<Spec>`, `TabularEmitter`) | `cpp/include/flexser/core/tabular_engine.hpp`, `cpp/include/flexser/core/simd_scan.hpp` | `formats/csv.hpp` |
| **Binary TLV & Netstring Engine** (`DelimitedTlvDialect<Spec>`, `BinaryTagDialect<Spec>`, `ByteCursor`) | `cpp/include/flexser/core/tlv_engine.hpp`, `cpp/include/flexser/core/dsl.hpp` | `formats/msgpack.hpp`, `formats/bencode.hpp` |
| **Tag/Attribute Markup & XPath Engine** (`core::markup`, `core::xpath`) | `cpp/include/flexser/core/markup_engine.hpp`, `cpp/include/flexser/core/xpath.hpp`, `cpp/src/core/markup_runtime.cpp`, `cpp/src/core/xpath.cpp` | `formats/xml.hpp` (+ W3C §5.1 DTD & encoding fallback in `cpp/src/formats/xml.cpp`) |
| **SoA Columnar Engine** (`RecordBatch<T>`, `RecordBatchView<T>`) | `cpp/include/flexser/core/columnar.hpp` | `formats/arrow.hpp` (Apache Arrow C Data Interface `ArrowSchema`/`ArrowArray`) |

## Shared cross-engine mechanisms

| Mechanism | Single Owner | Shared Across |
|---|---|---|
| Google Highway vector kernels (`simd_hwy_internal.hpp`) | `cpp/src/core/*.cpp` **only** | `core_runtime.cpp`, `brace_runtime.cpp`, `block_runtime.cpp`, `markup_runtime.cpp` (never included in `cpp/include/` or `cpp/src/formats/`) |
| `ScopedValueSink` (`ValidateSink`, `TapeValueSink`, `DirectSink<T>`, `TranscodeSink<Emitter>`) | `cpp/include/flexser/core/dialect.hpp` | All text and binary dialects |
| `PreFormattedKeys<T, KeyFrameSpec>` | `cpp/include/flexser/core/struct_writer.hpp` | Delimiter-quoted (`"k":`), bare (`k:`), netstring (`4:spam`), and binary `fixstr` (`\xa4spam`) key matching & emission |
| `dialect::fast` (`try_decode_struct_reg`, `decode_struct_seq`) | `cpp/include/flexser/core/dialect.hpp` | Optimistic static type-prior register decoding + 3-strike (`kMaxSpeculationMisses = 3`) deopt across `json`, `json5`, `hjson`, `msgpack`, `bencode` |
| Single-cursor batch struct/sequence emission (`emit_reflected`) | `cpp/include/flexser/core/dialect.hpp` | `json`, `json5`, `hjson`, `msgpack`, `bencode` |
| `ScopeKeyGuard` (4-slot 64-bit SWAR key dedup + lazy hash promotion) | `cpp/include/flexser/core/block_engine.hpp` | Sectioned-table and indented-block streaming & fast-tape engines (`toml`, `yaml`) |
| `escape::*` & `num::*` | `cpp/include/flexser/core/escape.hpp`, `cpp/include/flexser/core/numbers.hpp` | All quoted-string unescapers, numeric scanners, and Dragonbox/radix-100 formatters |
| `FLEXSER_DEFINE_*_API` & rvalue `std::string&&` `forbid_views` guard | `cpp/include/flexser/core/facade.hpp`, `cpp/include/flexser/core/document.hpp` | All 15 format namespaces and root `flexser::*` entry points |

## Architectural invariants

1. **Strict SIMD Containment (`cpp/src/core/` Only)**: Neither `cpp/include/` nor `cpp/src/formats/` may `#include <hwy/highway.h>` or `simd_hwy_internal.hpp`. Public headers compile with zero Highway leakage, keeping downstream C++20 translation units fast (`~412 ms` at `-O2`) while wide `NEON_BF16` / `AVX3_SPR` / `RVV` scanners are compiled once into `libflexser.a`. Enforced mechanically by `strict-simd-containment` in [`policy.toml`](../../policy.toml).
2. **Single-Pass Local Deopt Without Whole-File Veto or Retry**: Optimistic priors (`dialect::fast`, `WireShapeCache`, and `core/shape_cache.hpp` scope combinators) verify exact wire framing at each container or item boundary and step locally into general grammar rules on complex items—never disqualifying a whole file via pre-scan and never rolling back with `out = T{}` to retry from byte 0.
3. **Strict `core/` vs `formats/` Purification & Mandatory 6-Law Proposal Gate**: `core/` owns only orthogonal data-plane (`core::prim`), semantic/storage & universal 15-format Quotient-Tree `Document` query (`core::model`, including `core::model::xpath`), and sealed bidirectional grammar/topology (`core::wire`) primitives—never single-format wire parsers, disguised 1-format "meta-engine" silos, or single-format policy enums; conversely, `formats/` adapters expose zero leaked fast-path or optimization-plumbing hooks (`kIsStructScope`, `RuntimeStructShape`, `try_open_struct_reg`, `parse_fast_`, `RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, `hash_key_bytes`) and zero byte-by-byte payload loops. Any `core/` primitive addition or `Spec` field extension requires an approved proposal under [`docs/proposals/`](../proposals/README.md) proving `>= 2` live shipped format consumers (zero hypothetical future-format excuses) and whole-crate SLOC conservation before modifying `core/` or `policy.toml`.
4. **Zero Benchmark-Overfitted Shape Branches**: Core loops operate uniformly across arbitrary struct arities (using `consteval` index packs or general 2-way pipelined loops) and arbitrary container lengths.
5. **Two-Tier Grammar-Entropy Binding Complexity**: Regular streaming and binary formats live as concise single-file bindings (`<= 260` production SLOC in `cpp/include/flexser/formats/`, `<= 280` in `rust/flexser/src/formats/`); formats with irreducible context-sensitive grammars (`toml`, `xml`, `yaml`) live honestly in companion `.cpp` units (`cpp/src/formats/`) or allowlisted role modules (`rust/flexser/src/formats/{toml,xml,yaml}/*.rs`, `<= 380` production SLOC per file) rather than bloating `core/`. Enforced mechanically in [`policy.toml`](../../policy.toml).
6. **Complete Test & Sanitizer Coverage**: Every format header in `cpp/include/flexser/formats/` is wired into `cpp/include/flexser/flexser.hpp` and verified under Release, external conformance (`flexser_conformance`), and ASan+UBSan.

## Core Engine SLOC accounting

Foundry tracks handwritten **Core Engine Production SLOC** separately from the thin format adapters in `cpp/include/flexser/formats/` and `cpp/src/formats/` (see `[code.languages.cpp]` in [`policy.toml`](../../policy.toml)):

- `headers`: `cpp/include/flexser/core/**/*.hpp`
- `runtime_simd`: `core_runtime.cpp`, `brace_runtime.cpp`, `block_runtime.cpp`, `line_runtime.cpp`, and `simd_hwy_internal.hpp`
- `xpath_and_markup`: `markup_runtime.cpp` and `xpath.cpp`

This keeps Core Engine size directly comparable across languages when the planned Rust core (`rust/flexser/`) lands.
