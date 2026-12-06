// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <flexser/flexser.hpp>

namespace {

struct ToolCfg {
    flexser::Attr<std::string> Filename;
    flexser::Attr<int> Timeout{0};
    std::optional<std::string> Args;
};

struct ServerSection {
    std::string host = "127.0.0.1";
    int port = 80;
    bool tls = false;
    double ratio = 1.0;
    std::vector<int> workers;
};

struct AppConfig {
    std::string name;
    ServerSection server;
    std::vector<ToolCfg> tools;
};

// Zero-copy struct borrowing directly from `flexser::Document`
struct ZeroCopyClaim {
    flexser::Attr<uint32_t> num{0};
    flexser::Attr<std::string_view> type;
    flexser::Text<std::string_view> body;
};

void test_utf8_superscalar_dfa() {
    // 1. Differential verification: SIMD+Superscalar Shift-DFA vs reference scalar DFA
    std::string valid_mix = "Hello ASCII! ";
    for (int i = 0; i < 600; ++i) {
        valid_mix += "中文超标量状态机🚀αβγ"; // 1-, 2-, 3-, and 4-byte UTF-8 sequences (>10 KB)
    }
    assert(flexser::utf8::validate(valid_mix));
    assert(flexser::utf8::valid_up_to(valid_mix) == valid_mix.size());

    // Inject every class of invalid UTF-8 at dozens of alignment/chunk-overlap offsets!
    const uint8_t bad_seqs[][4] = {
        {0x80, 0x20, 0x20, 0x20}, // unexpected continuation
        {0xC0, 0xAF, 0x20, 0x20}, // overlong 2-byte
        {0xE0, 0x80, 0xAF, 0x20}, // overlong 3-byte
        {0xED, 0xA0, 0x80, 0x20}, // UTF-16 surrogate half U+D800
        {0xF4, 0x90, 0x80, 0x80}, // > U+10FFFF
        {0xF5, 0x80, 0x80, 0x80}, // invalid lead 0xF5
        {0xE4, 0xB8, 0x20, 0x20}, // truncated 3-byte CJK
    };

    for (size_t pos : {size_t(0), size_t(14), size_t(15), size_t(18), size_t(31),
                       size_t(63), size_t(64), size_t(253), size_t(256), size_t(511)}) {
        std::string base_ascii(600, 'a');
        for (const auto& seq : bad_seqs) {
            std::string corrupt = base_ascii;
            std::memcpy(corrupt.data() + pos, seq, 4);
            const size_t simd_off = flexser::utf8::valid_up_to(corrupt);
            const size_t ref_off = flexser::utf8::valid_up_to_scalar(
                reinterpret_cast<const uint8_t*>(corrupt.data()), corrupt.size());
            assert(simd_off == ref_off);
            assert(!flexser::utf8::validate(corrupt));
        }

        // Also test corruptions inside dense CJK multi-byte stream!
        std::string cjk;
        while (cjk.size() < 700) cjk += "礼仪廉耻国之四维"; // 24 bytes of 3-byte UTF-8
        const size_t boundary = (pos / 3) * 3;
        cjk[boundary] = static_cast<char>(0xFF);
        const size_t s_off = flexser::utf8::valid_up_to(cjk);
        const size_t r_off = flexser::utf8::valid_up_to_scalar(
            reinterpret_cast<const uint8_t*>(cjk.data()), cjk.size());
        assert(s_off == boundary && s_off == r_off);
    }

    // Truncated multi-byte sequence at very end of buffer
    std::string trunc = "abc\xE4\xB8";
    assert(flexser::utf8::valid_up_to(trunc) == 3);
    std::printf("[PASS] UTF-8 Highway + Orson Peters Shift-DFA differential tests\n");
}

void test_xml_layers_and_xpath() {
    constexpr std::string_view kXml = R"xml(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE Profile [ <!ENTITY dummy "ignored"> ]>
<!-- Header comment with <fake> tags & quotes "inside" -->
<Profile version="2.5" mixed='single "quoted" &amp; &lt;ok>'>
  <name>Flexser &amp; Highway &#x3C;Engine&#62;</name>
  <server host="0.0.0.0" port="8080" tls="true" ratio="3.25">
    <workers>2</workers>
    <workers>4</workers>
    <workers>8</workers>
  </server>
  <tools>
    <tool Filename="gcc" Timeout="30"><Args>-O3 -march=native</Args></tool>
    <tool Filename="clang" Timeout="0"/>
    <tool Filename="rustc" Timeout="45"><Args>--release</Args></tool>
  </tools>
  <raw><![CDATA[<unparsed & raw="1">]]></raw>
  <claims>
    <claim num="1" type="independent">A SIMD vector processor comprising 64-byte lanes.</claim>
    <claim num="2" type="dependent">The processor of claim 1 with carryless XOR masking.</claim>
  </claims>
</Profile>
)xml";

