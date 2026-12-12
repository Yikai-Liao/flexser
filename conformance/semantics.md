# Format and engine semantics

This document defines the wire-format, DOM tape, UTF-8, ownership, zero-copy lifetime, and Apache Arrow columnar contracts of `flexser` (`rust/flexser/`). Conformance harnesses under `conformance/` and integration suites under `rust/flexser/tests/` verify the crate against upstream suites and independent differential oracles.

## Ownership, tape layout, and zero-copy lifetimes

### Flat 16-byte preorder DOM tape

`Document<'a>` stores a flat preorder `Vec<TapeNode>` of 16-byte records (`#[repr(C, align(16))] { key_or_len: u32, meta: u32, val_or_end: u32, parent: u32 }`), an auxiliary overflow `Vec<OverflowSpan>`, and a contiguous `arena: Vec<u8>` used strictly for escaped or normalized text:

- Unescaped keys, strings, XML attributes, and numeric/temporal tokens borrow slices directly from the caller's `&'a [u8]` input buffer without copying into `arena`.
- Containers (`Object`, `Array`, `Element`) record their preorder subtree end index in `val_or_end` (enabling `O(1)` sibling skip) and their enclosing container index in `parent`.
- Calling `parse_into(&mut doc, raw, ...)` clears logical lengths while retaining allocated capacities in `doc` for zero-allocation steady-state reuse.
- Calling `doc.into_owned()` promotes all borrowed spans into `arena` and returns an owned `Document<'static>` independent of the original `&'a [u8]` slice.

### Rust borrow-checker lifetime guarantees

- Because `Document<'a>` and `Node<'doc, 'a>` carry the input lifetime `'a` directly in Safe Rust (`#[forbid(unsafe_code)]` across `core/` and all 15 wire-format modules), dangling views over dropped temporary buffers are rejected statically at compile time.
- Validation entry points (`flexser::validate` and `<format>::validate`) check wire syntax, structural limits, duplicate-key rules, and UTF-8 validity without materializing a returned `Document`.

## UTF-8 and numeric contracts

- All text formats enforce strict RFC 3629 UTF-8 validity: overlong encodings, lone UTF-16 surrogates (`U+D800`–`U+DFFF`), code points above `U+10FFFF`, and truncated multi-byte sequences are rejected with deterministic byte offsets (`ErrorCode::InvalidUtf8`).
- Numeric scanners reject malformed exponents, format-forbidden leading zeros, signed/unsigned integer overflow (`ErrorCode::NumberOverflow`), and trailing garbage.

## Wire-format contracts

### JSON (RFC 8259), JSON5, Hjson, and NDJSON

- **JSON**: strict RFC 8259 compliance — rejects trailing commas, comments, single-quoted strings, unescaped control characters (`0x00`–`0x1F`), invalid UTF-16 surrogate pairs in `\uXXXX` escapes, leading zeros on integers, and trailing non-whitespace bytes.
- **JSON5** (ECMA-51) and **Hjson**: support line/block comments, trailing commas, single-quoted strings, unquoted identifier keys, hexadecimal integers (`JSON5`), and multiline/quoteless strings (`Hjson`) per their specifications.
- **NDJSON**: parses newline-delimited RFC 8259 JSON records into a root `NodeKind::Array` document.

### Strict XML 1.0 + compiled XPath

- Enforces W3C XML 1.0 Fifth Edition well-formedness, including strict tag balance, duplicate-attribute rejection, XML Name/Char production checks, `CDATA`, comments, processing instructions, character references (`&#...;`, `&#x...;`), and internal `<!ENTITY>` declarations.
- **Safety bounds**: internal entity expansion is depth- and byte-bounded against billion-laughs amplification (`ErrorCode::EntityExpansionLimit`), and external entities (`SYSTEM` / `PUBLIC`) are never fetched over the network or filesystem.
- **Compiled XPath**: `CompiledXPath` compiles read-only path expressions (`/`, `//`, `.`, `..`, `ancestor::`, `following-sibling::`, positional `[k]`, attribute `@attr`, text/child predicates, and `count(...)`) and evaluates them over `Document<'a>` without mutating the tape.

### TOML v1.0.0

- Full TOML v1.0.0 compliance: bare/quoted/dotted keys, standard tables (`[a.b]`), array-of-tables (`[[a.b]]`), inline tables (`{ ... }`), multiline basic and literal strings, numeric underscores and radices (`0x`, `0o`, `0b`), `inf`/`nan`, and all four RFC 3339 temporal node kinds (`OffsetDateTime`, `LocalDateTime`, `Date`, `Time`).
- Rejects duplicate keys, redefining closed tables, mutating inline tables, and invalid calendar dates or leap-year bounds.

