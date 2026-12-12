# Format and engine semantics

This document defines the wire-format, DOM tape, UTF-8, ownership, lifetime, and columnar contracts shared by Flexser implementations. Conformance harnesses under `conformance/` verify every implementation against the same upstream suites and differential oracles.

## Ownership, tape layout, and zero-copy lifetimes

### Flat preorder DOM tape

`Document` owns a heap-pinned `DocumentStorage` containing a flat preorder array of 16-byte `TapeNode` records and an auxiliary `StringArena` for decoded strings and unescaped text. Moving a `Document` transfers ownership of `DocumentStorage` and preserves all existing `Node` and range handles; destroying or overwriting a `Document` invalidates every handle derived from it.

### Borrowed vs. owned inputs

- Callers passing a borrowed buffer (`std::string_view`, `std::span<const std::byte>`) must keep that backing memory alive and unmodified while any `Document`, `Node`, or decoded view (`std::string_view`, `std::span<const std::byte>`) references it.
- Passing an rvalue `std::string&&` to DOM parsers transfers buffer ownership into `DocumentStorage`.
- Direct aggregate/container decoding (`DirectSink<T>`) borrows unescaped slices directly from the input buffer. When decoding into view fields (`std::string_view`, `std::span<const std::byte>`) from an rvalue buffer (`forbid_views = true`) or encountering an escaped string that cannot be represented as a zero-copy slice of the input, decoding must fail deterministically with `ErrorCode::UnbufferedEscapeInView` rather than returning dangling pointers.

### Polymorphic sink contracts

Every streaming dialect shares a deterministic single-pass grammar parameterized over `ScopedValueSink`:

- **`ValidateSink`**: zero-allocation syntax, UTF-8, and structural validation.
- **`TapeValueSink`**: emits the flat 16-byte preorder `Document` tape.
- **`DirectSink<T>`**: zero-intermediate-tree single-pass typed decoding without whole-file pre-scan veto or `out = T{}` rollback.
- **`TranscodeSink<Emitter>`**: L1-streaming dialect-to-dialect transcoding without materializing a DOM.

## UTF-8 and numeric contracts

- All text formats enforce strict RFC 3629 UTF-8 validity through a shift-table DFA: overlong encodings, lone surrogates (`U+D800`–`U+DFFF`), code points above `U+10FFFF`, and truncated multi-byte sequences are rejected.
- Floating-point parsing uses exact decimal-to-binary conversion (Clinger / Eisel–Lemire with exact fallback) and rejects malformed exponents, leading zeros where forbidden by the format, or trailing garbage.
- Integer parsing detects signed and unsigned overflow deterministically and never invokes signed-overflow UB.

## Wire-format contracts

### JSON (RFC 8259), JSON5, and HJSON

- **JSON**: strict RFC 8259 compliance — rejects trailing commas, comments, single-quoted strings, unescaped control characters (`0x00`–`0x1F`), invalid surrogate pairs, leading zeros on integers, and trailing non-whitespace bytes.
- **JSON5** and **HJSON**: share the delimited-tree engine with declarative dialect flags for comments, trailing commas, unquoted keys, and multiline/quoteless strings where specified.

### Strict XML 1.0 + XPath

- Enforces W3C XML 1.0 Fifth Edition well-formedness by default, including strict tag nesting, duplicate-attribute rejection, XML name/character ranges, CDATA, comments, processing instructions, and internal DTD entity declarations.
- **Safety bounds**: entity expansion is strictly bounded against billion-laughs amplification, and external entities are never fetched or loaded over the network or filesystem.
- **Incremental parsing & XPath**: `PullParser` and `StreamReader` preserve equivalent event semantics across arbitrary input chunk boundaries; compiled XPath queries operate read-only over `Document` without mutating the arena.

### TOML v1.0.0

- Full TOML v1.0.0 compliance: bare/quoted/dotted keys, standard tables, array-of-tables (`[[...]]`), inline tables, multiline basic and literal strings, underscores in numbers, `inf`/`nan`, and all four RFC 3339 temporal kinds (`OffsetDateTime`, `LocalDateTime`, `Date`, `Time`).
- Rejects duplicate keys, redefining closed tables, mutating inline tables, and invalid date/time fields.

### YAML 1.2.2

- Implements YAML 1.2.2 Core Schema plus merge keys (`<<`), anchors and aliases, block and flow collections, explicit keys, chomping/indentation indicators on literal (`|`) and folded (`>`) block scalars, and multi-document markers.
- Runs in a single forward pass with bounded alias expansion and nesting depth limits.

### Canonical Bencode (BEP-0003)

- Enforces canonical BEP-0003 wire representation: integers reject `-0` and leading zeros (`i03e`, `i-0e`), byte strings validate exact byte counts, and dictionaries strictly reject unsorted or duplicate keys in raw byte-lexicographical order.
- Typed serialization emits struct fields in compile-time sorted lexicographical key order.

### MessagePack

- Complete MessagePack wire tag coverage: positive/negative `fixint`, `uint8`/`16`/`32`/`64`, `int8`/`16`/`32`/`64`, `float32`/`64`, `nil`, `bool`, `fixstr`/`str8`/`16`/`32`, `bin8`/`16`/`32`, `fixarray`/`array16`/`32`, `fixmap`/`map16`/`32`, and `fixext`/`ext8`/`16`/`32`.
- Rejects truncated payloads and trailing bytes; supports zero-copy `std::string_view` and `std::span<const std::byte>` views and `O(1)` skipping of unknown map fields during typed decoding.