    // Layer 1: PullParser
    flexser::xml::PullParser pull(kXml);
    size_t elem_events = 0;
    while (auto ev = pull.next()) {
        if (ev.kind == flexser::xml::EventKind::StartElement ||
            ev.kind == flexser::xml::EventKind::EmptyElement) {
            ++elem_events;
        }
    }
    assert(!pull.has_error());
    assert(elem_events == 16);

    // Layer 2: Zero-Copy Flat-Tape DOM + Null-Object Navigation
    auto doc_res = flexser::xml::parse(kXml, {.validate_utf8 = true});
    assert(doc_res.has_value());
    const auto& doc = *doc_res;

    assert(doc.root().name() == "Profile");
    assert(doc.root().attr<double>("version", 0.0) == 2.5);
    assert(doc.root().attr("mixed").value() == "single \"quoted\" & <ok>");
    assert(doc["Profile"]["name"].text() == "Flexser & Highway <Engine>");
    assert(doc["raw"].text() == "<unparsed & raw=\"1\">");

    // Null-object safety on missing chains (never throws or crashes!)
    assert(doc["NonExistent"]["Deep"]["Missing"].attr<int>("Timeout", 99) == 99);
    assert(!doc["NonExistent"]);

    // XPath queries
    auto indep = flexser::xml::xpath(doc, "//claim[@type='independent']").value();
    assert(indep.size() == 1);
    assert(indep[0].node.attr<int>("num", 0) == 1);

    auto contains_hits = flexser::xml::xpath(doc, "//claim[contains(., 'carryless')]").value();
    assert(contains_hits.size() == 1);
    assert(contains_hits[0].node.attr<int>("num", 0) == 2);

    assert(flexser::xml::xpath_count(doc, "//tool").value() == 3);

    // Indexed XPath mode
    flexser::Document indexed_doc = flexser::xml::parse(kXml).value();
    indexed_doc.build_name_index();
    assert(flexser::xml::xpath(indexed_doc, "//claim[@type='dependent']").value().size() == 1);

    // Layer 3: Zero-Macro C++20 Serde (including zero-copy string_view!)
    auto cfg = flexser::from_doc<AppConfig>(doc).value();
    assert(cfg.name == "Flexser & Highway <Engine>");
    assert(cfg.server.host == "0.0.0.0");
    assert(cfg.server.port == 8080);
    assert(cfg.server.tls == true);
    assert(std::abs(cfg.server.ratio - 3.25) < 1e-9);
    assert((cfg.server.workers == std::vector<int>{2, 4, 8}));
    assert(cfg.tools.size() == 3);
    assert(cfg.tools[0].Filename.value == "gcc" && cfg.tools[0].Timeout.value == 30);
    assert(cfg.tools[0].Args.value_or("") == "-O3 -march=native");
    assert(cfg.tools[1].Filename.value == "clang" && !cfg.tools[1].Args.has_value());

    // Zero-copy struct deserialization straight from `Node`!
    auto zc = flexser::from_node<ZeroCopyClaim>(indep[0].node).value();
    assert(zc.num.value == 1);
    assert(zc.type.value == "independent");
    assert(zc.body.value == "A SIMD vector processor comprising 64-byte lanes.");
    // Verify `zc.body.value` points directly inside `kXml` buffer (true zero-copy!)
    assert(zc.body.value.data() >= kXml.data() && zc.body.value.data() < kXml.data() + kXml.size());

