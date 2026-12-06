<h1 align="center">Flexser</h1>

<p align="center">
  <strong>One compiled multi-format parsing, serialization, and columnar bridge engine.</strong><br>
  Wide SIMD scanning, zero-staging typed decoding, and zero-dependency Arrow C Data Interface across 15 text, binary, and markup formats.
</p>

<p align="center">
  <a href="https://github.com/Yikai-Liao/flexser/actions/workflows/ci.yml"><img src="https://github.com/Yikai-Liao/flexser/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/Yikai-Liao/flexser/blob/main/LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-orange.svg" alt="C++20">
</p>

## Why Flexser

Applications that ingest configuration, structured telemetry, markup, and binary payloads usually pull in a stack of unrelated parsers, each with its own allocator, UTF-8 checker, float converter, and error model. Header-only metaprogramming libraries also leak SIMD intrinsics into every translation unit and inflate build times. Flexser replaces that stack with one compiled core engine (`libflexser.a`) driving thin, declarative format bindings.

The same single-pass grammar layer powers zero-allocation validation (`ValidateSink`), a flat 16-byte preorder DOM tape (`TapeValueSink`), direct C++20 aggregate decoding (`DirectSink<T>`), and L1-streaming dialect-to-dialect transcoding (`TranscodeSink<Emitter>`).

- **One shared core engine.** Google Highway SIMD scans (`NEON_BF16`, `AVX3_SPR`, `RVV`), Shift-Table UTF-8 DFA validation, escape decoding, Clinger/Eisel-Lemire float conversion, and optimistic type-prior struct decoding live once in `core/` so every format benefits.
- **Zero SIMD header leakage.** Public headers under `<flexser/flexser.hpp>` never include `<hwy/highway.h>`, keeping downstream C++20 translation units fast (`~412 ms` at `-O2`) while compiled vector kernels stay inside `flexser::flexser`.
- **Single-pass zero-copy lifetimes.** Borrowed `std::string_view` and `std::span<const std::byte>` fields slice directly into caller-pinned input without whole-file pre-scan vetoes or rollbacks; rvalue buffers and unbuffered escapes into view fields fail safely with `ErrorCode::UnbufferedEscapeInView`.
- **Strict specification compliance.** Verified against `JSONTestSuite`, `toml-test` (TOML 1.0.0), `yaml-test-suite` (YAML 1.2.2), W3C XML 1.0 (5th Ed.) + bounded DTD entity expansion, canonical BEP-0003 Bencode, and Python stdlib/Expat differential oracles.
- **Zero external parser or `libarrow` dependencies.** Exports and imports ABI-stable Apache Arrow `ArrowSchema` + `ArrowArray` struct batches directly in `O(1)` zero-copy views alongside vectorized AoS scatter/gather.

## Quick start

Add Flexser via CMake `FetchContent`:

```cmake
include(FetchContent)
FetchContent_Declare(
  flexser
  GIT_REPOSITORY https://github.com/Yikai-Liao/flexser.git
  GIT_TAG        main
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(flexser)

target_link_libraries(my_app PRIVATE flexser::flexser)
```

Decode JSON directly into a C++20 aggregate, round-trip through MessagePack, and export zero-copy to the Apache Arrow C Data Interface:

```cpp
#include <flexser/flexser.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct Endpoint {
    std::string_view host;
    std::uint16_t port = 8080;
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

    // Zero-dependency Apache Arrow C Data Interface (ArrowSchema + ArrowArray)
    std::vector<Endpoint> cluster{*endpoint, *from_mp};
    flexser::arrow::ScopedArrowSchema schema;
    flexser::arrow::ScopedArrowArray array;
    flexser::to_arrow(cluster, schema.get(), array.get());
    auto view = flexser::arrow::import_view_from_c<Endpoint>(schema.ref(), array.ref());
    return (view && view->column_span<1>()[0] == 8443) ? 0 : 1;
}
```

