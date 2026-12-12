// SPDX-License-Identifier: MIT

//! Integration, zero-copy lifetime, cross-format emission, and single-pass UTF-8 tests
//! for ECMA-51 `Format::Json5` and `Format::Hjson`.

use flexser::{ErrorCode, Format, NodeKind, ScopedKeyTable, hjson, json, json5};

fn assert_ptr_inside(slice: &str, backing: &[u8]) {
    let base = backing.as_ptr() as usize;
    let end = base + backing.len();
    let p = slice.as_ptr() as usize;
    assert!(
        p >= base && p + slice.len() <= end,
        "expected zero-copy slice {slice:?} to point inside input buffer"
    );
}

#[test]
fn json5_ecma51_grammar_and_zero_copy_borrows() {
    let sample = concat!(
        "\u{FEFF}// leading comment\u{2028}",
        "/* block\n comment */\u{00A0}{\u{2003}",
        "$host: 'edge.internal',\n",
        "_port: +8443,\n",
        "café: 'arabica',\n",
        "\\u0061lpha: 'escaped\\':\\x41\\x42\\v\\0\\\njoined\\\r\nline',\n",
        "ctrl: 'bell:\x07',\n",
        "hex_pos: 0xFF,\n",
        "hex_neg: -0x10,\n",
        "hex_u64_max: 0xFFFFFFFFFFFFFFFF,\n",
        "hex_wide: 0x10000000000000000,\n",
        "lead_dot: .5,\n",
        "neg_lead_dot: -.25,\n",
        "trail_dot: 5.,\n",
        "trail_dot_exp: 5.e2,\n",
        "inf_pos: Infinity,\n",
        "inf_plus: +Infinity,\n",
        "inf_neg: -Infinity,\n",
        "not_num: NaN,\n",
        "items: [1, 2, 3,],\n",
        "\u{3000}}\n",
    );
    let raw = sample.as_bytes();
    json5::validate(raw).expect("valid JSON5");
    flexser::validate(raw, Format::Json5).expect("unified JSON5 validate");

    let doc = flexser::parse(raw, Format::Json5).expect("parse JSON5");
    assert_eq!(doc.format(), Format::Json5);
    let root = doc.root().expect("root object");
    assert_eq!(root.kind(), NodeKind::Object);

    let host = root.get("$host").expect("$host");
    assert_eq!(host.as_str(), Some("edge.internal"));
    assert_ptr_inside(host.key(), raw);
    assert_ptr_inside(host.text(), raw);

    assert_eq!(root.get("_port").and_then(|n| n.as_i64()), Some(8443));
    assert_eq!(root.get("café").and_then(|n| n.as_str()), Some("arabica"));
    assert_eq!(
        root.get("alpha").and_then(|n| n.as_str()),
        Some("escaped':AB\x0B\0joinedline")
    );
    assert_eq!(root.get("ctrl").and_then(|n| n.as_str()), Some("bell:\x07"));
    assert_eq!(root.get("hex_pos").and_then(|n| n.as_i64()), Some(255));
    assert_eq!(root.get("hex_neg").and_then(|n| n.as_i64()), Some(-16));
    assert_eq!(
        root.get("hex_u64_max").and_then(|n| n.as_u64()),
        Some(u64::MAX)
    );
    assert_eq!(
        root.get("hex_u64_max").and_then(|n| n.as_f64()),
        Some(u64::MAX as f64)
    );
    assert_eq!(
        root.get("hex_wide").and_then(|n| n.as_f64()),
        Some(18_446_744_073_709_551_616.0)
    );
    assert_eq!(root.get("lead_dot").and_then(|n| n.as_f64()), Some(0.5));
    assert_eq!(
        root.get("neg_lead_dot").and_then(|n| n.as_f64()),
        Some(-0.25)
    );
    assert_eq!(root.get("trail_dot").and_then(|n| n.as_f64()), Some(5.0));
    assert_eq!(
        root.get("trail_dot_exp").and_then(|n| n.as_f64()),
        Some(500.0)
    );
    assert_eq!(
        root.get("inf_pos").and_then(|n| n.as_f64()),
        Some(f64::INFINITY)
    );
    assert_eq!(
        root.get("inf_plus").and_then(|n| n.as_f64()),
        Some(f64::INFINITY)
    );
    assert_eq!(
        root.get("inf_neg").and_then(|n| n.as_f64()),
        Some(f64::NEG_INFINITY)
    );
    assert!(
        root.get("not_num")
            .and_then(|n| n.as_f64())
            .is_some_and(f64::is_nan)
    );
    assert_eq!(root.get("items").map(|n| n.len()), Some(3));

    let mut table = ScopedKeyTable::new();
    for ch in root.children() {
        let k = ch.key().as_bytes();
        assert!(table.insert_unique(k, 0, k.len()));
    }
    assert!(!table.insert_unique(b"alpha", 0, 5));

    // Lossless JSON5 round-trip preserves NaN, Infinity, and exact values.
    let emitted_j5 = json5::write_string(&doc);
    let reparsed_j5 = json5::parse(emitted_j5.as_bytes()).expect("reparse JSON5");
    let r5 = reparsed_j5.root().expect("reparsed root");
    assert_eq!(r5.get("hex_pos").and_then(|n| n.as_i64()), Some(255));
    assert_eq!(
        r5.get("inf_neg").and_then(|n| n.as_f64()),
        Some(f64::NEG_INFINITY)
    );
    assert!(
        r5.get("not_num")
            .and_then(|n| n.as_f64())
            .is_some_and(f64::is_nan)
    );

    // Cross-format emission into strict RFC 8259 JSON normalizes hex/dots/NaN/Infinity cleanly.
    let emitted_json = json::write_string(&doc);
    json::validate(emitted_json.as_bytes()).expect("normalized JSON must be strict RFC 8259");
    let as_json = json::parse(emitted_json.as_bytes()).expect("parse normalized JSON");
    let jr = as_json.root().expect("json root");
    assert_eq!(jr.get("_port").and_then(|n| n.as_i64()), Some(8443));
    assert_eq!(jr.get("hex_neg").and_then(|n| n.as_i64()), Some(-16));
    assert_eq!(jr.get("neg_lead_dot").and_then(|n| n.as_f64()), Some(-0.25));
    assert_eq!(jr.get("trail_dot").map(|n| n.kind()), Some(NodeKind::Float));
    assert_eq!(jr.get("inf_pos").map(|n| n.kind()), Some(NodeKind::Null));
}

