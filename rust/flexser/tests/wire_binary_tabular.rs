// SPDX-License-Identifier: MIT

//! Stratum 3 `core::wire` integration and validator/parser symmetry tests for Bencode, MessagePack, and CSV.

use flexser::{ErrorCode, bencode, csv, msgpack};

#[test]
fn bencode_single_grammar_bounds_depth_and_i64_extremes() {
    let extremes = b"d3:maxi9223372036854775807e3:mini-9223372036854775808ee";
    bencode::validate(extremes).expect("valid i64 extremes");
    let doc = bencode::parse(extremes).expect("parsed i64 extremes");
    assert_eq!(doc.arena_bytes_used(), 0);
    let root = doc.root().expect("root");
    assert_eq!(root.get("max").and_then(|n| n.as_i64()), Some(i64::MAX));
    assert_eq!(root.get("min").and_then(|n| n.as_i64()), Some(i64::MIN));
    assert_eq!(bencode::write_bytes(&doc), extremes);

    // 64-bit signed overflow and non-canonical prefixes fail identically in validate and parse.
    for bad in [
        &b"i9223372036854775808e"[..],
        &b"i-9223372036854775809e"[..],
        &b"i+1e"[..],
        &b"i-01e"[..],
        &b"ie"[..],
        &b"d3:keyi1e"[..],
        &b"i1eEXTRA"[..],
    ] {
        let v_err = bencode::validate(bad).expect_err("validate must reject");
        let p_err = bencode::parse(bad).expect_err("parse must reject");
        assert_eq!(v_err.code, p_err.code);
    }

    // Exact 256 container nesting passes; 257 fails with DepthLimitExceeded in both targets.
    let mut ok_deep = vec![b'l'; 256];
    ok_deep.extend_from_slice(b"i1e");
    ok_deep.extend(std::iter::repeat_n(b'e', 256));
    bencode::validate(&ok_deep).expect("256 nested lists allowed");
    bencode::parse(&ok_deep).expect("256 nested lists parsed");

    let mut too_deep = vec![b'l'; 257];
    too_deep.extend_from_slice(b"i1e");
    too_deep.extend(std::iter::repeat_n(b'e', 257));
    assert_eq!(
        bencode::validate(&too_deep).unwrap_err().code,
        ErrorCode::DepthLimitExceeded
    );
    assert_eq!(
        bencode::parse(&too_deep).unwrap_err().code,
        ErrorCode::DepthLimitExceeded
    );
}

#[test]
fn msgpack_integer_keys_ext_dos_guards_and_depth_symmetry() {
    // fixmap(4): uint8 key 200 -> -5, neg-fixint key -3 -> f32 1.5, str "ext" -> fixext2, "u64" -> u64::MAX
    let mut wire = vec![
        0x84, // fixmap(4)
        0xCC, 200, 0xFB, // key "200" -> -5
        0xFD, 0xCA, 0x3F, 0xC0, 0x00, 0x00, // key "-3" -> 1.5f32
        0xA3, b'e', b'x', b't', 0xD5, 0x2A, 0xBE, 0xEF, // key "ext" -> fixext2(type=42)
        0xA3, b'u', b'6', b'4', 0xCF,
    ];
    wire.extend_from_slice(&u64::MAX.to_be_bytes());

    msgpack::validate(&wire).expect("valid msgpack");
    let doc = msgpack::parse(&wire).expect("parsed msgpack");
    let root = doc.root().expect("root");
    assert_eq!(root.get("200").and_then(|n| n.as_i64()), Some(-5));
    assert_eq!(root.get("-3").and_then(|n| n.as_f64()), Some(1.5));
    assert_eq!(
        root.get("ext").and_then(|n| n.as_bytes()),
        Some(&[0xBE, 0xEF][..])
    );
    assert_eq!(root.get("u64").and_then(|n| n.as_u64()), Some(u64::MAX));

    // Truncated huge-count headers fail O(1) with UnexpectedEof.
    for dos in [
        &[0xDD, 0xFF, 0xFF, 0xFF, 0xFF][..],
        &[0xDF, 0x7F, 0xFF, 0xFF, 0xFF][..],
    ] {
        assert_eq!(
            msgpack::validate(dos).unwrap_err().code,
            ErrorCode::UnexpectedEof
        );
        assert_eq!(
            msgpack::parse(dos).unwrap_err().code,
            ErrorCode::UnexpectedEof
        );
    }

    // 256 nested fixarray(1) allowed; 257 rejected identically.
    let mut ok_deep = vec![0x91_u8; 256];
    ok_deep.push(0xC0);
    msgpack::validate(&ok_deep).expect("256 msgpack depth allowed");
    msgpack::parse(&ok_deep).expect("256 msgpack depth parsed");

    let mut too_deep = vec![0x91_u8; 257];
    too_deep.push(0xC0);
    assert_eq!(
        msgpack::validate(&too_deep).unwrap_err().code,
        ErrorCode::DepthLimitExceeded
    );
    assert_eq!(
        msgpack::parse(&too_deep).unwrap_err().code,
        ErrorCode::DepthLimitExceeded
    );
}

