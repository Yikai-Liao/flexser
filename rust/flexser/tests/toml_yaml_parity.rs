// SPDX-License-Identifier: MIT

//! Integration, zero-copy lifetime, cross-format JSON normalization, `Format::Auto` detection,
//! and single-pass UTF-8 tests for TOML v1.0.0 (`Format::Toml`) and YAML 1.2.2 (`Format::Yaml`).

use flexser::{ErrorCode, Format, NodeKind, json, toml, yaml};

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
fn toml_v1_tables_temporals_numbers_strings_and_zero_copy() {
    let sample = concat!(
        "\u{FEFF}# TOML v1.0.0 full feature sample\n",
        "title = 'flexser-toml'\n",
        "escaped = \"tab:\\tunicode:\\u03B1\\U0001F680\"\n",
        "ml_basic = \"\"\"\n",
        "alpha \\\n",
        "   beta\r\n",
        "\"\"quote\"\"\"\"\"\n",
        "ml_lit = '''raw ''literal'' slice'''\n",
        "dec_sep = -5_349_221\n",
        "hex_val = 0xdead_beef\n",
        "oct_val = 0o755\n",
        "bin_val = 0b1101_0110\n",
        "flt_val = 3.141_59e+2\n",
        "inf_val = -inf\n",
        "nan_val = +nan\n",
        "d_only = 2026-02-28\n",
        "t_only = 07:32:00.999999\n",
        "dt_local = 1979-05-27T07:32:00\n",
        "dt_offset = 1979-05-27 07:32:00-07:00\n",
        "inline_cfg = { host = 'edge.internal', tls.enabled = true }\n",
        "mixed_arr = [ 1, 'two', [3, 4,], ]\n",
        "\n",
        "[server.http]\n",
        "port = 8_080\n",
        "\n",
        "[server]\n",
        "workers = 4\n",
        "\n",
        "[[routes]]\n",
        "name = 'api-v1'\n",
        "[[routes]]\n",
        "name = 'api-v2'\n",
        "[routes.meta]\n",
        "auth = true\n",
    );
    let raw = sample.as_bytes();
    toml::validate(raw).expect("valid TOML v1.0.0");
    let doc = flexser::parse(raw, Format::Auto).expect("auto-detect TOML");
    assert_eq!(doc.format(), Format::Toml);

    let root = doc.root().expect("root table");
    assert_eq!(root.kind(), NodeKind::Object);

    let title = root.get("title").expect("title");
    assert_eq!(title.as_str(), Some("flexser-toml"));
    assert_ptr_inside(title.key(), raw);
    assert_ptr_inside(title.text(), raw);

    assert_eq!(
        root.get("escaped").and_then(|n| n.as_str()),
        Some("tab:\tunicode:α🚀")
    );
    assert_eq!(
        root.get("ml_basic").and_then(|n| n.as_str()),
        Some("alpha beta\n\"\"quote\"\"")
    );
    let ml_lit = root.get("ml_lit").expect("ml_lit");
    assert_eq!(ml_lit.as_str(), Some("raw ''literal'' slice"));
    assert_ptr_inside(ml_lit.text(), raw);

    assert_eq!(
        root.get("dec_sep").and_then(|n| n.as_i64()),
        Some(-5_349_221)
    );
    assert_eq!(
        root.get("hex_val").and_then(|n| n.as_i64()),
        Some(0xdead_beef)
    );
    assert_eq!(root.get("oct_val").and_then(|n| n.as_i64()), Some(0o755));
    assert_eq!(
        root.get("bin_val").and_then(|n| n.as_i64()),
        Some(0b1101_0110)
    );
    assert_eq!(root.get("flt_val").and_then(|n| n.as_f64()), Some(314.159));
    assert_eq!(
        root.get("inf_val").and_then(|n| n.as_f64()),
        Some(f64::NEG_INFINITY)
    );
    assert!(
        root.get("nan_val")
            .and_then(|n| n.as_f64())
            .is_some_and(f64::is_nan)
    );

    assert_eq!(root.get("d_only").map(|n| n.kind()), Some(NodeKind::Date));
    assert_eq!(root.get("t_only").map(|n| n.kind()), Some(NodeKind::Time));
    assert_eq!(
        root.get("dt_local").map(|n| n.kind()),
        Some(NodeKind::LocalDateTime)
    );
    assert_eq!(
        root.get("dt_offset").map(|n| n.kind()),
        Some(NodeKind::OffsetDateTime)
    );

    let inline_cfg = root.get("inline_cfg").expect("inline_cfg");
    assert_eq!(
        inline_cfg.get("host").and_then(|n| n.as_str()),
        Some("edge.internal")
    );
    assert_eq!(
        inline_cfg
            .get("tls")
            .and_then(|t| t.get("enabled"))
            .and_then(|n| n.as_bool()),
        Some(true)
    );

    let server = root.get("server").expect("server");
    assert_eq!(server.get("workers").and_then(|n| n.as_i64()), Some(4));
    assert_eq!(
        server
            .get("http")
            .and_then(|h| h.get("port"))
            .and_then(|n| n.as_i64()),
        Some(8080)
    );

    let routes = root.get("routes").expect("routes array of tables");
    assert_eq!(routes.len(), 2);
    assert_eq!(
        routes
            .at(1)
            .and_then(|r| r.get("meta"))
            .and_then(|m| m.get("auth"))
            .and_then(|n| n.as_bool()),
        Some(true)
    );

    let typed_json = toml::write_typed_json(&doc);
    json::validate(typed_json.as_bytes()).expect("typed_json must be valid JSON");
    let plain_json = json::write_string(&doc);
    json::validate(plain_json.as_bytes()).expect("transcoded JSON must be strict RFC 8259");

    let written_toml = toml::write_string(&doc);
    let reparsed = toml::parse(written_toml.as_bytes()).expect("reparse emitted TOML");
    assert_eq!(
        reparsed
            .root()
            .and_then(|r| r.get("hex_val"))
            .and_then(|n| n.as_i64()),
        Some(0xdead_beef)
    );
}

