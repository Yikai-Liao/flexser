// SPDX-License-Identifier: MIT

//! Integration tests verifying read-only compiled XPath and single-pass zero-copy line, section,
//! stanza, and RFC 4180 CSV tabular dialects in Safe Rust.

use flexser::{
    CompiledXPath, ErrorCode, Format, NodeKind, csv, deb822, env, gitconfig, ini, json, parse,
    properties, validate, xml, xpath, xpath_count,
};

fn assert_slice_inside(slice: &str, backing: &[u8]) {
    let base = backing.as_ptr() as usize;
    let end = base + backing.len();
    let ptr = slice.as_ptr() as usize;
    assert!(
        ptr >= base && ptr + slice.len() <= end,
        "expected zero-copy slice {slice:?} inside input buffer"
    );
}

#[test]
fn compiled_xpath_queries_ordered_predicates_and_invalid_syntax() {
    let raw = br#"<catalog region="apac" tier="gold">
        <book lang="en"><title>Systems</title><author>Ada</author></book>
        <book id="b2" lang="zh"><title>Rust</title><author>Lin</author></book>
        <book id="b3" lang="en"><title>Compilers</title><author>Ken</author></book>
    </catalog>"#;
    let doc = xml::parse(raw).expect("valid xml");
    assert_eq!(doc.arena_bytes_used(), 0);

    // Written-order predicates: book[1] has no @id, so book[1][@id] must be empty,
    // whereas book[@id][1] selects b2.
    assert!(xpath(&doc, "/catalog/book[1][@id]").unwrap().is_empty());
    let first_with_id = xpath(&doc, "/catalog/book[@id][1]").unwrap();
    assert_eq!(first_with_id.len(), 1);
    assert_eq!(first_with_id[0].node.attr("id"), Some("b2"));

    // Explicit axis works and missing node test after axis:: returns InvalidXPath (never panics).
    assert_eq!(xpath(&doc, "/catalog/child::book").unwrap().len(), 3);
    assert_eq!(
        CompiledXPath::compile("/catalog/child::").unwrap_err().code,
        ErrorCode::InvalidXPath
    );

    // Attribute selector predicates & rejection of trailing steps / element-only predicates.
    assert!(xpath(&doc, "/catalog/@region[2]").unwrap().is_empty());
    let second_wild = xpath(&doc, "/catalog/@*[2]").unwrap();
    assert_eq!(second_wild.len(), 1);
    assert_eq!(second_wild[0].attr_value, "gold");
    assert_eq!(
        CompiledXPath::compile("/catalog/@region/sub")
            .unwrap_err()
            .code,
        ErrorCode::InvalidXPath
    );
    assert_eq!(
        CompiledXPath::compile("/catalog/@region[@x]")
            .unwrap_err()
            .code,
        ErrorCode::InvalidXPath
    );

    let by_child = xpath(&doc, "//book[title='Rust']").expect("child text predicate");
    assert_eq!(by_child.len(), 1);
    assert_eq!(by_child[0].node.attr("lang"), Some("zh"));

    let en_langs = xpath(&doc, "//book[@lang='en']/@id").expect("attr selector");
    let ids: Vec<&str> = en_langs.iter().map(|h| h.attr_value).collect();
    assert_eq!(ids, vec!["b3"]);
    assert!(en_langs.iter().all(|h| h.is_attribute));

    let sibs =
        xpath(&doc, "/catalog/book[1]/following-sibling::book/@id").expect("following-sibling");
    let sib_ids: Vec<&str> = sibs.iter().map(|h| h.attr_value).collect();
    assert_eq!(sib_ids, vec!["b2", "b3"]);

    let parent = xpath(&doc, "//title[.='Compilers']/..").expect("parent axis");
    assert_eq!(parent.len(), 1);
    assert_eq!(parent[0].node.attr("id"), Some("b3"));

    let compiled = CompiledXPath::compile("count(//book[contains(@id, 'b')])").unwrap();
    assert!(compiled.is_count());
    assert_eq!(compiled.count(&doc), 2);
    assert_eq!(xpath_count(&doc, "//book[@lang='en']").unwrap(), 2);
    assert_eq!(doc.arena_bytes_used(), 0);

    assert_eq!(
        CompiledXPath::compile("").unwrap_err().code,
        ErrorCode::InvalidXPath
    );
    assert_eq!(
        CompiledXPath::compile("/catalog/book[0]").unwrap_err().code,
        ErrorCode::InvalidXPath
    );
    assert_eq!(
        CompiledXPath::compile("/catalog/").unwrap_err().code,
        ErrorCode::InvalidXPath
    );
}