### Line, section, stanza, and tabular formats

- **INI** (`inih` dialect + dotted sections), **dotenv** (`dotenvy` grammar), **Java `.properties`**, **Git config**, **DEB822**, and **RFC 4180 CSV**: enforce strict line/quoting termination, deterministic escape handling, and identical rvalue lifetime guards.

### Apache Arrow C Data Interface

- Implements the ABI-stable `ArrowSchema` and `ArrowArray` structs (`+s` struct batch layout) with zero `libarrow` dependency.
- `RecordBatch<T>` exports columns in `O(1)` without copying column buffers and installs a release callback that safely frees owned buffers once imported consumers release the array.
- `RecordBatchView<T>` validates schema format strings, buffer counts, lengths, and null bitmaps before exposing `O(1)` typed `column_span<Col>()` and `string_at<Col>()` views.

## Conformance suites and oracle verification

Every language implementation builds a conformance CLI binary accepting `<mode> [path]` (reading stdin when `path` is omitted) with modes `json`, `json-direct`, `toml`, `yaml`, and `xml` (exit `0` on accept, `1` on reject; `toml` emits `toml-test` typed JSON, `yaml` emits JSON).

### Upstream fixtures

| Suite | Pinned revision or archive |
|---|---|
| [JSONTestSuite](https://github.com/nst/JSONTestSuite) | `1ef36fa01286573e846ac449e8683f8833c5b26a` |
| [toml-test](https://github.com/toml-lang/toml-test) | `96fd088448ec0f4d9f061c730ed7854399c46faf` |
| [yaml-test-suite](https://github.com/yaml/yaml-test-suite/tree/data) | `6ad3d2c62885d82fc349026c136ef560838fdf3d` (`data` branch) |
| [W3C XML Conformance Test Suite](https://www.w3.org/XML/Test/) | `xmlts20130923.tar.gz` (expanded catalog) |
| [ankerl unordered_dense](https://github.com/martinus/unordered_dense) | `6d8ee70d02c1aed774c0070129ced6e71dfaccbd` |

### Running conformance checks

Build the C++ conformance executable (`build/cpp/flexser_conformance`) with `-DFLEXSER_BUILD_TESTS=ON`, then invoke the shared Python runners:

```sh
# 1. Native unit, regression, dialect, and certification suites
cmake -B build -DCMAKE_BUILD_TYPE=Release -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# 2. Differential checks against Python's stdlib json and Expat XML oracles
python3 conformance/check_against_oracles.py build/cpp/flexser_conformance

# 3. Zero-drift Z3 SMT formal invariant proofs anchored to compiled C++ constants & SWAR kernels
python3 conformance/formal/verify_invariants.py build/cpp/flexser_conformance

# 4. Full upstream fixtures (JSONTestSuite, toml-test, yaml-test-suite, W3C XMLTS)
xmllint --nonet --noent xmlconf/xmlconf.xml > xmlconf/catalog-expanded.xml
python3 conformance/run_conformance.py build/cpp/flexser_conformance \
  --json JSONTestSuite --toml toml-test --yaml yaml-test-suite \
  --xml-catalog xmlconf/catalog-expanded.xml --output conformance.json

# 5. Official toml-test Go harness against TOML 1.0.0
go run ./cmd/toml-test test -toml=1.0.0 '-decoder=/path/to/build/cpp/flexser_conformance toml'
```

`run_conformance.py` exits nonzero if any checked case differs from its upstream fixture. XML external-entity cases are tracked separately from local well-formedness cases; the runner maps the 2013 catalog's misplaced `eduni/namespaces/misc/` entries to `eduni/misc/`.

## Language adapters

### C++20 (`cpp/`)

Implemented as `flexser::flexser` (`STATIC`) with C++20 aggregate reflection, compile-time `PreFormattedKeys`, Google Highway SIMD compiled strictly inside `cpp/src/core/`, and zero external C parser or `libarrow` dependencies. See [`cpp/AGENTS.md`](../cpp/AGENTS.md) for C++20 implementation and sanitizer rules.

### Rust (`rust/flexser/`)

Implemented as the safe Rust `flexser` crate (`#[forbid(unsafe_code)] pub mod core;` with portable `fearless_simd` contained inside `src/core/`), sharing the exact 16-byte single-node-per-KV `TapeNode` layout, zero-copy `Document<'a>` borrows, read-only compiled XPath 1.0, full 17/17 `Format` coverage (RFC 8259 JSON, ECMA-51 JSON5, Hjson, NDJSON, strict W3C XML 1.0 Fifth Edition, TOML v1.0.0, YAML 1.2.2 Core Schema, INI, dotenv, Java `.properties`, Git config, DEB822, RFC 4180 CSV, canonical BEP-0003 Bencode, binary MessagePack, `Format::Auto` detection, and ABI-stable `ArrowSchema` / `ArrowArray` C Data Interface FFI), verified via `conformance/check_against_oracles.py` and `flexser_conformance`. See [`rust/AGENTS.md`](../rust/AGENTS.md).