#[test]
fn json5_adversarial_rejections_and_single_pass_utf8() {
    let invalid_samples: &[(&[u8], ErrorCode)] = &[
        (b"{ a: '\\01' }", ErrorCode::InvalidEscape),
        (b"{ a: '\\7' }", ErrorCode::InvalidEscape),
        (b"{ a: '\\x4G' }", ErrorCode::InvalidEscape),
        (b"/* unclosed comment", ErrorCode::UnclosedComment),
        (b"{ 123bad: 1 }", ErrorCode::InvalidSyntax),
        (b"{ \\u0030bad: 1 }", ErrorCode::InvalidSyntax),
        (b"{ a: 0x }", ErrorCode::InvalidNumber),
        (b"{ a: + }", ErrorCode::InvalidNumber),
        (b"{ a: . }", ErrorCode::InvalidNumber),
        (b"{ a: -. }", ErrorCode::InvalidNumber),
        (b"{ a: InfinityX }", ErrorCode::InvalidNumber),
        (b"{ a: NaN1 }", ErrorCode::InvalidNumber),
        // Single-pass incremental UTF-8: syntax error precedes invalid UTF-8 byte.
        (b"{ bad !, tail: \"\xFF\" }", ErrorCode::InvalidSyntax),
        // Invalid UTF-8 inside comments must still be caught.
        (b"// bad \xFF\n{ a: 1 }", ErrorCode::InvalidUtf8),
        (b"/* bad \xFF */ { a: 1 }", ErrorCode::InvalidUtf8),
    ];

    for &(wire, expected_code) in invalid_samples {
        let v_err = json5::validate(wire).expect_err("validate should reject");
        let p_err = json5::parse(wire).expect_err("parse should reject");
        assert_eq!(
            v_err.code, expected_code,
            "unexpected validate code on {wire:?}"
        );
        assert_eq!(
            p_err.code, expected_code,
            "unexpected parse code on {wire:?}"
        );
    }
}