#[test]
fn ini_roundtrip_types_quoted_keys_depth_bounds_and_wide_sections() {
    let raw = b"global_mode = true ; inline comment\nstr_bool = \"true\"\n\"a=b\" = 7\n[db]\nhost = 127.0.0.1\n[db.pool]\nmax = 32\n[db]\nport = 5432\nratio = 0.75\n";
    validate(raw, Format::Ini).expect("valid ini");
    let doc = parse(raw, Format::Ini).expect("parsed ini");
    assert_eq!(doc.format(), Format::Ini);
    assert_eq!(doc.arena_bytes_used(), 0);

    let root = doc.root().unwrap();
    assert_eq!(
        root.get("global_mode").and_then(|n| n.as_bool()),
        Some(true)
    );
    assert_eq!(
        root.get("str_bool").map(|n| n.kind()),
        Some(NodeKind::String)
    );
    assert_eq!(root.get("str_bool").and_then(|n| n.as_str()), Some("true"));
    assert_eq!(root.get("a=b").and_then(|n| n.as_i64()), Some(7));

    let db = root.get("db").expect("db section");
    let host = db.get("host").and_then(|n| n.as_str()).unwrap();
    assert_eq!(host, "127.0.0.1");
    assert_slice_inside(host, raw);
    assert_eq!(db.get("port").and_then(|n| n.as_i64()), Some(5432));
    assert_eq!(db.get("ratio").and_then(|n| n.as_f64()), Some(0.75));
    assert_eq!(
        db.get("pool")
            .and_then(|p| p.get("max"))
            .and_then(|n| n.as_i64()),
        Some(32)
    );

    // Round-trip preserves nested [db.pool], string "true" vs boolean true, and quoted "a=b" key.
    let out = ini::write_string(&doc);
    let reparsed = ini::parse(out.as_bytes()).expect("roundtrip ini");
    let rroot = reparsed.root().unwrap();
    assert_eq!(
        rroot.get("global_mode").and_then(|n| n.as_bool()),
        Some(true)
    );
    assert_eq!(
        rroot.get("str_bool").map(|n| n.kind()),
        Some(NodeKind::String)
    );
    assert_eq!(rroot.get("str_bool").and_then(|n| n.as_str()), Some("true"));
    assert_eq!(rroot.get("a=b").and_then(|n| n.as_i64()), Some(7));
    let rdb = rroot.get("db").expect("reparsed db");
    assert_eq!(rdb.get("port").and_then(|n| n.as_i64()), Some(5432));
    assert_eq!(
        rdb.get("pool")
            .and_then(|p| p.get("max"))
            .and_then(|n| n.as_i64()),
        Some(32)
    );

    // Bounded section depth (256 allowed, 257 rejected) + iterative writer safety.
    let ok_sec = format!("[{}]\nk = 1\n", vec!["s"; 256].join("."));
    let deep_doc = ini::parse(ok_sec.as_bytes()).expect("256 dotted depth allowed");
    let deep_out = ini::write_string(&deep_doc);
    assert!(ini::validate(deep_out.as_bytes()).is_ok());

    let too_deep = format!("[{}]\nk = 1\n", vec!["s"; 257].join("."));
    assert_eq!(
        ini::validate(too_deep.as_bytes()).unwrap_err().code,
        ErrorCode::DepthLimitExceeded
    );

    // Wide section O(K) indexed lookup + reopened section resolution.
    let mut wide = String::from("[wide]\n");
    for i in 0..2500 {
        wide.push_str(&format!("key_{i} = {i}\n"));
    }
    wide.push_str("[other]\nx = 1\n[wide]\nkey_2499 = 9999\n");
    let wdoc = ini::parse(wide.as_bytes()).expect("wide ini");
    assert_eq!(
        wdoc.root()
            .unwrap()
            .get("wide")
            .and_then(|w| w.get("key_2499"))
            .and_then(|n| n.as_i64()),
        Some(9999)
    );
}