#[test]
fn toml_adversarial_conflicts_and_single_pass_utf8() {
    let invalid_samples: &[(&[u8], ErrorCode)] = &[
        // Duplicate key and table redefinition conflicts.
        (b"a = 1\na = 2\n", ErrorCode::InvalidSyntax),
        (b"[a]\nx = 1\n[a]\ny = 2\n", ErrorCode::InvalidSyntax),
        // Mutating an inline table via dotted key or header is forbidden in TOML 1.0.
        (b"a = { b = 1 }\n[a.c]\nx = 2\n", ErrorCode::InvalidSyntax),
        (
            b"t = { a = { b = 1 }, a.c = 2 }\n",
            ErrorCode::InvalidSyntax,
        ),
        // Trailing comma or newline inside inline table is forbidden in TOML 1.0.
        (b"t = { a = 1, }\n", ErrorCode::InvalidSyntax),
        (b"t = { a = 1\n}\n", ErrorCode::InvalidSyntax),
        // Reopening a dotted table from an earlier header scope.
        (
            b"[a]\nb.c = 1\n[other]\nx = 1\n[a.b]\nd = 2\n",
            ErrorCode::InvalidSyntax,
        ),
        // Forbidden escapes (`\/` and UTF-16 surrogates) and bare CR.
        (b"s = \"a\\/b\"\n", ErrorCode::InvalidEscape),
        (b"s = \"\\uD800\"\n", ErrorCode::InvalidEscape),
        (b"a = 1\rb = 2\n", ErrorCode::InvalidSyntax),
        // Invalid numbers and invalid calendar leap date (2025 is not a leap year).
        (b"n = 01\n", ErrorCode::InvalidSyntax),
        (b"n = 1__0\n", ErrorCode::InvalidSyntax),
        (b"n = .5\n", ErrorCode::InvalidSyntax),
        (b"n = 5.\n", ErrorCode::InvalidSyntax),
        (b"d = 2025-02-29\n", ErrorCode::InvalidSyntax),
        // Single-pass UTF-8: early syntax error before later invalid UTF-8 byte.
        (b"bad = \n# \xFF\n", ErrorCode::InvalidSyntax),
        (b"# bad \xFF\na = 1\n", ErrorCode::InvalidUtf8),
    ];

    for &(wire, expected_code) in invalid_samples {
        let v_err = toml::validate(wire).expect_err("TOML validate should reject");
        let p_err = toml::parse(wire).expect_err("TOML parse should reject");
        assert_eq!(
            v_err.code, expected_code,
            "unexpected TOML validate code on {wire:?}"
        );
        assert_eq!(
            p_err.code, expected_code,
            "unexpected TOML parse code on {wire:?}"
        );
    }
}