| Format / API | Engine |
|---|---|
| JSON (RFC 8259), JSON5, HJSON | Delimited-Tree Engine (`BraceDialect`, Highway structural index) |
| TOML v1.0.0, YAML 1.2.2 Core Schema + `<<` | Block & Sectioned-DAG Primitives (`ScopeKeyGuard`, `RawTapeEmitter`) |
| XML 1.0 + XPath (`PullParser`, `StreamReader`, `xpath::compile`) | Tag/Attribute Markup & XPath Engine (`core::markup`, `core::xpath`) |
| INI, dotenv, `.properties`, Git config, DEB822 | Line / Section / Stanza Engine (`FlatLineKvDialect`, `SectionKvDialect`, `StanzaKvDialect`) |
| CSV (RFC 4180) | Tabular Row/Cell Engine (`TabularDialect`, `TabularEmitter`) |
| MessagePack, Canonical Bencode (BEP-0003) | Binary TLV & Netstring Engine (`BinaryTagDialect`, `DelimitedTlvDialect`) |
| Apache Arrow (`ArrowSchema` / `ArrowArray`, `RecordBatch<T>`) | SoA Columnar Engine (`core::columnar`) |

See the [getting started guide](docs/guide/getting-started.md) for DOM/XPath usage and the complete entry-point reference.

## Performance

Flexser tracks throughput in honest physical units (`GB/s` over input/output bytes) alongside paired time ratios against **`yyjson`** (malloc & pool) for JSON read/write and **`pugixml`** for strict XML/SVG DOM parsing. Pull requests run paired revision comparisons against their base commit, and pushes to `main` publish shuffled A/A-controlled peer-anchor history; see the [benchmark protocol](docs/development/benchmarking.md).

[![Main performance trend](https://raw.githubusercontent.com/Yikai-Liao/flexser/benchmark-data/preview.svg)](docs/development/benchmarking.md)

## When to use something else

- **C++17 or older toolchains:** Flexser requires C++20 (`std::span`, concepts, aggregate reflection) and Google Highway at build time.
- **Full Apache Arrow compute/IPC/Parquet ecosystem:** Flexser implements only the zero-dependency Arrow C Data Interface (`ArrowSchema` + `ArrowArray`); use `libarrow` or `arrow-rs` for Parquet, Flight, or general compute kernels.
- **External XML DTD/network entity resolution or XSLT:** Flexser intentionally blocks external entity loading by default and focuses on strict W3C XML 1.0 parsing and compiled XPath queries.

## Status by language

Each language package is versioned and released independently ([`RELEASING.md`](RELEASING.md)) and verified against the same [`conformance/semantics.md`](conformance/semantics.md) contracts and Python oracle runners.

| Capability | C++20 (`cpp/`) | Rust (`rust/flexser/`) |
|---|---|---|
| Core SIMD structural engine & 16-byte DOM tape | Implemented | Planned |
| Zero-staging typed decoding & transcoding sinks | Implemented | Planned |
| 15 text, markup, and binary formats (JSON/XML/TOML/YAML/MsgPack/Bencode/...) | Implemented | Planned |
| Zero-dependency Apache Arrow C Data Interface | Implemented | Planned |

See [`ROADMAP.md`](ROADMAP.md) for the planned native Rust implementation milestones.

## Learn more

| Topic | Document |
|---|---|
| Getting started, CMake integration, and examples | [`docs/guide/getting-started.md`](docs/guide/getting-started.md) |
| Wire-format specs, lifetimes, UTF-8, Arrow ABI, and conformance runners | [`conformance/semantics.md`](conformance/semantics.md) |
| Core structural engines, shared mechanisms, and invariants | [`docs/design/engine.md`](docs/design/engine.md) |
| C++20 coding conventions, Highway isolation, and sanitizer checks | [`cpp/AGENTS.md`](cpp/AGENTS.md) |
| Paired benchmarks, `yyjson`/`pugixml` anchors, and physical units | [`docs/development/benchmarking.md`](docs/development/benchmarking.md) |
| Documentation ownership index | [`docs/README.md`](docs/README.md) |

## Contributing

Bug reports, conformance cases, and benchmark measurements on other CPUs are welcome, including AI-assisted contributions reviewed and owned by a human contributor. Please read [`CONTRIBUTING.md`](CONTRIBUTING.md) first; commits use Conventional Commits and require DCO sign-off (`git commit -s`).

## License

Flexser is licensed under the [MIT License](LICENSE).