    // Roundtrip XML serialization
    std::string xml_out = flexser::to_xml(cfg, "Profile");
    auto cfg_rt = flexser::from_xml<AppConfig>(xml_out).value();
    assert(cfg_rt.name == cfg.name);
    assert(cfg_rt.server.port == 8080);
    assert(cfg_rt.tools.size() == 3);

    std::printf("[PASS] XML PullParser + 16B Tape DOM + XPath + Zero-Copy Serde tests\n");
}

void test_multi_format_shared_engine() {
    // Same C++20 `AppConfig` struct deserialized from JSON, TOML, YAML, INI, and .env!
    constexpr std::string_view kJson = R"json({
        "name": "Flexser \"JSON\" \u0026 SIMD",
        "server": { "host": "10.0.0.1", "port": 9090, "tls": true, "ratio": 2.5, "workers": [1, 3, 5] },
        "tools": [
            { "Filename": "ninja", "Timeout": 12, "Args": "-j8" },
            { "Filename": "cmake", "Timeout": 60 }
        ]
    })json";

    auto jcfg = flexser::from_json<AppConfig>(kJson).value();
    assert(jcfg.name == "Flexser \"JSON\" & SIMD");
    assert(jcfg.server.host == "10.0.0.1" && jcfg.server.port == 9090 && jcfg.server.tls);
    assert((jcfg.server.workers == std::vector<int>{1, 3, 5}));
    assert(jcfg.tools.size() == 2 && jcfg.tools[0].Filename.value == "ninja");

    // JSON roundtrip
    std::string j_ser = flexser::to_json(jcfg);
    auto jcfg2 = flexser::from_json<AppConfig>(j_ser).value();
    assert(jcfg2.name == jcfg.name && jcfg2.server.port == 9090);

    // TOML (with `#` comments, quotes containing `#`, `[server]`, `[[tools]]`, underscore ints)
    constexpr std::string_view kToml = R"toml(
        # Application configuration
        name = "Flexser #NotAComment"

        [server]
        host = '192.168.1.10' # inline comment
        port = 8_443
        tls = true
        ratio = 0.75
        workers = [2, 4, 6, 8]

        [[tools]]
        Filename = "cargo"
        Timeout = 120
        Args = "build --release"

        [[tools]]
        Filename = "clang++"
        Timeout = 45
    )toml";

    auto tcfg = flexser::from_toml<AppConfig>(kToml).value();
    assert(tcfg.name == "Flexser #NotAComment");
    assert(tcfg.server.host == "192.168.1.10" && tcfg.server.port == 8443 && tcfg.server.tls);
    assert((tcfg.server.workers == std::vector<int>{2, 4, 6, 8}));
    assert(tcfg.tools.size() == 2 && tcfg.tools[1].Filename.value == "clang++");

    // YAML (indentation stack + compact sequence mappings `- Filename: ...` + flow arrays!)
    constexpr std::string_view kYaml = R"yaml(
---
# YAML service config
name: "Flexser: YAML # Engine"
server:
  host: 172.16.0.5 # internal IP
  port: 7070
  tls: false
  ratio: 1.5
  workers: [10, 20]