### YAML 1.2.2 Core Schema

- Implements YAML 1.2.2 Core Schema plus merge keys (`<<`), anchors (`&name`) and aliases (`*name`), block and flow collections, explicit keys (`?`), chomping/indentation indicators on literal (`|`) and folded (`>`) block scalars, and document markers (`---` / `...`).
- Enforces bounded alias expansion and recursion depth limits.

### Canonical Bencode (BEP-0003) and MessagePack

- **Bencode**: enforces canonical BEP-0003 wire representation — integers reject `-0` and leading zeros (`i03e`, `i-0e`), byte strings validate exact byte lengths, and dictionaries reject unsorted or duplicate keys in raw byte-lexicographical order.
- **MessagePack**: covers positive/negative `fixint`, `uint8`/`16`/`32`/`64`, `int8`/`16`/`32`/`64`, `float32`/`64`, `nil`, `bool`, `fixstr`/`str8`/`16`/`32`, `bin8`/`16`/`32`, `fixarray`/`array16`/`32`, `fixmap`/`map16`/`32`, and `fixext`/`ext8`/`16`/`32`, rejecting truncated payloads and trailing bytes.

### Line, section, stanza, and tabular formats

- **INI** (dotted/sectioned key-values), **dotenv** (`env`), **Java `.properties`**, **Git config** (`[section "subsection"]`), **DEB822** (blank-line-separated stanzas with folded continuation lines), and **RFC 4180 CSV** (quoted doubled-quote cells and CRLF/LF rows) enforce deterministic line/quoting termination and escape decoding.

### Apache Arrow C Data Interface

- Implements ABI-stable `ArrowSchema` and `ArrowArray` structs (`+s` struct batch layout) in `src/arrow_ffi.rs` with zero `libarrow` or `arrow-rs` dependencies.
- `arrow::export_to_c(StructBatch)` exports `Int64` (`"l"`), `Float64` (`"g"`), and `Utf8` (`"u"`) columns in `O(1)` without copying column payload buffers and attaches an idempotent C `release` callback.
- `arrow::import_scoped_view` (safe) and `arrow::import_view_from_c` (`unsafe` external C ABI entry point) validate format strings, buffer counts, lengths, offsets, and UTF-8 payloads before exposing `O(1)` `RecordBatchView<'a>` accessors.

## Conformance CLI and oracle verification

`flexser_conformance` (`rust/flexser/src/bin/flexser_conformance.rs`) accepts `<mode> [path]` (reading `stdin` when `path` is omitted) across all 16 wire modes (`json`, `json-direct`, `json5`, `hjson`, `toml`, `yaml`, `xml`, `ndjson`, `ini`, `env`, `properties`, `gitconfig`, `deb822`, `csv`, `bencode`, `msgpack`), verifying `validate(wire).is_ok() == parse(wire).is_ok()` on every input and exiting `0` on valid wire input or `1` on rejected input (`toml` emits `toml-test` typed JSON; `yaml` emits canonical JSON).

### Upstream fixture pins

| Suite | Pinned revision or archive |
|---|---|
| [JSONTestSuite](https://github.com/nst/JSONTestSuite) | `1ef36fa01286573e846ac449e8683f8833c5b26a` |
| [toml-test](https://github.com/toml-lang/toml-test) | `96fd088448ec0f4d9f061c730ed7854399c46faf` |
| [yaml-test-suite](https://github.com/yaml/yaml-test-suite/tree/data) | `6ad3d2c62885d82fc349026c136ef560838fdf3d` (`data` branch) |
| [W3C XML Conformance Test Suite](https://www.w3.org/XML/Test/) | `xmlts20130923.tar.gz` (expanded catalog) |

### Running conformance checks

```sh
# 1. Full Rust unit, parity, and regression suites
cargo test --workspace

# 2. Deterministic differential fuzz/oracle checks against Python stdlib json and Expat XML
cargo build --release --bin flexser_conformance
python3 conformance/check_against_oracles.py target/release/flexser_conformance

# 3. Full upstream fixtures (when fixture checkouts are present locally)
python3 conformance/run_conformance.py target/release/flexser_conformance \
  --json JSONTestSuite --toml toml-test --yaml yaml-test-suite \
  --xml-catalog xmlconf/catalog-expanded.xml --output target/conformance.json
```
