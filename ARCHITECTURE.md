# Flexser Core Engine Architecture

Flexser separates **physical data-movement and structural mechanisms** (`include/flexser/core/`, `src/core/`) from **thin wire-grammar specifications** (`include/flexser/formats/`, `include/flexser/xml/`).

Every performance primitive—SIMD/SWAR scanning, UTF-8 DFA validation, escape decoding, Clinger/Eisel-Lemire float parsing, 16-byte flat DOM tape construction, compile-time wire-key framing, and optimistic type-prior register struct decoding—has **one authoritative owner in `core/`**. Format headers declare syntax parameters and framing bytes; they never duplicate core algorithms or carry benchmark-specific shape branches.

## Core Vocabulary

| Concept | Authority | Responsibility |
|---|---|---|
| `TextCursor` / `ByteCursor` | `core/dsl.hpp` | Bounds-checked and 64-byte safe-zone cursor state, recursion depth guard, and byte-accurate `Error` reporting. |
| `TriviaSpec` / `QuoteSpec` / `NumSpec` | `core/dsl.hpp` | Constexpr lexical policies parameterizing `dsl::skip_trivia`, `dsl::scan_quoted`, and `dsl::scan_number`. |
| `escape::*` | `core/escape.hpp` | Single authority for hex nibbles, UTF-16 surrogate pairs, UTF-8 scalar encoding, and `EscapeFlags`-parameterized backslash decoding. |
| `num::*` | `core/numbers.hpp` | SWAR integer folding (`parse_decimal_i64`), strict integer/float parsers, and radix-100 / Dragonbox-style Shortest serializers. |
| `ScopedValueSink` | `core/dialect.hpp` | Polymorphic structural visitor unifying `ValidateSink`, `TapeValueSink` (`Document` DOM), `DirectSink<T>` (zero-tape C++20 reflection), and `TranscodeSink<Emitter>`. |
| `PreFormattedKeys<T, KeyFrameSpec>` | `core/struct_writer.hpp` | Compile-time `consteval` wire-key framing across delimiter-quoted (`"k":`), bare identifier (`k:`), length-colon (`4:spam`), and binary tag-length (`\xa4spam`) encodings. |
| `dialect::fast` | `core/dialect.hpp` | Optimistic static type-prior (`Sink::target_type`) register-cursor struct decoder with 1-instruction wire-key guard and 3-strike (`kMaxSpeculationMisses = 3`) deoptimization back to general `ScopedValueSink`. |
| `BraceDialect<Spec>` & `BraceEmitterBase` | `core/brace_engine.hpp`, `src/core/brace_runtime.cpp` | Shared delimited-tree engine powering RFC 8259 JSON, ECMA-51 JSON5, and Hjson (including `WireShapeCache` with 3-strike miss deopt for untyped DOM arrays). |
| `CoreStagingTree` | `core/staging.hpp` | Arena-backed staging tree for formats whose wire syntax permits reopened sections or dotted-path merging (`toml`, `ini`, `gitconfig`). |
| `FLEXSER_DEFINE_*_API` | `core/facade.hpp` | Single authority for format namespace entry points (`validate`, `parse`, `parse_into`, `Parser`, rvalue `std::string&&` lifetime guards, `read_direct`, `to_string`, `write_string`). |

## Knowledge-Ownership Matrix

| Rule or Optimization | Single Owner | Consumers |
|---|---|---|
| Google Highway runtime dispatch (`HWY_DYNAMIC_DISPATCH`) | `src/*.cpp` only | `core_runtime.cpp`, `brace_runtime.cpp`, `xml.cpp`, `yaml.cpp`, `toml.cpp`, `csv_simd.cpp` (never leaked into `include/`) |
| Quoted string SWAR + SIMD scan & unescape | `core/dsl.hpp` + `src/core/core_runtime.cpp` | `BraceDialect` (`json`, `json5`, `hjson`), `toml`, `yaml` |
| Escape & UTF-16 surrogate decoding | `core/escape.hpp` | `core_runtime.cpp`, `brace_engine.hpp`, `properties`, `env`, `ini` |
| SWAR decimal `int64_t` parsing | `num::parse_decimal_i64` (`core/numbers.hpp`) | `BraceDialect`, `yaml`, `toml`, `gitconfig`, `csv` |
| Optimistic register struct decoding | `dialect::fast::try_decode_struct_reg` (`core/dialect.hpp`) | `BraceDialect` (`json`, `json5`, `hjson`), `MsgPackDialect`, `BencodeDialect` |
| Compile-time sorted / unsorted single-reservation struct emission | `dialect::emit_reflected` (`core/dialect.hpp`) | `JsonEmitter`, `Json5Emitter`, `HjsonEmitter`, `MsgPackEmitter`, `BencodeEmitter` |
| Temporary `std::string&&` dangling-view prevention | `detail::parse_owned_with` + `forbid_views` (`core/document.hpp`, `core/facade.hpp`) | All 14 text/binary format facades and root `flexser::from_*` entry points |

## Architectural Invariants

1. **Zero Public SIMD Header Leakage**: No header under `include/` may `#include <hwy/highway.h>`. Downstream targets compile against standard C++20 headers and link `flexser::flexser`.
2. **Optimistic Priors Must Always Guard and Deoptimize**: Static C++ target types (`Sink::target_type`) and learned DOM shapes (`WireShapeCache`) act strictly as optimistic priors. Every entry verifies exact wire key framing + delimiter/tag bytes before touching payload bytes, and aborts speculation after 3 mismatches (`kMaxSpeculationMisses = 3`) to avoid repeated check-and-rollback thrashing on polymorphic or schema-drifted inputs.
3. **Zero Benchmark-Specific Shape Branches**: Core loops iterate uniformly over `0..N-1` (for `consteval` reflected field packs or dynamic `WireShape::count`) and arbitrary inner array lengths. Hardcoding `count == 2/4/5/6` unrolls is prohibited.
4. **Proportional Format Binding Size**: A format header in `include/flexser/formats/` expresses only wire-level lexical/framing differences. Any optimization exceeding ~50 lines belongs in `core/`.
5. **Every Format Header Is Live and Tested**: Every header under `include/flexser/formats/` is included by `include/flexser/flexser.hpp` and covered by unit, rvalue-lifetime, roundtrip, and malformed-input tests under Release and ASan+UBSan.