tools:
  - Filename: lld
    Timeout: 15
    Args: "--threads=4"
  - Filename: objdump
    Timeout: 5
)yaml";

    auto ycfg = flexser::from_yaml<AppConfig>(kYaml).value();
    assert(ycfg.name == "Flexser: YAML # Engine");
    assert(ycfg.server.host == "172.16.0.5" && ycfg.server.port == 7070 && !ycfg.server.tls);
    assert((ycfg.server.workers == std::vector<int>{10, 20}));
    assert(ycfg.tools.size() == 2 && ycfg.tools[0].Filename.value == "lld");
    assert(ycfg.tools[0].Args.value_or("") == "--threads=4");

    // INI (`;` and `#` comments + `[section]`)
    struct IniCfg { ServerSection server; };
    constexpr std::string_view kIni = R"ini(
        ; Legacy INI config
        [server]
        host = 127.0.0.53 ; local dns
        port = 5353
        tls = yes
        ratio = 4.0
    )ini";
    auto icfg = flexser::from_ini<IniCfg>(kIni).value();
    assert(icfg.server.host == "127.0.0.53" && icfg.server.port == 5353 && icfg.server.tls);

    // .env (`export KEY="val\nline2"`)
    struct EnvCfg {
        std::string APP_ENV;
        int APP_PORT = 0;
        bool DEBUG = false;
    };
    constexpr std::string_view kEnv = R"env(
        # Production environment
        export APP_ENV="production#v2"
        APP_PORT=3000
        DEBUG=false
    )env";
    auto ecfg = flexser::from_env<EnvCfg>(kEnv).value();
    assert(ecfg.APP_ENV == "production#v2" && ecfg.APP_PORT == 3000 && !ecfg.DEBUG);

    // Format::Auto dynamic navigation check
    auto auto_doc = flexser::parse(kYaml, flexser::Format::Auto).value();
    assert(auto_doc["server"]["port"].as<int>() == 7070);
    assert(auto_doc["tools"][0]["Filename"].as_str() == "lld");

    std::printf("[PASS] Unified Engine JSON / TOML / YAML / INI / .env & Cross-Format Serde tests\n");
}

void test_malformed_inputs_and_error_locations() {
    auto bad_xml = flexser::xml::parse("<root>\n  <open>\n  </wrong>\n</root>");
    assert(!bad_xml.has_value());
    assert(bad_xml.error().code == flexser::ErrorCode::MismatchedClosingTag);
    const auto loc = bad_xml.error().locate("<root>\n  <open>\n  </wrong>\n</root>");
    assert(loc.line == 3 && loc.column == 3);

    auto unclosed_xml = flexser::xml::parse("<root><child attr=\"unterminated></root>");
    assert(!unclosed_xml.has_value());

    auto bad_json = flexser::json::parse("{\"a\": [1, 2, }");
    assert(!bad_json.has_value());

    std::printf("[PASS] Error contract & lazy line/column diagnostics tests\n");
}

} // namespace


