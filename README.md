# Flexser

<p>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/Rust-2024%20(1.89%2B)-orange.svg" alt="Rust 2024">
  <img src="https://img.shields.io/badge/Core-forbid(unsafe__code)-brightgreen.svg" alt="forbid(unsafe_code)">
  <a href="https://github.com/Yikai-Liao/flexser/actions/workflows/ci.yml"><img src="https://github.com/Yikai-Liao/flexser/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

**Flexser** is a Safe Rust multi-format parsing, validation, serialization, XPath query, and Apache Arrow C Data Interface library powered by portable `fearless_simd` kernels (`rust/flexser/`).

All 15 byte-stream formats lower into the same zero-copy 16-byte preorder DOM tape (`Document<'a>`, `TapeNode`) and share zero-heap validation (`validate`), canonical serialization, and zero-`libarrow` SoA columnar interchange (`arrow::StructBatch`, `ArrowSchema`, `ArrowArray`).

- **Memory-safe core with one dependency.** `core/` and all 15 wire-format modules enforce `#[forbid(unsafe_code)]`, and `rust/flexser/Cargo.toml` depends solely on `fearless_simd = "1.3"`. `unsafe` is confined strictly to the ABI-stable Apache Arrow C Data Interface boundary (`src/arrow_ffi.rs` and `src/formats/arrow.rs`).
- **Zero-copy 16-byte preorder DOM tape.** Each `TapeNode` (`#[repr(C, align(16))]`) packs one key-value pair or container with `O(1)` subtree skip (`val_or_end`) and parent navigation (`parent`), borrowing unescaped keys, strings, attributes, and numeric slices directly from `&'a [u8]` and touching `Document`'s arena only for escaped or normalized text.
- **16 unified formats + Arrow C ABI.** Parse, validate, and serialize RFC 8259 JSON, ECMA-51 JSON5, Hjson, NDJSON, W3C XML 1.0 Fifth Edition, with universal 15-format Quotient-Tree compiled XPath, TOML v1.0.0, YAML 1.2.2 Core Schema, INI, dotenv, Java `.properties`, Git config, DEB822, RFC 4180 CSV, canonical BEP-0003 Bencode, binary MessagePack, and Apache Arrow `+s` struct batches.

## Quick start

Add `flexser` to `Cargo.toml`:

```toml
[dependencies]
flexser = { git = "https://github.com/Yikai-Liao/flexser.git" }
```

Parse JSON zero-copy, transcode to binary MessagePack, query XML via compiled XPath, and round-trip a columnar batch over the Apache Arrow C Data Interface:

```rust
use flexser::arrow::{ColumnBuffer, StructBatch, export_to_c, import_scoped_view};
use flexser::{CompiledXPath, Format};

fn main() -> flexser::Result<()> {
    // 1. Zero-copy DOM parse + cross-format MessagePack serialization
    let doc = flexser::parse(br#"{"host":"gateway","port":8443,"tls":true}"#, Format::Json)?;
    let root = doc.root().unwrap();
    assert_eq!(root.get("host").and_then(|n| n.as_str()), Some("gateway"));

    let mp = flexser::msgpack::write_bytes(&doc);
    let mp_doc = flexser::msgpack::parse(&mp)?;
    assert_eq!(mp_doc.root().unwrap().get("port").and_then(|n| n.as_i64()), Some(8443));

    // 2. Strict W3C XML 1.0 parse + compiled read-only XPath
    let xml_doc = flexser::xml::parse(br#"<cfg><node id="a">42</node><node id="b">99</node></cfg>"#)?;
    let xp = CompiledXPath::compile("/cfg/node[@id='b']")?;
    let hits = xp.evaluate(&xml_doc);
    assert_eq!(hits[0].node.text(), "99");

    // 3. Zero-dependency Apache Arrow C Data Interface (+s struct batch)
    let batch = StructBatch::new(vec![
        ("port", ColumnBuffer::Int64(vec![8080, 8443])),
        ("host", ColumnBuffer::from_strings(&["edge", "gateway"])?),
    ])?;
    let (schema, array) = export_to_c(batch);
    let view = import_scoped_view(&schema, &array)?;
    assert_eq!(view.i64_column("port"), Some(&[8080, 8443][..]));
    assert_eq!(view.utf8_at("host", 1), Some("gateway"));
    Ok(())
}
```

## Supported formats

| Category | Modules (`flexser::*`) | Standard / Wire Contract |
|---|---|---|
| Brace & record streams | `json`, `json5`, `hjson`, `ndjson` | RFC 8259 JSON, ECMA-51 JSON5, Hjson, newline-delimited JSON |
| Configuration & stanzas | `ini`, `env`, `properties`, `gitconfig`, `deb822` | Sectioned INI, dotenv, Java `.properties`, Git config, Debian RFC 822 |
| Context-sensitive documents | `toml`, `yaml`, `xml` | TOML v1.0.0, YAML 1.2.2 Core Schema (`<<`, anchors/aliases), W3C XML 1.0 Fifth Edition + XPath |
| Tabular & binary | `csv`, `bencode`, `msgpack` | RFC 4180 CSV, canonical BEP-0003 Bencode, binary MessagePack |
| Columnar FFI | `arrow` | ABI-stable Apache Arrow C Data Interface (`ArrowSchema` + `ArrowArray`) |

## Documentation

| Topic | Document |
|---|---|
| Getting started, Cargo setup, and API tour | [`docs/guide/getting-started.md`](docs/guide/getting-started.md) |
| Wire-format guarantees, zero-copy lifetimes, and conformance suites | [`conformance/semantics.md`](conformance/semantics.md) |
| Core engine structure, boundaries, and architectural invariants | [`docs/design/engine.md`](docs/design/engine.md) |
| 4-Stratum core meta-language specification (`Proposal 0001`) | [`docs/proposals/0001-rust-core-meta-primitives.md`](docs/proposals/0001-rust-core-meta-primitives.md) |
| Paired revision & `serde_json` / `quick-xml` benchmark protocol | [`docs/development/benchmarking.md`](docs/development/benchmarking.md) |
| Planned milestones | [`ROADMAP.md`](ROADMAP.md) |
| Contributing and release workflow | [`CONTRIBUTING.md`](CONTRIBUTING.md) · [`RELEASING.md`](RELEASING.md) |

## License

Released under the [MIT License](LICENSE).
