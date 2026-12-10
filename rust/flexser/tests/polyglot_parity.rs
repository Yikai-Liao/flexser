// SPDX-License-Identifier: MIT

//! Integration tests verifying C++20 and Safe Rust 16B TapeNode, zero-copy DOM, and Arrow FFI parity.

use std::mem::{align_of, size_of};

use flexser::arrow::{ColumnBuffer, StructBatch, export_to_c, import_scoped_view};
use flexser::{
    Document, ErrorCode, Format, NodeKind, TapeNode, bencode, json, msgpack, ndjson, xml,
};

#[test]
fn tape_abi_and_discriminants_match_cpp() {
    assert_eq!(size_of::<TapeNode>(), 16);
    assert_eq!(align_of::<TapeNode>(), 16);

    assert_eq!(Format::Auto as u8, 0);
    assert_eq!(Format::Xml as u8, 1);
    assert_eq!(Format::Json as u8, 2);
    assert_eq!(Format::Bencode as u8, 7);
    assert_eq!(Format::MsgPack as u8, 8);
    assert_eq!(Format::Arrow as u8, 9);
    assert_eq!(Format::Ndjson as u8, 16);

    assert_eq!(NodeKind::Null as u8, 0);
    assert_eq!(NodeKind::Bool as u8, 1);
    assert_eq!(NodeKind::Int as u8, 2);
    assert_eq!(NodeKind::Float as u8, 3);
    assert_eq!(NodeKind::String as u8, 4);
    assert_eq!(NodeKind::Object as u8, 5);
    assert_eq!(NodeKind::Array as u8, 6);
    assert_eq!(NodeKind::Element as u8, 7);
    assert_eq!(NodeKind::Bytes as u8, 16);
}