static void test_v2_upgrades_and_differential() {
    // 1. Compile-time dangling temporary protection on PullParser
    static_assert(!std::is_constructible_v<flexser::xml::PullParser, std::string&&>,
                  "PullParser must reject temporary rvalue std::string");
    static_assert(std::is_constructible_v<flexser::xml::PullParser, const std::string&>,
                  "PullParser must accept lvalue const std::string&");
    static_assert(std::is_constructible_v<flexser::xml::PullParser, std::string_view>,
                  "PullParser must accept std::string_view");

    // 2. SSO + Heap rvalue `std::string&&` auto-ownership across all 6 formats (ASan-verified!)
    {
        auto xdoc = flexser::xml::parse(std::string("<r k=\"1\">hi</r>")).value(); // <=15B SSO!
        assert(xdoc.root().name() == "r");
        assert(xdoc.root().attr("k", 0) == 1);
        assert(xdoc.root().text() == "hi");

        auto jdoc = flexser::json::parse(std::string("{\"a\":42}")).value(); // 8B SSO!
        assert(jdoc["a"].as<int>() == 42);

        auto tdoc = flexser::toml::parse(std::string("p = 9\n")).value(); // 6B SSO!
        assert(tdoc["p"].as<int>() == 9);

        auto ydoc = flexser::yaml::parse(std::string("k: ok\n")).value(); // 6B SSO!
        assert(ydoc["k"].as_str() == "ok");

        auto idoc = flexser::ini::parse(std::string("x=7\n")).value(); // 4B SSO!
        assert(idoc["x"].as<int>() == 7);

        auto edoc = flexser::env::parse(std::string("E=3\n")).value(); // 4B SSO!
        assert(edoc["E"].as<int>() == 3);

        auto adoc = flexser::parse(std::string("<auto v=\"yes\"/>")).value();
        assert(adoc.root().attr("v").value() == "yes");
    }

    // 3. Incremental Chunked `StreamReader` across 1B, 3B, 7B, 64B, and 4096B chunks!
    {
        std::string full_xml = "\xEF\xBB\xBF<?xml version=\"1.0\"?><!--cmt-->"
                               "<catalog ver=\"2.0&amp;beta\">"
                               "<item id='10'>Alpha &lt; &#x1F680; &gt;</item>"
                               "<raw><![CDATA[x < y && z > 0]]></raw>"
                               "<empty flag=\"true\"/>"
                               "</catalog>";
        for (size_t chunk_sz : {size_t(1), size_t(3), size_t(7), size_t(19), size_t(64), size_t(4096)}) {
            flexser::xml::StreamReader sr;
            std::vector<std::string> log;
            for (size_t off = 0; off < full_xml.size(); off += chunk_sz) {
                const size_t n = std::min(chunk_sz, full_xml.size() - off);
                auto st = sr.feed(std::string_view(full_xml.data() + off, n), [&](const flexser::xml::PullEvent& ev) {
                    if (ev.kind == flexser::xml::EventKind::StartElement || ev.kind == flexser::xml::EventKind::EmptyElement) {
                        std::string s(ev.name);
                        for (auto a : ev.attributes()) {
                            s += ":" + std::string(a.name()) + "=" + std::string(a.value());
                        }
                        log.push_back(std::move(s));
                    } else if (ev.kind == flexser::xml::EventKind::Text || ev.kind == flexser::xml::EventKind::CData) {
                        log.push_back("T:" + std::string(ev.unescaped_text()));
                    }
                });
                assert(st.has_value());
            }
            auto fin = sr.finish([&](const flexser::xml::PullEvent& ev) {
                if (ev.kind == flexser::xml::EventKind::Text) {
                    log.push_back("T:" + std::string(ev.unescaped_text()));
                }
            });
            assert(fin.has_value());
            assert(log.size() == 6);
            assert(log[0] == "catalog:ver=2.0&beta");
            assert(log[1] == "item:id=10");
            assert(log[2] == "T:Alpha < 🚀 >");
            assert(log[3] == "raw");
            assert(log[4] == "T:x < y && z > 0");
            assert(log[5] == "empty:flag=true");
        }

        // Mismatched tag & unclosed tag in chunked StreamReader must fail cleanly!
        {
            flexser::xml::StreamReader bad_sr;
            auto st = bad_sr.feed("<a></b>", [](const auto&) {});
            assert(!st.has_value() && st.error().code == flexser::ErrorCode::MismatchedClosingTag);
        }
        {
            flexser::xml::StreamReader unclosed_sr;
            assert(unclosed_sr.feed("<open><inner/>", [](const auto&) {}).has_value());
            auto fin = unclosed_sr.finish([](const auto&) {});
            assert(!fin.has_value() && fin.error().code == flexser::ErrorCode::UnclosedTag);
        }
    }

    // 4. W3C XML 1.0 WFC: Unescaped `<` inside attribute value rejected!
    {
        auto bad_attr = flexser::xml::parse("<node a=\"hello < world\"/>", {.strict_xml = true});
        assert(!bad_attr.has_value());
    }

    // 5. Symmetrical Writers (`to_toml`, `to_yaml`, `to_ini`, `to_env`) + Custom `DocumentBuilder`
    {
        struct AppCfg {
            std::string host;
            int port = 0;
            bool tls = false;
        };
        AppCfg orig{"edge.internal", 8443, true};
        auto t_str = flexser::to_toml(orig);
        auto y_str = flexser::to_yaml(orig);
        auto i_str = flexser::to_ini(orig);
        auto e_str = flexser::to_env(orig);
        assert(flexser::from_toml<AppCfg>(t_str).value().port == 8443);
        assert(flexser::from_yaml<AppCfg>(y_str).value().host == "edge.internal");
        assert(flexser::from_ini<AppCfg>(i_str).value().tls == true);
        assert(flexser::from_env<AppCfg>(e_str).value().port == 8443);

        // Custom Format via `flexser::DocumentBuilder` (e.g. `key|val;key2|val2`)
        std::string custom_wire = "host|custom.node;port|9090;tls|true";
        flexser::Document custom_doc;
        {
            flexser::DocumentBuilder b(custom_doc, flexser::Format::Ini, custom_wire.data(), custom_wire.size(), 8);
            uint32_t root = b.emit_container(flexser::NodeKind::Object, 0, 0, 0);
            size_t pos = 0;
            while (pos < custom_wire.size()) {
                size_t semi = custom_wire.find(';', pos);
                if (semi == std::string::npos) semi = custom_wire.size();
                size_t bar = custom_wire.find('|', pos);
                b.emit_keyed_leaf(flexser::NodeKind::String, root,
                                  static_cast<uint32_t>(pos), static_cast<uint32_t>(bar - pos), false,
                                  static_cast<uint32_t>(bar + 1), static_cast<uint32_t>(semi - (bar + 1)), false);
                pos = semi + 1;
            }
            b.close_container(root);
            b.finish();
        }
        auto decoded = flexser::from_doc<AppCfg>(custom_doc).value();
        assert(decoded.host == "custom.node" && decoded.port == 9090 && decoded.tls == true);
    }
    std::printf("[PASS] StreamReader (1B..4KB chunks), Rvalue SSO Ownership, W3C WFC, 6-Format Writers & Custom DocumentBuilder\n");
}