#[test]
fn dotenv_and_properties_zero_copy_surrogates_and_lossless_writers() {
    let clean_env =
        b"HOST=\"internal\"\nTOKEN=abc#def # trailing comment\nEMPTY= # empty before comment\n";
    let cdoc = env::parse(clean_env).expect("clean env");
    assert_eq!(cdoc.arena_bytes_used(), 0);
    let croot = cdoc.root().unwrap();
    let host = croot.get("HOST").and_then(|n| n.as_str()).unwrap();
    assert_eq!(host, "internal");
    assert_slice_inside(host, clean_env);
    let tok = croot.get("TOKEN").and_then(|n| n.as_str()).unwrap();
    assert_eq!(tok, "abc#def");
    assert_slice_inside(tok, clean_env);
    assert_eq!(croot.get("EMPTY").and_then(|n| n.as_str()), Some(""));

    let env_raw = b"export SERVICE_HOST=api.internal\n\"SERVICE NAME\"=api\nexport=literal_key\nMSG=\"line1\\nline2\"\n";
    let edoc = env::parse(env_raw).expect("parsed env");
    let env_serialized = env::write_string(&edoc);
    let edoc2 = env::parse(env_serialized.as_bytes()).expect("roundtrip env");
    let eroot2 = edoc2.root().unwrap();
    assert_eq!(
        eroot2.get("SERVICE_HOST").and_then(|n| n.as_str()),
        Some("api.internal")
    );
    assert_eq!(
        eroot2.get("SERVICE NAME").and_then(|n| n.as_str()),
        Some("api")
    );
    assert_eq!(
        eroot2.get("export").and_then(|n| n.as_str()),
        Some("literal_key")
    );
    assert_eq!(
        eroot2.get("MSG").and_then(|n| n.as_str()),
        Some("line1\nline2")
    );
    assert!(env::validate(b"BAD=val\0nul").is_err());

    // Properties: leading '#' key, leading value space, surrogate pair \uD83D\uDE80, and lone surrogate error.
    let prop_raw = b"! Java properties\napp.name=flexser\n\\#key=\\ value\nrocket=\\uD83D\\uDE80\n";
    let pdoc = properties::parse(prop_raw).expect("parsed properties");
    let proot = pdoc.root().unwrap();
    let app = proot.get("app.name").and_then(|n| n.as_str()).unwrap();
    assert_eq!(app, "flexser");
    assert_slice_inside(app, prop_raw);
    assert_eq!(proot.get("#key").and_then(|n| n.as_str()), Some(" value"));
    assert_eq!(
        proot.get("rocket").and_then(|n| n.as_str()),
        Some("\u{1F680}")
    );

    let prop_out = properties::write_string(&pdoc);
    assert!(prop_out.contains("app.name=flexser\n"));
    let pdoc2 = properties::parse(prop_out.as_bytes()).expect("roundtrip properties");
    assert_eq!(
        pdoc2.root().unwrap().get("#key").and_then(|n| n.as_str()),
        Some(" value")
    );

    // Shared UTF-16 escape authority parity across JSON and Java properties
    assert_eq!(
        json::parse(br#"{"r":"\uD83D\uDE80"}"#)
            .unwrap()
            .root()
            .unwrap()
            .get("r")
            .and_then(|n| n.as_str()),
        Some("\u{1F680}")
    );
    assert_eq!(
        properties::validate(b"bad=\\uD800\n").unwrap_err().code,
        ErrorCode::InvalidEscape
    );
    assert_eq!(
        json::validate(br#"{"bad":"\uD800"}"#).unwrap_err().code,
        ErrorCode::InvalidEscape
    );
}

#[test]
fn gitconfig_and_deb822_roundtrip_and_stanzas() {
    let gc_raw = b"[user]\n\tname = Yikai\n[Core]\n\tBare\n\teditor = \"tool;arg\"\n[remote \"sub\\\"q\\\\p\"]\n\turl = https://github.com/Yikai-Liao/flexser.git\n";
    gitconfig::validate(gc_raw).expect("valid gitconfig");
    let gdoc = gitconfig::parse(gc_raw).expect("parsed gitconfig");
    let groot = gdoc.root().unwrap();
    let uname = groot
        .get("user")
        .and_then(|u| u.get("name"))
        .and_then(|n| n.as_str())
        .unwrap();
    assert_eq!(uname, "Yikai");
    assert_slice_inside(uname, gc_raw);
    assert_eq!(
        groot
            .get("core")
            .and_then(|c| c.get("editor"))
            .and_then(|n| n.as_str()),
        Some("tool;arg")
    );
    assert_eq!(
        groot
            .get("remote.sub\"q\\p")
            .and_then(|r| r.get("url"))
            .and_then(|n| n.as_str()),
        Some("https://github.com/Yikai-Liao/flexser.git")
    );

    let gc_out = gitconfig::write_string(&gdoc);
    let gdoc2 = gitconfig::parse(gc_out.as_bytes()).expect("roundtrip gitconfig");
    let groot2 = gdoc2.root().unwrap();
    assert_eq!(
        groot2
            .get("core")
            .and_then(|c| c.get("editor"))
            .and_then(|n| n.as_str()),
        Some("tool;arg")
    );
    assert_eq!(
        groot2
            .get("remote.sub\"q\\p")
            .and_then(|r| r.get("url"))
            .and_then(|n| n.as_str()),
        Some("https://github.com/Yikai-Liao/flexser.git")
    );

    let deb_raw = b"Package: flexser\nVersion: 0.1.0\nDescription: Polyglot engine\n# comment inside folded value\n Zero-copy 16-byte tape.\n\nPackage: flexser-cli\nArchitecture: arm64\n";
    let ddoc = deb822::parse(deb_raw).expect("parsed deb822");
    let droot = ddoc.root().unwrap();
    assert_eq!(droot.len(), 2);
    assert_eq!(
        droot
            .at(0)
            .and_then(|p| p.get("Description"))
            .and_then(|n| n.as_str()),
        Some("Polyglot engine\n Zero-copy 16-byte tape.")
    );
}

#[test]
fn csv_width_bounds_duplicate_headers_ascii_delimiters_and_single_pass_utf8() {
    let clean_csv = b"name,role,city\nada,engineer,\"san jose\"\nlin,,\n";
    csv::validate(clean_csv).expect("valid csv");
    let cdoc = csv::parse(clean_csv).expect("parsed csv");
    assert_eq!(cdoc.arena_bytes_used(), 0);
    let croot = cdoc.root().unwrap();
    assert_eq!(croot.len(), 2);
    assert_eq!(
        croot
            .at(1)
            .and_then(|r| r.get("city"))
            .and_then(|n| n.as_str()),
        Some("")
    );

    // Rows wider than header (including trailing comma) are rejected in both validate and parse.
    assert!(csv::validate(b"name\nAda,admin\n").is_err());
    assert!(csv::parse(b"name\nAda,admin\n").is_err());
    assert!(csv::validate(b"name\nAda,\n").is_err());
    assert!(csv::parse(b"name\nAda,\n").is_err());

    // Duplicate column headers preserve distinct values on write_string round-trip.
    let dup_csv = b"tag,tag\nred,blue\n";
    let dup_doc = csv::parse(dup_csv).expect("duplicate header csv");
    assert_eq!(csv::write_string(&dup_doc), "tag,tag\nred,blue\n");

    // Quoted escaped header validates cleanly and non-ASCII delimiter bytes are rejected symmetrically.
    assert!(csv::validate(b"\"h\"\"1\",h2\na,b\n").is_ok());
    assert!(
        csv::validate_with(
            b"a,b\n1,2\n",
            csv::ParseOptions {
                delimiter: 0xE9,
                has_header: true,
            }
        )
        .is_err()
    );
    assert!(csv::write_string_with(&cdoc, 0xE9).is_err());
    let tsv = csv::write_string_with(&cdoc, b'\t').expect("tsv write");
    assert!(
        csv::validate_with(
            tsv.as_bytes(),
            csv::ParseOptions {
                delimiter: b'\t',
                has_header: true,
            }
        )
        .is_ok()
    );

    // Single-pass forward grammar: malformed first record fails immediately without pre-scanning later invalid UTF-8.
    assert_eq!(
        ini::validate(b"[unclosed\na = \xff\n").unwrap_err().code,
        ErrorCode::InvalidSyntax
    );
    assert_eq!(
        env::validate(b"1BAD=x\nOK=\xff\n").unwrap_err().code,
        ErrorCode::InvalidSyntax
    );
    assert_eq!(
        gitconfig::validate(b"orphan = 1\n[core]\nx = \xff\n")
            .unwrap_err()
            .code,
        ErrorCode::InvalidSyntax
    );
    assert_eq!(
        deb822::validate(b" Orphan: x\nPkg: \xff\n")
            .unwrap_err()
            .code,
        ErrorCode::InvalidSyntax
    );
    assert_eq!(
        csv::validate(b"a,b\n1,bad\"quote\n2,\xff\n")
            .unwrap_err()
            .code,
        ErrorCode::InvalidSyntax
    );
    // And invalid UTF-8 on reached comments/records still fails with InvalidUtf8.
    assert_eq!(
        ini::validate(b"; bad \xff comment\n").unwrap_err().code,
        ErrorCode::InvalidUtf8
    );
    assert_eq!(
        properties::validate(b"# bad \xff comment\n")
            .unwrap_err()
            .code,
        ErrorCode::InvalidUtf8
    );
}