#[test]
fn json_zero_copy_single_node_per_kv_and_overflow_spans() {
    let raw = br#"{"alpha":"zero_copy_payload","count":9876543210,"flag":true}"#;
    let doc = json::parse(raw).expect("valid json");
    assert_eq!(doc.format(), Format::Json);
    assert_eq!(doc.node_count(), 4);
    assert_eq!(doc.arena_bytes_used(), 0);

    let root = doc.root().expect("root");
    assert!(root.is_object());
    let alpha = root.get("alpha").expect("alpha");
    let s = alpha.as_str().expect("str");
    assert_eq!(s, "zero_copy_payload");

    let base = raw.as_ptr() as usize;
    let end = base + raw.len();
    let s_ptr = s.as_ptr() as usize;
    assert!(s_ptr >= base && s_ptr + s.len() <= end);

    assert_eq!(
        root.get("count").and_then(|n| n.as_i64()),
        Some(9_876_543_210)
    );
    assert_eq!(root.get("flag").and_then(|n| n.as_bool()), Some(true));

    // Surrogate pair unescaping + into_owned() promotion
    let owned: Document<'static> = {
        let tmp = String::from(r#"{"rocket":"\uD83D\uDE80"}"#);
        let borrowed = json::parse(tmp.as_bytes()).expect("surrogate pair");
        assert!(borrowed.arena_bytes_used() > 0);
        borrowed.into_owned()
    };
    assert_eq!(
        owned.root().unwrap().get("rocket").and_then(|n| n.as_str()),
        Some("\u{1F680}")
    );

    // Lone surrogate rejection
    let err = json::parse(br#"{"bad":"\uD800"}"#).unwrap_err();
    assert_eq!(err.code, ErrorCode::InvalidEscape);

    // >1022B key and >16382B value overflow sidecar without arena copies
    let long_key = "k".repeat(1200);
    let long_val = "v".repeat(17000);
    let big_wire = format!(r#"{{"{long_key}":"{long_val}"}}"#);
    let big_doc = json::parse(big_wire.as_bytes()).expect("overflow span json");
    assert_eq!(big_doc.arena_bytes_used(), 0);
    let hit = big_doc
        .root()
        .unwrap()
        .get(&long_key)
        .expect("long key lookup");
    assert_eq!(hit.as_str(), Some(long_val.as_str()));
}

#[test]
fn ndjson_zero_copy_bom_and_exact_error_offset() {
    let mut wire = Vec::from(&[0xEF, 0xBB, 0xBF][..]);
    wire.extend_from_slice(
        b"{\"id\":1,\"tag\":\"first\"}\r\n\n  \r\n{\"id\":2,\"tag\":\"second\"}\n",
    );
    let doc = ndjson::parse(&wire).expect("valid ndjson");
    assert_eq!(doc.format(), Format::Ndjson);
    assert_eq!(doc.arena_bytes_used(), 0);

    let root = doc.root().unwrap();
    assert!(root.is_array());
    assert_eq!(root.len(), 2);
    let second_tag = root.at(1).unwrap().get("tag").unwrap().as_str().unwrap();
    assert_eq!(second_tag, "second");

    let base = wire.as_ptr() as usize;
    let ptr = second_tag.as_ptr() as usize;
    assert!(ptr >= base && ptr + second_tag.len() <= base + wire.len());

    let serialized = ndjson::write_string(&doc);
    assert_eq!(
        serialized,
        "{\"id\":1,\"tag\":\"first\"}\n{\"id\":2,\"tag\":\"second\"}\n"
    );

    let bad = b"{\"ok\":1}\n{\"broken\": }\n";
    let err = ndjson::validate(bad).unwrap_err();
    assert_eq!(err.code, ErrorCode::InvalidSyntax);
    assert_eq!(bad[err.offset], b'}');
}

#[test]
fn strict_xml_1_0_zero_arena_attrs_and_well_formedness() {
    let clean_xml = b"<catalog version=\"1.0\"><book id=\"b1\" lang=\"en\">Rust</book></catalog>";
    let doc = xml::parse(clean_xml).expect("clean xml");
    assert_eq!(doc.arena_bytes_used(), 0);
    let root = doc.root().unwrap();
    assert_eq!(root.name(), "catalog");
    assert_eq!(root.attr("version"), Some("1.0"));
    let book = root.get("book").unwrap();
    assert_eq!(book.attr("id"), Some("b1"));
    assert_eq!(book.attr("lang"), Some("en"));
    assert_eq!(book.at(0).and_then(|t| t.as_str()), Some("Rust"));

    // Attribute char-ref vs raw tab/newline normalization + CDATA CRLF normalization
    let esc_xml = b"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<item a=\"1&#10;2\" b=\"x\ty\r\nz\"><![CDATA[r1\r\nr2]]></item>";
    let edoc = xml::parse(esc_xml).expect("escaped xml");
    let item = edoc.root().unwrap();
    assert_eq!(item.attr("a"), Some("1\n2"));
    assert_eq!(item.attr("b"), Some("x y z"));
    assert_eq!(item.at(0).and_then(|c| c.as_str()), Some("r1\nr2"));

    // Duplicate attributes, literal ']]>', '--' in comments, late XML decl, overlong UTF-8
    assert!(xml::validate(b"<r a=\"1\" a=\"2\"/>").is_err());
    assert!(xml::validate(b"<r>bad ]]> text</r>").is_err());
    assert!(xml::validate(b"<r><!-- bad -- comment --></r>").is_err());
    assert!(xml::validate(b" <?xml version=\"1.0\"?><r/>").is_err());
    assert_eq!(
        xml::validate(b"<r v=\"\xc0\xaf\"/>").unwrap_err().code,
        ErrorCode::InvalidUtf8
    );
}

#[test]
fn canonical_bencode_and_zero_copy_msgpack() {
    let ben = b"d3:bar4:spam3:fooi-42e4:hash4:\xde\xad\xbe\xefe";
    let bdoc = bencode::parse(ben).expect("canonical bencode");
    assert_eq!(bdoc.arena_bytes_used(), 0);
    let broot = bdoc.root().unwrap();
    assert_eq!(broot.get("bar").and_then(|n| n.as_str()), Some("spam"));
    assert_eq!(broot.get("foo").and_then(|n| n.as_i64()), Some(-42));
    let hash = broot.get("hash").and_then(|n| n.as_bytes()).unwrap();
    assert_eq!(hash, &[0xDE, 0xAD, 0xBE, 0xEF]);
    let ben_base = ben.as_ptr() as usize;
    assert!(
        (hash.as_ptr() as usize) >= ben_base && (hash.as_ptr() as usize) < ben_base + ben.len()
    );
    assert_eq!(bencode::write_bytes(&bdoc), ben);

    assert!(bencode::validate(b"i-0e").is_err());
    assert!(bencode::validate(b"i03e").is_err());
    assert!(bencode::validate(b"03:abc").is_err());
    assert!(bencode::validate(b"d1:bi1e1:ai2ee").is_err());
    assert!(bencode::validate(b"d1:ai1e1:ai2ee").is_err());

    // MessagePack map with str, bin8, int, bool
    let mp: &[u8] = &[
        0x83, // fixmap(3)
        0xA3, b'k', b'e', b'y', 0xA5, b'v', b'a', b'l', b'u', b'e', 0xA3, b'r', b'a', b'w', 0xC4,
        0x03, 0xAA, 0xBB, 0xCC, 0xA2, b'o', b'k', 0xC3,
    ];
    let mdoc = msgpack::parse(mp).expect("valid msgpack");
    assert_eq!(mdoc.arena_bytes_used(), 0);
    let mroot = mdoc.root().unwrap();
    let val = mroot.get("key").and_then(|n| n.as_str()).unwrap();
    assert_eq!(val, "value");
    let raw_bin = mroot.get("raw").and_then(|n| n.as_bytes()).unwrap();
    assert_eq!(raw_bin, &[0xAA, 0xBB, 0xCC]);
    let mp_base = mp.as_ptr() as usize;
    assert!((val.as_ptr() as usize) >= mp_base && (val.as_ptr() as usize) < mp_base + mp.len());
    assert!(
        (raw_bin.as_ptr() as usize) >= mp_base && (raw_bin.as_ptr() as usize) < mp_base + mp.len()
    );

    let reencoded = msgpack::write_bytes(&mdoc);
    let mdoc2 = msgpack::parse(&reencoded).expect("roundtrip msgpack");
    assert_eq!(
        mdoc2.root().unwrap().get("ok").and_then(|n| n.as_bool()),
        Some(true)
    );
    assert!(msgpack::validate(&[0xC1]).is_err());
}

#[test]
fn arrow_c_data_interface_zero_copy_roundtrip_and_bounds_safety() {
    let ids = vec![10_i64, 20, 30, 40];
    let scores = vec![1.5_f64, 2.5, 3.5, 4.5];
    let labels = ColumnBuffer::from_strings(&["alpha", "beta", "gamma", "delta"]).unwrap();
    let id_ptr_orig = ids.as_ptr();

    let batch = StructBatch::new(vec![
        ("id", ColumnBuffer::Int64(ids)),
        ("score", ColumnBuffer::Float64(scores)),
        ("label", labels),
    ])
    .expect("valid struct batch");

    let (schema, mut array) = export_to_c(batch);
    {
        let view = import_scoped_view(&schema, &array).expect("valid arrow import");
        assert_eq!(view.num_rows(), 4);
        assert_eq!(view.num_columns(), 3);
        let id_col = view.i64_column("id").unwrap();
        assert_eq!(id_col, &[10, 20, 30, 40]);
        assert_eq!(id_col.as_ptr(), id_ptr_orig);
        assert_eq!(view.f64_column("score").unwrap(), &[1.5, 2.5, 3.5, 4.5]);
        assert_eq!(view.utf8_at("label", 0), Some("alpha"));
        assert_eq!(view.utf8_at("label", 3), Some("delta"));
    }

    // Zero-copy logical slice (offset = 1, length = 2)
    array.0.offset = 1;
    array.0.length = 2;
    {
        let sliced = import_scoped_view(&schema, &array).expect("sliced arrow import");
        assert_eq!(sliced.num_rows(), 2);
        assert_eq!(sliced.i64_column("id").unwrap(), &[20, 30]);
        assert_eq!(sliced.utf8_at("label", 0), Some("beta"));
        assert_eq!(sliced.utf8_at("label", 1), Some("gamma"));
    }

    // Out-of-bounds slice (offset + length > child.length) rejected
    array.0.offset = 3;
    array.0.length = 2;
    assert!(import_scoped_view(&schema, &array).is_err());

    // Negative offset rejected
    array.0.offset = -1;
    array.0.length = 1;
    assert!(import_scoped_view(&schema, &array).is_err());
}

#[test]
fn scoped_key_table_and_xml_attrs_sweep_all_key_lengths() {
    let mut table = flexser::ScopedKeyTable::new();
    for len in 1..=64usize {
        let key_name = "k".repeat(len);
        let wire = format!("<root {key_name}=\"val\"/>");
        let doc = xml::parse(wire.as_bytes()).expect("valid xml attr length");
        assert_eq!(doc.root().unwrap().attr(&key_name), Some("val"));

        table.reset();
        assert!(table.insert_unique(key_name.as_bytes(), 0, len));
        assert!(!table.insert_unique(key_name.as_bytes(), 0, len));
    }
}