static void test_xpath_axes_and_error_codes() {
    constexpr std::string_view kDocXml = R"xml(
<library id="lib-1" region="us-east">
  <shelf code="A1">
    <book id="b1" lang="en"><title>Systems Design</title><year>2024</year></book>
    <book id="b2" lang="zh"><title>SIMD Parsing</title><year>2025</year></book>
    <book id="b3" lang="en-GB"><title>Compiler Craft</title><year>2026</year></book>
  </shelf>
</library>)xml";

    const auto doc = flexser::xml::parse(kDocXml).value();
    // Multi-step Child + Predicate (`ChildTextEquals`, `Position`, `AttrContains`)
    assert(flexser::xml::xpath(doc, "/library/shelf/book[year='2025']/title").value().at(0).value() == "SIMD Parsing");
    assert(flexser::xml::xpath(doc, "/library/shelf/book[2]/@id").value().at(0).value() == "b2");
    assert(flexser::xml::xpath_count(doc, "//book[contains(@lang, 'en')]").value() == 2);
    assert(flexser::xml::xpath_count(doc, "//book[@id]").value() == 3);
    assert(flexser::xml::xpath_count(doc, "//title[.='Compiler Craft']").value() == 1);

    // Wildcard `@*`, `parent::` / `..`, `ancestor::`, `following-sibling::`, `self::` / `.`
    assert(flexser::xml::xpath(doc, "/library/@*").value().size() == 2);
    assert(flexser::xml::xpath(doc, "//book[@id='b1']/../@code").value().at(0).value() == "A1");
    assert(flexser::xml::xpath(doc, "//year[.='2025']/ancestor::library/@id").value().at(0).value() == "lib-1");
    assert(flexser::xml::xpath(doc, "//book[@id='b1']/following-sibling::book/@id").value().size() == 2);
    assert(flexser::xml::xpath(doc, "//shelf/./book[1]/@id").value().at(0).value() == "b1");
    assert(flexser::xml::xpath_count(doc, "count(/library/shelf/book)").value() == 3);

    // Error code names table coverage
    for (auto c : {flexser::ErrorCode::Ok, flexser::ErrorCode::InvalidUtf8, flexser::ErrorCode::UnexpectedEof,
                   flexser::ErrorCode::InvalidSyntax, flexser::ErrorCode::MismatchedClosingTag, flexser::ErrorCode::UnclosedTag,
                   flexser::ErrorCode::UnclosedQuote, flexser::ErrorCode::UnclosedComment, flexser::ErrorCode::UnclosedCData,
                   flexser::ErrorCode::InvalidEscape, flexser::ErrorCode::InvalidNumber, flexser::ErrorCode::DepthLimitExceeded,
                   flexser::ErrorCode::InputTooLarge, flexser::ErrorCode::MissingRequiredField, flexser::ErrorCode::TypeMismatch,
                   flexser::ErrorCode::InvalidXPath}) {
        assert(!flexser::error_code_name(c).empty());
    }
}

