# Flexser

Flexser is a compiled C++20 multi-dialect parsing, serialization, and columnar bridge engine (`libflexser.a`) covering text/config formats (**XML 1.0 + XPath**, **RFC 8259 JSON**, **TOML v1.0.0**, **YAML 1.2.2**, **INI**, **dotenv**, **BEP-0003 Bencode**), row-oriented binary (**MessagePack**), and zero-copy columnar data (**Apache Arrow C Data Interface**).

Public headers live under `<flexser/flexser.hpp>` with **zero `<hwy/highway.h>` leakage** — all wide Google Highway SIMD scanners (`NEON_BF16` / `AVX3_SPR` / `RVV`) and heavy state machines are compiled once inside `flexser::flexser` (`STATIC`), keeping downstream C++20 translation units fast (`~412 ms` at `-O2`, a **5.77x** compile-time reduction over the prior header-only layout) with zero external C parser or `libarrow` dependencies.

```cpp
#include <flexser/flexser.hpp>

struct Endpoint {
    std::string_view host;
    uint16_t port = 8080;
    bool tls = true;
};

int main() {
    constexpr std::string_view input = R"({"host":"gateway","port":8443,"tls":true})";
    auto endpoint = flexser::from_json<Endpoint>(input);
    if (!endpoint) return 1;

    // Cross-dialect serialization & zero-copy binary round-trip
    const std::string mp = flexser::to_msgpack(*endpoint);
    auto from_mp = flexser::from_msgpack<Endpoint>(mp);
    if (!from_mp || from_mp->port != 8443) return 1;

    // Zero-dependency Apache Arrow C Data Interface (`ArrowSchema` + `ArrowArray`)
    std::vector<Endpoint> cluster{*endpoint, *from_mp};
    flexser::arrow::ScopedArrowSchema schema;
    flexser::arrow::ScopedArrowArray array;
    flexser::to_arrow(cluster, schema.get(), array.get());
    auto view = flexser::arrow::import_view_from_c<Endpoint>(schema.ref(), array.ref());
    return (view && view->column_span<1>()[0] == 8443) ? 0 : 1;
}
```

## Ownership, Polymorphic Sinks, and Zero-Copy Lifetimes

`Document` owns a heap-pinned `DocumentStorage` (16-byte flat preorder `TapeNode` array + `StringArena`). Moving a `Document` preserves all existing `Node` and range handles; destroying or overwriting it invalidates them. Keep borrowed input alive and unchanged while any node or borrowed view (`std::string_view`, `std::span<const std::byte>`) references it, or pass an rvalue `std::string&&` for owned DOM parsing.

Dialects built on `<flexser/core/dialect.hpp>` share a single deterministic grammar parameterized over `ScopedValueSink`:
- **`ValidateSink`**: zero-allocation syntax & structural validation.
- **`TapeValueSink`**: emits Flexser's 16-byte `Document` tape.
- **`DirectSink<T>`**: zero-intermediate-tree single-pass C++20 aggregate/container decoding (`from_json`, `from_toml`, `from_yaml`, `from_bencode`, `from_msgpack`), borrowing unescaped strings/bytes directly from the input and rejecting unbuffered escapes or rvalue inputs (`forbid_views = true`) with `ErrorCode::UnbufferedEscapeInView`.
- **`TranscodeSink<Emitter>`**: L1-streaming dialect-to-dialect transcoding (`flexser::dialect::transcode<SrcDialect, DstEmitter>`) without materializing a DOM.

## Dialect & Columnar Coverage

- **XML 1.0 + XPath**: strict W3C XML 1.0 + internal DTD processor by default, bounded entity-expansion budget, external entities unloaded, Pull/Stream incremental parsers, and compiled XPath queries.
- **JSON (RFC 8259)**: 64-byte Highway structural stage-1 indexing + iterative DOM/direct cursor and Eisel–Lemire float conversion.
- **TOML (v1.0.0)** & **YAML (1.2.2 Core Schema + `<<`)**: zero-intermediate-tree `DirectSink<T>` fast paths on clean streaming tables/blocks with automatic fallback to `CoreStagingTree` and `YamlGraphEngine` for dotted merges, anchors/aliases, and multiline scalars.
- **INI** ([inih](https://github.com/benhoyt/inih) dialect + dotted sections) & **dotenv** ([dotenvy](https://github.com/allan2/dotenvy) grammar).
- **Bencode ([BEP-0003](https://www.bittorrent.org/beps/bep_0003.html))**: canonical integer validation (rejecting `-0` and leading zeros), strict lexicographical dictionary key enforcement, and compile-time sorted struct field emission.
- **MessagePack ([Specification](https://msgpack.org/))**: complete wire tag coverage (`fixint`, `uint`/`int`, `float32`/`64`, `str`, `bin`, `array`, `map`, `ext`) with zero-copy `std::string_view` / `std::span<const std::byte>`, `O(1)` wire skipping on unknown struct fields, and compile-time `FlatMsgPackLayout<T>` 8-byte word key matching.
- **Apache Arrow ([C Data Interface](https://arrow.apache.org/docs/format/CDataInterface.html))**: ABI-stable `ArrowSchema` + `ArrowArray` (`+s` struct batch) with zero `libarrow` dependency — supports `O(1)` zero-copy `RecordBatch<T>` export, `O(1)` `RecordBatchView<T>` zero-copy `column_span<Col>()` / `string_at<Col>()` import, and vectorized AoS `std::vector<T>` scatter/gather.

## Build and Verify

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/flexser_bench 150
```

Enable `-DFLEXSER_BENCH_PEERS=ON` to benchmark against installed [pugixml](https://pugixml.org/), [simdjson](https://simdjson.org/), [yyjson](https://github.com/ibireme/yyjson), and [toml++](https://marzer.github.io/tomlplusplus/). See [ARCHITECTURE.md](ARCHITECTURE.md) for module boundaries and internal design.
