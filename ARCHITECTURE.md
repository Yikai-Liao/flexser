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
| **Delimited-Tree Engine** (`BraceDialect<Spec>`, `BraceEmitterBase`, `WireShapeCache`) | `core/brace_engine.hpp`, `src/core/brace_runtime.cpp` | `formats/json.hpp`, `formats/json5.hpp`, `formats/hjson.hpp` |
| **Block & Sectioned-Table Engine** (`SectionedTableDialect`, `IndentedBlockDialect`, `ScopeKeyGuard`, `RawTapeEmitter`) | `core/block_engine.hpp`, `src/core/block_runtime.cpp` | `formats/toml.hpp` (+ `src/formats/toml.cpp`), `formats/yaml.hpp` (+ `src/formats/yaml.cpp`) |
| **Line / Section / Stanza Engine** (`LineDialect<Spec>`, `LineEmitter<Spec>`) | `core/line_engine.hpp`, `src/core/line_runtime.cpp` | `formats/ini.hpp`, `formats/env.hpp`, `formats/properties.hpp`, `formats/gitconfig.hpp`, `formats/deb822.hpp` |
| **Tabular Row/Cell Engine** (`TabularDialect<Spec>`, `TabularEmitter`) | `core/tabular_engine.hpp`, `core/simd_scan.hpp` | `formats/csv.hpp` |
| **Binary TLV & Netstring Engine** (`core::tlv`, `ByteCursor`) | `core/tlv_engine.hpp`, `core/dsl.hpp` | `formats/msgpack.hpp`, `formats/bencode.hpp` |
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
2. **Optimistic Priors Always Guard and Deoptimize**: Both compile-time `Sink::target_type` priors (`dialect::fast`) and runtime DOM inline caches (`WireShapeCache`) verify exact wire framing bytes on entry and disable speculation after 3 mismatches (`kMaxSpeculationMisses = 3`) to prevent rollback thrashing on heterogeneous inputs.
3. **Zero Benchmark-Overfitted Shape Branches**: Core loops operate uniformly across arbitrary struct arities (using `consteval` index packs or general 2-way pipelined loops) and arbitrary container lengths.
4. **Monotonic Binding Complexity**: Simple regular formats live purely as `~50–250` line declarative headers in `include/flexser/formats/`; only formats with specification-mandated graph/DTD/reopened-tree state (`toml`, `xml`, `yaml`) carry companion `.cpp` resolvers in `src/formats/`.
5. **Complete Test & Sanitizer Coverage**: Every format header in `include/flexser/formats/` is wired into `include/flexser/flexser.hpp` and verified under Release, external conformance (`flexser_conformance`), and ASan+UBSan.
