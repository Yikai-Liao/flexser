// SPDX-License-Identifier: MIT

//! Integration tests verifying read-only compiled XPath and zero-copy line, section, stanza,
//! and RFC 4180 CSV tabular dialects in Safe Rust.

use flexser::{
    CompiledXPath, ErrorCode, Format, csv, deb822, env, gitconfig, ini, parse, properties,
    validate, xml, xpath, xpath_count,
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
fn compiled_xpath_queries_execute_read_only_with_zero_arena_mutation() {
    let raw = br#"<catalog region="apac">
        <book id="b1" lang="en"><title>Systems</title><author>Ada</author></book>
        <book id="b2" lang="zh"><title>Rust</title><author>Lin</author></book>
        <book id="b3" lang="en"><title>Compilers</title><author>Ken</author></book>
    </catalog>"#;
    let doc = xml::parse(raw).expect("valid xml");
    assert_eq!(doc.arena_bytes_used(), 0);

    let second = xpath(&doc, "/catalog/book[2]").expect("positional xpath");
    assert_eq!(second.len(), 1);
    assert_eq!(second[0].node.attr("id"), Some("b2"));

    let by_child = xpath(&doc, "//book[title='Rust']").expect("child text predicate");
    assert_eq!(by_child.len(), 1);
    assert_eq!(by_child[0].node.attr("lang"), Some("zh"));

    let en_langs = xpath(&doc, "//book[@lang='en']/@id").expect("attr selector");
    let ids: Vec<&str> = en_langs.iter().map(|h| h.attr_value).collect();
    assert_eq!(ids, vec!["b1", "b3"]);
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
    assert_eq!(compiled.count(&doc), 3);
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
fn ini_dotted_and_reopened_sections_preserve_zero_copy_spans() {
    let raw = b"global_mode = true ; inline comment\n[db]\nhost = 127.0.0.1\n[db.pool]\nmax = 32\n[db]\nport = 5432\nratio = 0.75\n";
    validate(raw, Format::Ini).expect("valid ini");
    let doc = parse(raw, Format::Ini).expect("parsed ini");
    assert_eq!(doc.format(), Format::Ini);
    assert_eq!(doc.arena_bytes_used(), 0);

    let root = doc.root().unwrap();
    assert_eq!(
        root.get("global_mode").and_then(|n| n.as_bool()),
        Some(true)
    );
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

    let out = ini::write_string(&doc);
    let reparsed = ini::parse(out.as_bytes()).expect("roundtrip ini");
    assert_eq!(
        reparsed
            .root()
            .unwrap()
            .get("db")
            .and_then(|d| d.get("port"))
            .and_then(|n| n.as_i64()),
        Some(5432)
    );
    assert!(ini::validate(b"[unclosed\na = 1").is_err());
}

#[test]
fn dotenv_and_properties_zero_copy_and_escape_handling() {
    let env_raw = b"# service bindings\nexport SERVICE_HOST=api.internal # comment\nexport=literal_key\nMSG=\"line1\\nline2\"\n";
    env::validate(env_raw).expect("valid env");
    let edoc = env::parse(env_raw).expect("parsed env");
    let eroot = edoc.root().unwrap();
    let host = eroot.get("SERVICE_HOST").and_then(|n| n.as_str()).unwrap();
    assert_eq!(host, "api.internal");
    assert_slice_inside(host, env_raw);
    assert_eq!(
        eroot.get("export").and_then(|n| n.as_str()),
        Some("literal_key")
    );
    assert_eq!(
        eroot.get("MSG").and_then(|n| n.as_str()),
        Some("line1\nline2")
    );
    assert!(env::validate(b"BAD=val\0nul").is_err());

    let prop_raw = b"! Java properties\napp.name = flexser\npath\\:key: /srv/data\nmulti = alpha,\\\n    beta\ngreek = \\u03BB\n";
    properties::validate(prop_raw).expect("valid properties");
    let pdoc = properties::parse(prop_raw).expect("parsed properties");
    let proot = pdoc.root().unwrap();
    let app = proot.get("app.name").and_then(|n| n.as_str()).unwrap();
    assert_eq!(app, "flexser");
    assert_slice_inside(app, prop_raw);
    assert_eq!(
        proot.get("path:key").and_then(|n| n.as_str()),
        Some("/srv/data")
    );
    assert_eq!(
        proot.get("multi").and_then(|n| n.as_str()),
        Some("alpha,beta")
    );
    assert_eq!(
        proot.get("greek").and_then(|n| n.as_str()),
        Some("\u{03BB}")
    );
}

#[test]
fn gitconfig_and_deb822_stanzas_match_cpp_semantics() {
    let gc_raw = b"[user]\n\tname = Yikai\n[Core]\n\tBare\n\trepositoryFormatVersion = 0\n[remote \"origin\"]\n\turl = https://github.com/Yikai-Liao/flexser.git\n";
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
    let core_sec = groot.get("core").expect("lowercased core section");
    assert_eq!(core_sec.get("bare").and_then(|n| n.as_bool()), Some(true));
    assert_eq!(
        core_sec
            .get("repositoryformatversion")
            .and_then(|n| n.as_i64()),
        Some(0)
    );
    assert_eq!(
        groot
            .get("remote.origin")
            .and_then(|r| r.get("url"))
            .and_then(|n| n.as_str()),
        Some("https://github.com/Yikai-Liao/flexser.git")
    );
    assert!(gitconfig::validate(b"orphan = 1\n[core]\n").is_err());

    let deb_raw = b"Package: flexser\nVersion: 0.1.0\nDescription: Polyglot engine\n# comment inside folded value\n Zero-copy 16-byte tape.\n\nPackage: flexser-cli\nArchitecture: arm64\n";
    deb822::validate(deb_raw).expect("valid deb822");
    let ddoc = deb822::parse(deb_raw).expect("parsed deb822");
    let droot = ddoc.root().unwrap();
    assert!(droot.is_array());
    assert_eq!(droot.len(), 2);
    let pkg0 = droot.at(0).unwrap();
    let pkg_name = pkg0.get("Package").and_then(|n| n.as_str()).unwrap();
    assert_eq!(pkg_name, "flexser");
    assert_slice_inside(pkg_name, deb_raw);
    assert_eq!(
        pkg0.get("Description").and_then(|n| n.as_str()),
        Some("Polyglot engine\n Zero-copy 16-byte tape.")
    );
    assert_eq!(
        droot
            .at(1)
            .and_then(|s| s.get("Architecture"))
            .and_then(|n| n.as_str()),
        Some("arm64")
    );
    assert!(deb822::validate(b" Orphaned: continuation\n").is_err());
}

#[test]
fn csv_rfc4180_zero_copy_headers_cells_and_escaped_quotes() {
    let clean_csv = b"name,role,city\nada,engineer,\"san jose\"\nlin,architect,shanghai\n";
    csv::validate(clean_csv).expect("valid csv");
    let cdoc = csv::parse(clean_csv).expect("parsed csv");
    assert_eq!(cdoc.arena_bytes_used(), 0);
    let croot = cdoc.root().unwrap();
    assert_eq!(croot.len(), 2);
    let r0 = croot.at(0).unwrap();
    let city = r0.get("city").and_then(|n| n.as_str()).unwrap();
    assert_eq!(city, "san jose");
    assert_slice_inside(city, clean_csv);
    assert_slice_inside(r0.get("city").unwrap().key(), clean_csv);

    let escaped_csv = b"id,quote\n1,\"say \"\"hello\"\"\"\n";
    let edoc = csv::parse(escaped_csv).expect("escaped csv");
    assert_eq!(
        edoc.root()
            .unwrap()
            .at(0)
            .and_then(|r| r.get("quote"))
            .and_then(|n| n.as_str()),
        Some("say \"hello\"")
    );

    let matrix = csv::parse_with(
        b"10\t20\n30\t40\n",
        csv::ParseOptions {
            delimiter: b'\t',
            has_header: false,
        },
    )
    .expect("headerless tsv");
    assert_eq!(
        matrix
            .root()
            .unwrap()
            .at(1)
            .and_then(|r| r.at(0))
            .and_then(|n| n.as_str()),
        Some("30")
    );

    assert!(csv::validate(b"a,b\n1,bad\"quote\n").is_err());
    assert!(csv::validate(b"a,b\n1,\"unclosed\n").is_err());
}
