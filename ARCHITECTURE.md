# Flexser Architecture

## 1. Compiled Core Library (`libflexser.a`) & Zero-Highway Public Headers

Flexser separates heavy SIMD lexing and non-template state machines from lightweight C++20 reflection templates:

- **Private Compiled Core (`src/`)**: `src/core/core_runtime.cpp`, `src/formats/{json,toml,yaml,config}.cpp`, and `src/xml/{xml,xpath}.cpp` encapsulate `<hwy/highway.h>` (`src/core/simd_hwy_internal.hpp`), the 651-entry 192-bit Eisel–Lemire power-of-5 table, UTF-8 shift-DFA + SIMD validator, `CoreStagingTree`, `FastKeyDedupTable`, XML 1.0 + DTD parser, compiled XPath engine, TOML 1.0 engine, and YAML 1.2.2 Core Schema engines.
- **Thin Public Headers (`include/flexser/`)**: `0` inclusions of `<hwy/highway.h>`. Short delimiters and keys resolve inline via register-resident 32-byte SWAR (`simd::find_byte_fast`, `simd::is_ident_fast`), calling compiled 64-byte Highway kernels only on wide buffers. Downstream `#include <flexser/flexser.hpp>` TUs compile in `~412 ms` (`5.77x` faster than the prior header-only layout) without needing Highway's include path.

## 2. Deterministic Dialect & `ScopedValueSink` Engine (`core/dialect.hpp`)

Inspired by [lexy](https://lexy.foonathan.net/)'s separation of deterministic LL(1)/peek dispatch (`branch >> sequence`) from semantic value sinks, every dialect grammar drives any `ScopedValueSink` without duplicating format rules:

1. **Input Cursors**: `TextCursor` (ASCII/UTF-8 text + 32B SWAR / 64B Highway delimiter escape hatches + canonical netstring/integer scanners) and `ByteCursor` (bounds-checked unaligned big/little-endian binary tag & length-prefixed payload slicing).
2. **Polymorphic Sinks**:
   - `ValidateSink`: zero-allocation structural validation.
   - `TapeValueSink`: writes preorder 16-byte `TapeNode` records into `DocumentStorage`.
   - `DirectSink<T>`: writes directly into C++20 reflected aggregates, sequences (in-place `emplace_back` capacity reuse), maps (`try_emplace`), `std::optional`, and zero-copy views (`std::string_view`, `std::span<const std::byte>`) with speculative field-order matching + `CompileTimeKeyMap<T>` fallback and dialect-provided `skip_fn` on unknown keys.
   - `TranscodeSink<Emitter>`: L1-streaming dialect-to-dialect transcoder (`dialect::transcode<Src, Dst>`), automatically buffering/sorting object keys only when `Dst::kSortObjectKeys` (e.g., Bencode) or `Dst::kNeedsExactContainerCount` (e.g., MessagePack) requires it.
3. **Unified Reflection Serializer (`emit_reflected<Emitter>`)**: One C++20 aggregate/container walker drives JSON, Bencode (with `consteval` lexicographical field-name permutation), and MessagePack emitters.

## 3. Dialect & Columnar Paths

| Format | Syntax & Fast Path | Semantic Output |
| --- | --- | --- |
| **JSON** | Compiled 64B Highway structural Stage-1 index (`json.cpp`) + iterative cursor (`json_reader.hpp`). | 16B `Document` tape (`json.cpp`) or zero-tape `json_direct.hpp` + single-reservation struct writer. |
| **XML + XPath** | Compiled strict XML 1.0 + internal DTD lexer/DOM (`xml.cpp`), streaming Pull/Chunk parsers, and compiled XPath (`xpath.cpp`). | Shared 16B `Document` tape with packed 8B attribute prefix matching. |
| **TOML 1.0** | Compiled 64B Highway config pre-scanner + inline SWAR zero-tree `DirectSink<T>` fast path (`toml.hpp`); full dotted/inline/datetime grammar in `toml.cpp`. | Direct C++20 struct/map population or `CoreStagingTree` -> 16B `Document` tape. |
| **YAML 1.2.2** | Compiled 64B Highway block scanner (`yaml.cpp`) + zero-tape block `DirectSink<T>` fast path (`yaml.hpp`); full `%YAML`/flow/anchor/merge graph engine in `yaml.cpp`. | Direct C++20 struct/sequence population or 16B `Document` tape. |
| **INI / dotenv** | Compiled line/section scanner (`config.cpp`) and `dotenv` unescaper (`env.hpp`). | Direct struct decoding or `Document` tape. |
| **Bencode** | Deterministic `TextCursor` tag dispatch (`i..e`, `l..e`, `d..e`, `<len>:`) with strict canonical int & lexicographical key validation (`bencode.hpp`). | `ValidateSink`, `TapeValueSink`, `DirectSink<T>`, `TranscodeSink`, and `consteval`-sorted `BencodeEmitter`. |
| **MessagePack** | `ByteCursor` 1-byte tag jump table + `O(1)` unknown-subtree wire skipper + compile-time `FlatMsgPackLayout<T>` 8B word key matcher (`msgpack.hpp`). | Zero-copy `string_view` / `span<const std::byte>` typed decoding (`12.9 GB/s` on Apple M4) & single-reservation binary writer (`13.2 GB/s`). |
| **Apache Arrow** | Zero-dependency ABI-stable `ArrowSchema` + `ArrowArray` (`+s` struct batch, `arrow.hpp`). | `RecordBatch<T>` SoA storage + `O(1)` zero-copy `export_to_c`, `RecordBatchView<T>` (`3,700+ GB/s` `O(1)` bind), and vectorized `std::vector<T>` scatter/gather (`15.8 GB/s`). |