#[test]
fn yaml_core_schema_anchors_merges_blocks_and_zero_copy() {
    let zero_copy_yaml = concat!(
        "service: flexser-gateway\n",
        "retries: 3\n",
        "enabled: true\n",
    )
    .as_bytes();
    let zdoc = flexser::parse(zero_copy_yaml, Format::Auto).expect("auto-detect YAML");
    assert_eq!(zdoc.format(), Format::Yaml);
    assert_eq!(
        zdoc.arena_bytes_used(),
        0,
        "single-line plain YAML scalars and keys must borrow zero-copy"
    );
    let zr = zdoc.root().expect("yaml root");
    let svc = zr.get("service").expect("service");
    assert_ptr_inside(svc.key(), zero_copy_yaml);
    assert_ptr_inside(svc.text(), zero_copy_yaml);

    let full_yaml = concat!(
        "%YAML 1.2\n",
        "%TAG !e! tag:example.com,2026:\n",
        "---\n",
        "defaults: &base\n",
        "  host: internal.mesh\n",
        "  timeout: 0x1e\n",
        "  mode: 0o14\n",
        "override_map: &over\n",
        "  host: override.mesh\n",
        "  extra: ~ \n",
        "production:\n",
        "  <<: [*over, *base, { inline_flag: True }]\n",
        "  timeout: 99\n",
        "literal_clip: |\n",
        "  line one\n",
        "  line two\n",
        "folded_strip: >-\n",
        "  folded\n",
        "  paragraph\n",
        "\n",
        "    indented keep\n",
        "dq_escaped: \"alpha\\n\\x42\\u03B2\\U0001F680\\_end\"\n",
        "sq_escaped: 'it''s fine'\n",
        "tagged_str: !!str 12345\n",
        "custom_tag: !e!widget gizmo\n",
        "special_floats: [.inf, -.Inf, .NaN]\n",
        "flow_compact: [first: 10, second: 20]\n",
        "...\n",
    );
    let raw = full_yaml.as_bytes();
    yaml::validate(raw).expect("valid YAML 1.2.2");
    let doc = yaml::parse(raw).expect("parse YAML 1.2.2");
    let root = doc.root().expect("root mapping");

    let prod = root.get("production").expect("production");
    assert_eq!(
        prod.get("host").and_then(|n| n.as_str()),
        Some("override.mesh")
    );
    assert_eq!(prod.get("timeout").and_then(|n| n.as_i64()), Some(99));
    assert_eq!(prod.get("mode").and_then(|n| n.as_i64()), Some(12));
    assert_eq!(prod.get("extra").map(|n| n.kind()), Some(NodeKind::Null));
    assert_eq!(
        prod.get("inline_flag").and_then(|n| n.as_bool()),
        Some(true)
    );

    assert_eq!(
        root.get("literal_clip").and_then(|n| n.as_str()),
        Some("line one\nline two\n")
    );
    assert_eq!(
        root.get("folded_strip").and_then(|n| n.as_str()),
        Some("folded paragraph\n\n  indented keep")
    );
    assert_eq!(
        root.get("dq_escaped").and_then(|n| n.as_str()),
        Some("alpha\nBβ🚀\u{00A0}end")
    );
    assert_eq!(
        root.get("sq_escaped").and_then(|n| n.as_str()),
        Some("it's fine")
    );
    assert_eq!(
        root.get("tagged_str").map(|n| (n.kind(), n.as_str())),
        Some((NodeKind::String, Some("12345")))
    );
    assert_eq!(
        root.get("custom_tag").and_then(|n| n.as_str()),
        Some("gizmo")
    );

    let sf = root.get("special_floats").expect("special_floats");
    assert_eq!(sf.at(0).and_then(|n| n.as_f64()), Some(f64::INFINITY));
    assert_eq!(sf.at(1).and_then(|n| n.as_f64()), Some(f64::NEG_INFINITY));
    assert!(sf.at(2).and_then(|n| n.as_f64()).is_some_and(f64::is_nan));

    let fc = root.get("flow_compact").expect("flow_compact");
    assert_eq!(
        fc.at(0)
            .and_then(|m| m.get("first"))
            .and_then(|n| n.as_i64()),
        Some(10)
    );

    // Transcode YAML (including 0x, 0o, .inf, .NaN) to strict RFC 8259 JSON.
    let as_json = json::write_string(&doc);
    json::validate(as_json.as_bytes()).expect("YAML -> JSON must be strict RFC 8259");

    // YAML writer round-trip.
    let emitted_yaml = yaml::write_string(&doc);
    let reparsed = yaml::parse(emitted_yaml.as_bytes()).expect("reparse emitted YAML");
    assert_eq!(
        reparsed
            .root()
            .and_then(|r| r.get("production"))
            .and_then(|p| p.get("timeout"))
            .and_then(|n| n.as_i64()),
        Some(99)
    );
}