static void test_optimistic_priors_and_ragged_fallbacks() {
    // 1. Ragged 2D numeric arrays + 1D/3D/4D fixed-stride reuse + space-padded tuples
    const std::string ragged = "[[1.25,2.5],[3.0,4.0],[5.0,6.0,7.0],[8.0],[],[ 9.5, 10.5 ],[123456.75,-0.125]]"
                               + std::string(80, ' ');
    std::vector<std::vector<double>> mat;
    for (int pass = 0; pass < 3; ++pass) {
        assert(bool(flexser::from_json_into(ragged, mat)));
        assert(mat.size() == 7u);
        assert(mat[0].size() == 2u && mat[0][0] == 1.25 && mat[0][1] == 2.5);
        assert(mat[2].size() == 3u && mat[2][2] == 7.0);
        assert(mat[3].size() == 1u && mat[3][0] == 8.0);
        assert(mat[4].empty());
        assert(mat[5].size() == 2u && mat[5][0] == 9.5 && mat[5][1] == 10.5);
        assert(mat[6].size() == 2u && mat[6][0] == 123456.75 && mat[6][1] == -0.125);
    }
    const auto ragged_doc = flexser::json::parse(ragged).value();
    assert(ragged_doc.root().size() == 7u);
    assert(ragged_doc.root().at(2).size() == 3u);
    assert(ragged_doc.root().at(4).size() == 0u);
    assert(ragged_doc.root().at(6).at(0).as<double>() == 123456.75);

    // 3D & 4D homogeneous tuples (`pred_arity == 3` and `pred_arity == 4`)
    const std::string pts3d = "[[1.0,2.0,3.0],[4.0,5.0,6.0],[7.0,8.0,9.0]]" + std::string(80, ' ');
    for (int pass = 0; pass < 2; ++pass) {
        assert(bool(flexser::from_json_into(pts3d, mat)));
        assert(mat.size() == 3u && mat[2].size() == 3u && mat[2][2] == 9.0);
    }
    const std::string pts4d = "[[1.0,2.0,3.0,4.0],[5.0,6.0,7.0,8.0],[9.0,10.0,11.0,12.0]]" + std::string(80, ' ');
    for (int pass = 0; pass < 2; ++pass) {
        assert(bool(flexser::from_json_into(pts4d, mat)));
        assert(mat.size() == 3u && mat[2].size() == 4u && mat[2][3] == 12.0);
    }

    // 2. Sibling homogeneous arrays + alternating polymorphic array in SIMD DOM WireShapeCache
    std::string poly = R"({"events":[{"id":1,"name":"e1"},{"id":2,"name":"e2"}],"runs":[)"
                       R"({"a":1},{"b":2},{"a":3},{"b":4},{"a":5},{"b":6},{"a":7},{"b":8}]})"
                       + std::string(80, ' ');
    const auto pdoc = flexser::json::parse(poly).value();
    assert(pdoc.root()["events"].size() == 2u);
    assert(pdoc.root()["runs"].size() == 8u);
    assert(pdoc.root()["runs"].at(6)["a"].as<int>() == 7);
    assert(pdoc.root()["runs"].at(7)["b"].as<int>() == 8);
}

int main() {
    test_xpath_axes_and_error_codes();
    test_optimistic_priors_and_ragged_fallbacks();
    std::printf("Running Flexser Unified Engine Test Suite (HWY_TARGET=%s)...\n",
                flexser::simd_target());
    test_utf8_superscalar_dfa();
    test_xml_layers_and_xpath();
    test_multi_format_shared_engine();
    test_malformed_inputs_and_error_locations();
    test_v2_upgrades_and_differential();
    std::printf("ALL FLEXSER TESTS PASSED!\n");
    return 0;
}