#[test]
fn hjson_braceless_multiline_quoteless_and_zero_copy() {
    // Purely zero-copy Hjson sample (no escapes and single-line '''...''').
    let zero_copy_wire = concat!(
        "# service config\n",
        "service name: flexser-router\n",
        "port\t: 8080\n",
        "endpoint: https://example.com:8443/v1#live   \n",
        "inline_ml: '''exact inline slice'''\n",
        "enabled: true\n",
        "disabled: false\n",
        "empty_val: null\n",
        "ratio: -3.5\n",
        "unit_str: 42px\n",
        "quoted_bool: \"true\"\n",
        "tags: [\n",
        "  alpha\n",
        "  beta   \n",
        "  'gamma' // inline comment after quoted element\n",
        "]\n",
    )
    .as_bytes();

    hjson::validate(zero_copy_wire).expect("valid Hjson");
    let zdoc = flexser::parse(zero_copy_wire, Format::Hjson).expect("parse zero-copy Hjson");
    assert_eq!(zdoc.format(), Format::Hjson);
    assert_eq!(
        zdoc.arena_bytes_used(),
        0,
        "unescaped Hjson keys, URLs, and single-line ''' strings must borrow zero-copy"
    );

    let zroot = zdoc.root().expect("braceless root object");
    assert_eq!(zroot.kind(), NodeKind::Object);
    let svc = zroot.get("service name").expect("service name");
    assert_eq!(svc.as_str(), Some("flexser-router"));
    assert_ptr_inside(svc.key(), zero_copy_wire);
    assert_ptr_inside(svc.text(), zero_copy_wire);

    assert_eq!(zroot.get("port").and_then(|n| n.as_i64()), Some(8080));
    assert_eq!(
        zroot.get("endpoint").and_then(|n| n.as_str()),
        Some("https://example.com:8443/v1#live")
    );
    assert_eq!(
        zroot.get("inline_ml").and_then(|n| n.as_str()),
        Some("exact inline slice")
    );
    assert_eq!(zroot.get("enabled").and_then(|n| n.as_bool()), Some(true));
    assert_eq!(zroot.get("disabled").and_then(|n| n.as_bool()), Some(false));
    assert_eq!(
        zroot.get("empty_val").map(|n| n.kind()),
        Some(NodeKind::Null)
    );
    assert_eq!(zroot.get("ratio").and_then(|n| n.as_f64()), Some(-3.5));
    assert_eq!(zroot.get("unit_str").and_then(|n| n.as_str()), Some("42px"));
    assert_eq!(
        zroot.get("quoted_bool").and_then(|n| n.as_str()),
        Some("true")
    );
    let tags = zroot.get("tags").expect("tags array");
    assert_eq!(tags.len(), 3);
    assert_eq!(tags.at(0).and_then(|n| n.as_str()), Some("alpha"));
    assert_eq!(tags.at(1).and_then(|n| n.as_str()), Some("beta"));
    assert_eq!(tags.at(2).and_then(|n| n.as_str()), Some("gamma"));

    // Dedented multiline '''...''' with CRLF normalization + lossless writer round-trip.
    let multiline_wire = concat!(
        "\u{FEFF}{\n",
        "  poem:\n",
        "  '''\r\n",
        "  first line\r\n",
        "    indented second\r\n",
        "  '''\n",
        "  'special:key': 'raw\ttab'\n",
        "}\n",
    )
    .as_bytes();

    let mdoc = hjson::parse(multiline_wire).expect("parse multiline Hjson");
    let mroot = mdoc.root().expect("root");
    assert_eq!(
        mroot.get("poem").and_then(|n| n.as_str()),
        Some("first line\n  indented second")
    );
    assert_eq!(
        mroot.get("special:key").and_then(|n| n.as_str()),
        Some("raw\ttab")
    );

    let written = hjson::write_string(&mdoc);
    let roundtrip = hjson::parse(written.as_bytes()).expect("roundtrip Hjson");
    let rroot = roundtrip.root().expect("roundtrip root");
    assert_eq!(
        rroot.get("poem").and_then(|n| n.as_str()),
        Some("first line\n  indented second")
    );
    assert_eq!(
        rroot.get("special:key").and_then(|n| n.as_str()),
        Some("raw\ttab")
    );
}

#[test]
fn hjson_adversarial_edge_cases() {
    let invalid_samples: &[(&[u8], ErrorCode)] = &[
        // Unclosed comment after ':' in braceless root must fail, never parse as bare string.
        (b"foo: /* unclosed", ErrorCode::UnclosedComment),
        (b"\"foo\" /* unclosed", ErrorCode::UnclosedComment),
        // Internal tab inside quoteless key is forbidden inside braced or braceless objects.
        (b"{ fo\to: 1 }\n", ErrorCode::InvalidSyntax),
        (b"a: 1\nfo\to: 2\n", ErrorCode::InvalidSyntax),
        // Multiline ''' string cannot be an object key.
        (b"{ '''k''': 1 }", ErrorCode::InvalidSyntax),
        // Unclosed ''' multiline string.
        (b"msg: '''\nhello", ErrorCode::UnclosedQuote),
        // Stray '}' in braceless root object.
        (b"a: 1\n}", ErrorCode::InvalidSyntax),
        // Single-pass UTF-8: early syntax error before later invalid UTF-8 byte.
        (b"[\n  ,\n  \"\xFF\"\n]", ErrorCode::InvalidSyntax),
        // Invalid UTF-8 inside '#' comment.
        (b"# bad \xFF\na: 1\n", ErrorCode::InvalidUtf8),
    ];

    for &(wire, expected_code) in invalid_samples {
        let v_err = hjson::validate(wire).expect_err("Hjson validate should reject");
        let p_err = hjson::parse(wire).expect_err("Hjson parse should reject");
        assert_eq!(
            v_err.code, expected_code,
            "unexpected Hjson validate code on {wire:?}"
        );
        assert_eq!(
            p_err.code, expected_code,
            "unexpected Hjson parse code on {wire:?}"
        );
    }
}
