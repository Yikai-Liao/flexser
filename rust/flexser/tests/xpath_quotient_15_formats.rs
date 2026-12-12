// SPDX-License-Identifier: MIT

//! Integration tests locking in Universal 15-Format Quotient-Tree XPath (`Proposal 0001` §3.2)
//! across all 15 DOM-producing wire formats (`json`, `json5`, `hjson`, `ndjson`, `toml`, `yaml`,
//! `xml`, `ini`, `env`, `properties`, `gitconfig`, `deb822`, `csv`, `bencode`, `msgpack`).

use flexser::{
    CompiledXPath, Document, bencode, csv, deb822, env, gitconfig, hjson, ini, json, json5,
    msgpack, ndjson, properties, toml, xml, xpath, xpath_count, yaml,
};

fn assert_catalog_quotient_queries(doc: &Document<'_>, label: &str) {
    let q_title = CompiledXPath::compile("/catalog/book[@lang='zh']/title").unwrap();
    let hits = q_title.eval(doc);
    assert_eq!(hits.len(), 1, "{label}: expected 1 zh book title");
    assert_eq!(hits[0].string_value(), "Rust", "{label}: title mismatch");

    let sib = xpath(doc, "/catalog/book[1]/following-sibling::book/@id").unwrap();
    let sib_ids: Vec<&str> = sib.iter().map(|h| h.attr_value).collect();
    assert_eq!(sib_ids, vec!["b2", "b3"], "{label}: following-sibling ids");

    let par = xpath(doc, "//title[.='Compilers']/..").unwrap();
    assert_eq!(par.len(), 1, "{label}: parent of Compilers");
    let par_id = xpath(doc, "//title[.='Compilers']/../@id").unwrap();
    assert_eq!(par_id.len(), 1, "{label}: parent @id");
    assert_eq!(par_id[0].attr_value, "b3", "{label}: parent @id value");

    let anc = xpath(doc, "//title[.='Rust']/ancestor::catalog/@region").unwrap();
    assert_eq!(anc.len(), 1, "{label}: ancestor catalog @region");
    assert_eq!(anc[0].attr_value, "apac", "{label}: region value");

    assert_eq!(
        xpath_count(doc, "/catalog/child::book").unwrap(),
        3,
        "{label}: 3 books"
    );
    assert_eq!(
        xpath_count(doc, "//book[@lang='en']").unwrap(),
        2,
        "{label}: 2 en books"
    );
}

#[test]
fn universal_xpath_evaluates_identically_across_hierarchical_tree_formats() {
    let xml_doc = xml::parse(
        br#"<!--header--><?pi meta?><catalog region="apac">
            <book id="b1" lang="en"><title>Systems</title></book>
            <book id="b2" lang="zh"><title>Rust</title></book>
            <book id="b3" lang="en"><title>Compilers</title></book>
        </catalog>"#,
    )
    .expect("xml");
    assert_catalog_quotient_queries(&xml_doc, "xml");

    let json_raw = br#"{
        "catalog": {
            "region": "apac",
            "book": [
                {"id": "b1", "lang": "en", "title": "Systems"},
                {"@id": "b2", "id": "shadowed", "lang": "zh", "title": "Rust"},
                {"id": "b3", "lang": "en", "title": "Compilers"}
            ]
        }
    }"#;
    let json_doc = json::parse(json_raw).expect("json");
    assert_catalog_quotient_queries(&json_doc, "json");

    let json5_doc = json5::parse(
        br#"{
            catalog: {
                region: 'apac',
                book: [
                    {id: 'b1', lang: 'en', title: 'Systems'},
                    {id: 'b2', lang: 'zh', title: 'Rust'},
                    {id: 'b3', lang: 'en', title: 'Compilers'},
                ],
            },
        }"#,
    )
    .expect("json5");
    assert_catalog_quotient_queries(&json5_doc, "json5");

    let hjson_doc = hjson::parse(
        br#"
        catalog: {
          region: apac
          book: [
            {
              id: b1
              lang: en
              title: Systems
            }
            {
              id: b2
              lang: zh
              title: Rust
            }
            {
              id: b3
              lang: en
              title: Compilers
            }
          ]
        }
        "#,
    )
    .expect("hjson");
    assert_catalog_quotient_queries(&hjson_doc, "hjson");

    let toml_doc = toml::parse(
        br#"
        [catalog]
        region = "apac"

        [[catalog.book]]
        id = "b1"
        lang = "en"
        title = "Systems"

        [[catalog.book]]
        id = "b2"
        lang = "zh"
        title = "Rust"

        [[catalog.book]]
        id = "b3"
        lang = "en"
        title = "Compilers"
        "#,
    )
    .expect("toml");
    assert_catalog_quotient_queries(&toml_doc, "toml");

    let yaml_doc = yaml::parse(
        br#"
        catalog:
          region: apac
          book:
            - id: b1
              lang: en
              title: Systems
            - id: b2
              lang: zh
              title: Rust
            - id: b3
              lang: en
              title: Compilers
        "#,
    )
    .expect("yaml");
    assert_catalog_quotient_queries(&yaml_doc, "yaml");

    let mp_bytes = msgpack::write_bytes(&json_doc);
    let mp_doc = msgpack::parse(&mp_bytes).expect("msgpack");
    assert_catalog_quotient_queries(&mp_doc, "msgpack");

    let ben_bytes = bencode::write_bytes(&hjson_doc);
    let ben_doc = bencode::parse(&ben_bytes).expect("bencode");
    assert_catalog_quotient_queries(&ben_doc, "bencode");
}

