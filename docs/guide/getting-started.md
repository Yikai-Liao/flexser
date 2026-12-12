# Getting started

This guide shows how to add `flexser` to a Rust project and use its unified multi-format DOM tape, zero-heap validators, compiled XPath queries, and Apache Arrow C Data Interface bridge. For wire-format guarantees and zero-copy lifetime rules, see [format and engine semantics](../../conformance/semantics.md).

## Add Flexser via Cargo

`flexser` requires Rust 1.89+ (Edition 2024) and pulls only `fearless_simd = "1.3"`.

```toml
[dependencies]
flexser = { git = "https://github.com/Yikai-Liao/flexser.git" }
```

## Parse, reuse a `Document`, and transcode across formats

`Document<'a>` borrows unescaped keys, strings, attributes, and numeric slices directly from `&'a [u8]`. Call `parse_into` on a long-lived `Document` to reuse its `Vec<TapeNode>` and overflow arena across messages without reallocating:

```rust
use flexser::{Document, Format};

fn main() -> flexser::Result<()> {
    let mut doc = Document::new();
    let payload = br#"{"host":"gateway","port":8443,"tls":true}"#;

    // Zero-heap validation before DOM construction (optional)
    flexser::validate(payload, Format::Json)?;

    // Zero-copy DOM parse into reusable Document<'a>
    flexser::parse_into(&mut doc, payload, Format::Json)?;
    let root = doc.root().unwrap();
    assert_eq!(root.get("host").and_then(|n| n.as_str()), Some("gateway"));
    assert_eq!(root.get("port").and_then(|n| n.as_i64()), Some(8443));

    // Cross-format round-trip through binary MessagePack and TOML
    let mp_bytes = flexser::msgpack::write_bytes(&doc);
    let mp_doc = flexser::msgpack::parse(&mp_bytes)?;
    let toml_text = flexser::toml::write_string(&mp_doc);
    assert!(toml_text.contains("port = 8443"));
    Ok(())
}
```

If you need an owned `'static` DOM that outlives the input buffer, call `doc.into_owned()`.

## Strict XML 1.0 and compiled XPath

```rust
use flexser::CompiledXPath;

fn main() -> flexser::Result<()> {
    let xml = br#"<cfg><node id="a">42</node><node id="b">99</node></cfg>"#;
    let doc = flexser::xml::parse(xml)?;

    let query = CompiledXPath::compile("/cfg/node[@id='b']")?;
    let matches = query.evaluate(&doc);
    assert_eq!(matches.len(), 1);
    assert_eq!(matches[0].node.text(), "99");
    Ok(())
}
```

## Zero-dependency Apache Arrow C Data Interface

Export an owned SoA `StructBatch` in `O(1)` to ABI-stable `ArrowSchema` + `ArrowArray` (`+s` struct layout) and import validated zero-copy column views without linking `arrow-rs` or `libarrow`:

```rust
use flexser::arrow::{ColumnBuffer, StructBatch, export_to_c, import_scoped_view};

fn main() -> flexser::Result<()> {
    let batch = StructBatch::new(vec![
        ("id", ColumnBuffer::Int64(vec![101, 102])),
        ("score", ColumnBuffer::Float64(vec![0.875, 0.95])),
        ("service", ColumnBuffer::from_strings(&["auth", "gateway"])?),
    ])?;

    let (schema, array) = export_to_c(batch);
    let view = import_scoped_view(&schema, &array)?;
    assert_eq!(view.num_rows(), 2);
    assert_eq!(view.i64_column("id"), Some(&[101, 102][..]));
    assert_eq!(view.utf8_at("service", 1), Some("gateway"));
    Ok(())
}
```

## Supported format modules

Every wire-format module under `flexser::*` (`json`, `json5`, `hjson`, `ndjson`, `ini`, `env`, `properties`, `gitconfig`, `deb822`, `toml`, `yaml`, `csv`, `xml`, `bencode`, `msgpack`) provides `validate`, `parse`, `parse_into`, and canonical serialization (`write_string` / `write_node`, or `write_bytes` / `write_node` for binary `bencode` and `msgpack`), while `flexser::parse`, `flexser::parse_into`, and `flexser::validate` dispatch dynamically by `Format` (including `Format::Auto`).