#[test]
fn yaml_adversarial_rejections_and_all_17_formats_wired() {
    let invalid_samples: &[(&[u8], ErrorCode)] = &[
        // Duplicate explicit YAML mapping key.
        (b"a: 1\na: 2\n", ErrorCode::InvalidSyntax),
        (b"{ a: 1, a: 2 }\n", ErrorCode::InvalidSyntax),
        // Unknown or cyclic self-referential YAML alias.
        (b"a: *missing\n", ErrorCode::InvalidSyntax),
        (b"a: &self\n  child: *self\n", ErrorCode::InvalidSyntax),
        // Directives without mandatory '---'.
        (b"%YAML 1.2\na: 1\n", ErrorCode::InvalidSyntax),
        // Tab indentation for block collection.
        (b"root:\n\t- bad_tab\n", ErrorCode::InvalidSyntax),
        // Mismatched core tag and UTF-16 surrogate escape.
        (b"x: !!int not_an_int\n", ErrorCode::InvalidSyntax),
        (b"s: \"\\uD800\"\n", ErrorCode::InvalidEscape),
        // Single-pass UTF-8: early syntax error before later invalid UTF-8 byte.
        (b"{ a: 1, a: 2 }\n# \xFF\n", ErrorCode::InvalidSyntax),
        (b"# bad \xFF\na: 1\n", ErrorCode::InvalidUtf8),
    ];

    for &(wire, expected_code) in invalid_samples {
        let v_err = yaml::validate(wire).expect_err("YAML validate should reject");
        let p_err = yaml::parse(wire).expect_err("YAML parse should reject");
        assert_eq!(
            v_err.code, expected_code,
            "unexpected YAML validate code on {wire:?}"
        );
        assert_eq!(
            p_err.code, expected_code,
            "unexpected YAML parse code on {wire:?}"
        );
    }

    // Verify all 17 Format discriminants are wired without "not yet wired" stubs.
    let wire_samples: &[(Format, &[u8])] = &[
        (Format::Auto, b"{\"k\":1}"),
        (Format::Xml, b"<r/>"),
        (Format::Json, b"{\"k\":1}"),
        (Format::Toml, b"k = 1\n"),
        (Format::Yaml, b"k: 1\n"),
        (Format::Ini, b"[s]\nk=1\n"),
        (Format::Env, b"K=1\n"),
        (Format::Bencode, b"d1:ki1ee"),
        (Format::MsgPack, &[0x81, 0xA1, b'k', 0x01]),
        (Format::Properties, b"k=1\n"),
        (Format::GitConfig, b"[core]\n\tbare = true\n"),
        (Format::Deb822, b"Package: flexser\n"),
        (Format::Csv, b"a,b\n1,2\n"),
        (Format::Json5, b"{ k: +1, }"),
        (Format::Hjson, b"k: 1\n"),
        (Format::Ndjson, b"{\"k\":1}\n"),
    ];
    for &(fmt, wire) in wire_samples {
        flexser::validate(wire, fmt).unwrap_or_else(|e| panic!("{fmt:?} validate failed: {e}"));
        let _ = flexser::parse(wire, fmt).unwrap_or_else(|e| panic!("{fmt:?} parse failed: {e}"));
    }
    assert!(flexser::validate(b"", Format::Arrow).is_err());
}