#[test]
fn universal_xpath_queries_stream_tabular_and_line_configuration_formats() {
    // 9. NDJSON (unnamed root Array of record Objects)
    let nd_doc = ndjson::parse(
        b"{\"id\":\"b1\",\"lang\":\"en\",\"title\":\"Systems\"}\n{\"id\":\"b2\",\"lang\":\"zh\",\"title\":\"Rust\"}\n",
    )
    .expect("ndjson");
    assert_eq!(xpath_count(&nd_doc, "/*").unwrap(), 2);
    assert_eq!(
        xpath(&nd_doc, "/*[@lang='zh']/title").unwrap()[0]
            .node
            .text(),
        "Rust"
    );

    // 10. CSV (unnamed root Array of header-mapped row Objects)
    let csv_doc = csv::parse(b"id,lang,title\nb1,en,Systems\nb2,zh,Rust\n").expect("csv");
    assert_eq!(xpath_count(&csv_doc, "/*").unwrap(), 2);
    assert_eq!(
        xpath(&csv_doc, "//title[.='Rust']/../@id").unwrap()[0].attr_value,
        "b2"
    );

    // 11. DEB822 (unnamed root Array of stanza Objects)
    let deb_doc =
        deb822::parse(b"Package: flexser\nSection: libs\n\nPackage: flexser-cli\nSection: utils\n")
            .expect("deb822");
    assert_eq!(
        xpath(&deb_doc, "/*[@Package='flexser-cli']/@Section").unwrap()[0].attr_value,
        "utils"
    );

    // 12. INI
    let ini_doc =
        ini::parse(b"mode = direct_io\n[db]\nhost = 127.0.0.1\nport = 5432\n").expect("ini");
    assert_eq!(
        xpath(&ini_doc, "/db[@port='5432']/@host").unwrap()[0].attr_value,
        "127.0.0.1"
    );
    assert_eq!(
        xpath(&ini_doc, "/@mode").unwrap()[0].attr_value,
        "direct_io"
    );

    // 13. Dotenv (.env)
    let env_doc = env::parse(b"APP_ENV=production\nPORT=8080\n").expect("env");
    assert_eq!(
        xpath(&env_doc, "/@APP_ENV").unwrap()[0].attr_value,
        "production"
    );
    assert_eq!(xpath(&env_doc, "/PORT").unwrap()[0].node.text(), "8080");

    // 14. Java .properties
    let prop_doc = properties::parse(b"service = catalog\ntimeout = 30\n").expect("properties");
    assert_eq!(
        xpath(&prop_doc, "/@service").unwrap()[0].attr_value,
        "catalog"
    );
    assert_eq!(xpath(&prop_doc, "/timeout").unwrap()[0].node.text(), "30");

    // 15. Gitconfig
    let git_doc = gitconfig::parse(b"[remote \"origin\"]\nurl = https://example.com/flexser.git\n")
        .expect("gitconfig");
    assert_eq!(
        xpath(&git_doc, "/remote.origin/@url").unwrap()[0].attr_value,
        "https://example.com/flexser.git"
    );
}

#[test]
fn quotient_tree_empty_carrier_nested_arrays_null_and_existential_laws_hold() {
    let doc = json::parse(
        br#"{
            "empty_books": [],
            "cube": [[[10, 20], [30, 40]]],
            "pkg": {
                "name": "flexser",
                "opt": null,
                "tag": ["safe", "simd", "xpath"]
            }
        }"#,
    )
    .expect("json");

    // Empty carrier `empty_books: []` yields 0 logical children under both `/empty_books` and `/*`
    // (`child::K ⊆ child::*`).
    assert_eq!(xpath_count(&doc, "/empty_books").unwrap(), 0);
    // Only `cube` (1 element) and `pkg` (1 object) are principal children of `/`.
    assert_eq!(xpath_count(&doc, "/*").unwrap(), 2);

    // 3D nested unnamed arrays unwrap only the outer named carrier `cube`.
    let cell = xpath(&doc, "/cube[1]/*[1]/*[2]").unwrap();
    assert_eq!(cell.len(), 1);
    assert_eq!(cell[0].node.as_i64(), Some(20));

    // `null` has string-value `""` (never `"null"`), and `@opt` ignores null scalar fields.
    assert!(xpath(&doc, "/pkg/@opt").unwrap().is_empty());
    assert_eq!(
        xpath(&doc, "/pkg/opt[.='']").unwrap().len(),
        1,
        "null scalar has empty string-value"
    );

    // Existential `ChildTextEquals` matches across multi-element carrier `tag: ["safe", "simd", "xpath"]`.
    assert_eq!(xpath_count(&doc, "/pkg[tag='simd']").unwrap(), 1);
    assert_eq!(xpath_count(&doc, "/pkg[tag='unsafe']").unwrap(), 0);
}
