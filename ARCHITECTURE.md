# Flexser Core Engine Architecture

Flexser strictly separates **physical data-movement and structural mechanisms** (`include/flexser/core/`, `src/core/`) from **thin wire-grammar bindings** (`include/flexser/formats/`, `src/formats/`).

```text
include/flexser/
├── flexser.hpp           # Unified multi-format & columnar public umbrella
├── core/                 # All SIMD/SWAR, cursor, sink, reflection, and structural engines
└── formats/              # 15 thin declarative format bindings (zero standalone format folders)
src/
├── core/                 # Sole owner of Google Highway SIMD kernels & compiled fast-tape runtimes
└── formats/              # Only irreducible non-streaming grammar resolvers (toml.cpp, xml.cpp, yaml.cpp)
```

Every performance primitive—64B Google Highway SIMD scanning, 8B SWAR safe-zone parsing, Shift-Table UTF-8 DFA validation, escape decoding, Clinger/Eisel-Lemire float parsing, 16-byte flat DOM tape construction, compile-time wire-key framing, and optimistic type-prior register struct decoding—has **one authoritative owner in `core/`**.

## Core Structural Engines

| Core Engine | Authority | Downstream Format Bindings |
|---|---|---|
| **Delimited-Tree Engine** (`BraceDialect<Spec>`, `BraceEmitterBase`, `WireShapeCache`) | `core/brace_engine.hpp`, `core/shape_cache.hpp`, `src/core/brace_runtime.cpp` | `formats/json.hpp`, `formats/json5.hpp`, `formats/hjson.hpp` |
| **Block & Sectioned-DAG Primitives** (`ScopeKeyGuard`, `RawTapeEmitter`, `try_decode_flat_struct_scope`, `try_drain_shaped_struct_seq`, `try_drain_keyed_struct_map`) | `core/block_engine.hpp`, `core/shape_cache.hpp`, `src/core/block_runtime.cpp` | `formats/toml.hpp` (+ `src/formats/toml.cpp`), `formats/yaml.hpp` (+ `src/formats/yaml.cpp`) |
| **Line / Section / Stanza Engine** (`FlatLineKvDialect<Spec>`, `SectionKvDialect<Spec>`, `StanzaKvDialect<Spec>`) | `core/line_engine.hpp`, `src/core/line_runtime.cpp` | `formats/ini.hpp`, `formats/env.hpp`, `formats/properties.hpp`, `formats/gitconfig.hpp`, `formats/deb822.hpp` |
| **Tabular Row/Cell Engine** (`TabularDialect<Spec>`, `TabularEmitter`) | `core/tabular_engine.hpp`, `core/simd_scan.hpp` | `formats/csv.hpp` |
| **Binary TLV & Netstring Engine** (`DelimitedTlvDialect<Spec>`, `BinaryTagDialect<Spec>`, `ByteCursor`) | `core/tlv_engine.hpp`, `core/dsl.hpp` | `formats/msgpack.hpp`, `formats/bencode.hpp` |
| **Tag/Attribute Markup & XPath Engine** (`core::markup`, `core::xpath`) | `core/markup_engine.hpp`, `core/xpath.hpp`, `src/core/markup_runtime.cpp`, `src/core/xpath.cpp` | `formats/xml.hpp` (+ W3C §5.1 DTD & encoding fallback in `src/formats/xml.cpp`) |
| **SoA Columnar Engine** (`RecordBatch<T>`, `RecordBatchView<T>`) | `core/columnar.hpp` | `formats/arrow.hpp` (Apache Arrow C Data Interface `ArrowSchema`/`ArrowArray`) |

## Shared Cross-Engine Mechanisms

| Mechanism | Single Owner | Shared Across |
|---|---|---|
| Google Highway vector kernels (`simd_hwy_internal.hpp`) | `src/core/*.cpp` **only** | `core_runtime.cpp`, `brace_runtime.cpp`, `block_runtime.cpp`, `markup_runtime.cpp` (never included in `include/` or `src/formats/`) |
| `ScopedValueSink` (`ValidateSink`, `TapeValueSink`, `DirectSink<T>`, `TranscodeSink<Emitter>`) | `core/dialect.hpp` | All text and binary dialects |
| `PreFormattedKeys<T, KeyFrameSpec>` | `core/struct_writer.hpp` | Delimiter-quoted (`"k":`), bare (`k:`), netstring (`4:spam`), and binary `fixstr` (`\xa4spam`) key matching & emission |
| `dialect::fast` (`try_decode_struct_reg`, `decode_struct_seq`) | `core/dialect.hpp` | Optimistic static type-prior register decoding + 3-strike (`kMaxSpeculationMisses = 3`) deopt across `json`, `json5`, `hjson`, `msgpack`, `bencode` |
| Single-cursor batch struct/sequence emission (`emit_reflected`) | `core/dialect.hpp` | `json`, `json5`, `hjson`, `msgpack`, `bencode` |
| `ScopeKeyGuard` (4-slot 64-bit SWAR key dedup + lazy hash promotion) | `core/block_engine.hpp` | Sectioned-table and indented-block streaming & fast-tape engines (`toml`, `yaml`) |
| `escape::*` & `num::*` | `core/escape.hpp`, `core/numbers.hpp` | All quoted-string unescapers, numeric scanners, and Dragonbox/radix-100 formatters |
| `FLEXSER_DEFINE_*_API` & rvalue `std::string&&` `forbid_views` guard | `core/facade.hpp`, `core/document.hpp` | All 15 format namespaces and root `flexser::*` entry points |

## Architectural Invariants

1. **Strict SIMD Containment (`src/core/` Only)**: Neither `include/` nor `src/formats/` may include `<hwy/highway.h>` or `simd_hwy_internal.hpp`.
2. **Single-Pass Local Deopt Without Whole-File Veto or Retry**: Optimistic priors (`dialect::fast`, `WireShapeCache`, and `core/shape_cache.hpp` scope combinators) verify exact wire framing at each container/item boundary and step locally into general grammar rules on complex items—never disqualifying a whole file via pre-scan and never rolling back with `out = T{}` to retry from byte 0.
3. **Strict `core/` vs `formats/` Purification**: `core/` contains zero format-specific state machines, keyword/temporal classifiers, or serializers; conversely, `include/flexser/formats/*.hpp` contains zero leaked internal fast-path hooks (`kIsStructScope`, `RuntimeStructShape`, `try_open_struct_reg`, `dialect::fast`).
4. **Zero Benchmark-Overfitted Shape Branches**: Core loops operate uniformly across arbitrary struct arities (using `consteval` index packs or general 2-way pipelined loops) and arbitrary container lengths.
5. **Monotonic Binding Complexity**: Simple regular formats live purely as `~50–250` line declarative headers in `include/flexser/formats/`; only formats with specification-mandated graph/DTD/reopened-tree state (`toml`, `xml`, `yaml`) carry companion `.cpp` resolvers in `src/formats/`.
6. **Complete Test & Sanitizer Coverage**: Every format header in `include/flexser/formats/` is wired into `include/flexser/flexser.hpp` and verified under Release, external conformance (`flexser_conformance`), and ASan+UBSan.