#[test]
fn csv_bom_headerless_wide_spill_and_large_escaped_coalescing() {
    // Headerless mode with UTF-8 BOM and CRLF/CR/trailing-comma cells.
    let raw_no_hdr = b"\xEF\xBB\xBFa,b\r\nc,\"d\"\"e\"\r1,";
    let opts_no_hdr = csv::ParseOptions {
        delimiter: b',',
        has_header: false,
    };
    csv::validate_with(raw_no_hdr, opts_no_hdr).expect("valid headerless csv");
    let doc = csv::parse_with(raw_no_hdr, opts_no_hdr).expect("parsed headerless csv");
    let root = doc.root().expect("root");
    assert_eq!(root.len(), 3);
    assert_eq!(
        root.at(1).and_then(|r| r.at(1)).and_then(|n| n.as_str()),
        Some("d\"e")
    );
    assert_eq!(
        root.at(2).and_then(|r| r.at(1)).and_then(|n| n.as_str()),
        Some("")
    );
    assert_eq!(csv::write_string(&doc), "a,b\nc,\"d\"\"e\"\n1,\n");

    // > 32 columns exercises HeaderCols inline-to-spill transition + > 128B doubled-quote coalescing.
    let headers: Vec<String> = (0..40).map(|i| format!("\"col\"\"{i}\"")).collect();
    let long_escaped = format!("\"{}\"", "abcdefgh\"\"".repeat(25));
    let mut vals: Vec<String> = (0..39).map(|i| i.to_string()).collect();
    vals.push(long_escaped);
    let wide_csv = format!("{}\n{}\n", headers.join(","), vals.join(","));

    csv::validate(wide_csv.as_bytes()).expect("valid 40-col escaped csv");
    let wdoc = csv::parse(wide_csv.as_bytes()).expect("parsed 40-col escaped csv");
    let row0 = wdoc.root().and_then(|r| r.at(0)).expect("row 0");
    assert_eq!(row0.get("col\"0").and_then(|n| n.as_str()), Some("0"));
    let expected_long = "abcdefgh\"".repeat(25);
    assert_eq!(
        row0.get("col\"39").and_then(|n| n.as_str()),
        Some(expected_long.as_str())
    );
}

#[test]
fn cross_format_int_canonicalization_lexbytes_dedup_and_binary_dict_keys() {
    let j5_doc =
        flexser::json5::parse(b"{hex: 0x10, plus: +500, neg_zero: -0}").expect("valid json5");
    let ben = bencode::write_bytes(&j5_doc);
    assert_eq!(ben, b"d3:hexi16e8:neg_zeroi0e4:plusi500ee");
    bencode::validate(&ben).expect("canonical bencode from json5");

    let mp = msgpack::write_bytes(&j5_doc);
    let mp_doc = msgpack::parse(&mp).expect("valid msgpack from json5");
    let mroot = mp_doc.root().expect("root");
    assert_eq!(mroot.get("hex").and_then(|n| n.as_i64()), Some(16));
    assert_eq!(mroot.get("plus").and_then(|n| n.as_i64()), Some(500));
    assert_eq!(mroot.get("neg_zero").and_then(|n| n.as_i64()), Some(0));

    // Duplicate-key JSON transcoded to Bencode deduplicates sorted keys (last-wins).
    let dup_json = flexser::json::parse(b"{\"k\": 1, \"a\": 9, \"k\": 2}").expect("dup json");
    let dup_ben = bencode::write_bytes(&dup_json);
    assert_eq!(dup_ben, b"d1:ai9e1:ki2ee");
    bencode::validate(&dup_ben).expect("deduped bencode valid");

    // Raw non-UTF-8 BEP-0003 dictionary keys validate, parse, and round-trip losslessly.
    let bin_key_ben = b"d1:\x80i7ee";
    bencode::validate(bin_key_ben).expect("binary key bencode valid");
    let bin_doc = bencode::parse(bin_key_ben).expect("binary key bencode parsed");
    assert_eq!(bencode::write_bytes(&bin_doc), bin_key_ben);
}
