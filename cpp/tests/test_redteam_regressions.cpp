// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <cassert>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

struct WideConfig20 {
    int f0=0, f1=1, f2=2, f3=3, f4=4, f5=5, f6=6, f7=7, f8=8, f9=9;
    int f10=10, f11=11, f12=12, f13=13, f14=14, f15=15, f16=16, f17=17, f18=18, f19=19;
    bool operator==(const WideConfig20&) const = default;
};

struct LongKeyRow {
    int id = 0;
    std::string very_long_reflected_field_name_exceeding_32b{};
    bool operator==(const LongKeyRow&) const = default;
};

struct YamlTomlItem {
    std::string name{};
    int count = 0;
};
struct YamlRootSeq {
    std::vector<YamlTomlItem> items{};
};
struct TomlRootMap {
    std::map<std::string, YamlTomlItem> items{};
};

struct ArrowRow {
    int32_t x = 0;
};

struct SwarInt64Row {
    int64_t a = 0;
    uint64_t b = 0;
    bool operator==(const SwarInt64Row&) const = default;
};

struct TomlAdvEndpoint {
    std::string_view host;
    int port = 0;
    bool operator==(const TomlAdvEndpoint&) const = default;
};

struct TomlAdvCluster {
    std::unordered_map<std::string_view, TomlAdvEndpoint> nodes;
};

int main() {
    // 1. Unescaped >64B XML tag allocates ZERO arena bytes on const Document!
    {
        std::string svg = "<path d=\"" + std::string(150, 'M') + "\"/>";
        auto doc = flexser::xml::parse(svg).value();
        const flexser::Document& cdoc = doc;
        const size_t used_before = cdoc.memory_bytes_used();
        assert(cdoc.root().attr("d").value().size() == 150);
        assert(cdoc.memory_bytes_used() == used_before);
        assert(used_before == cdoc.node_count() * 16);
    }

    // 2. Malformed JSON numbers (`2026-12-03`, `127.0.0.1`, `007`, `1+-e.2`) MUST be rejected!
    {
        assert(!flexser::json::parse(R"({"date": 2026-12-03})").has_value());
        assert(!flexser::json::parse(R"({"ip": 127.0.0.1})").has_value());
        assert(!flexser::json::parse(R"({"oct": 007})").has_value());
        assert(!flexser::json::parse(R"({"wat": 1+-e.2})").has_value());
    }

    // 3. `++42`, 20-digit `u64_max` with `_`, narrow `uint16_t` overflow (`70000`)!
    {
        assert(!flexser::num::parse_i64("++42").has_value());
        assert(flexser::num::parse_u64("18_446_744_073_709_551_615").value() == UINT64_MAX);
        auto pdoc = flexser::json::parse(R"({"port": 70000})").value();
        assert(!pdoc["port"].try_as<uint16_t>().has_value());
        assert(pdoc["port"].as<uint16_t>(80) == 80); // safe fallback, NEVER silent truncation to 4464!
        struct PortStruct { uint16_t port = 0; };
        assert(!flexser::from_json<PortStruct>(R"({"port": 70000})").has_value());
    }

    // 4. XML `&#xD800;` surrogate & `&#0;` NEVER emit invalid UTF-8!
    {
        assert(!flexser::xml::parse("<r>&#xD800;</r>", {.strict_xml = true}).has_value());
        assert(!flexser::xml::parse("<r>&#0;</r>", {.strict_xml = true}).has_value());
        auto lenient = flexser::xml::parse("<r>&#xD800;</r>", {.strict_xml = false}).value();
        assert(flexser::utf8::validate(lenient.root().text()));
    }

    // 5. YAML `null` roundtrip + 3-space compact sequence + IPv4 string classification!
    {
        auto ynull = flexser::yaml::parse("k:\nb: 1\nip: 127.0.0.1\n").value();
        assert(ynull["k"].is_null());
        assert(ynull["ip"].is_string()); // NOT Float!
        std::string y_out = flexser::yaml::write_string(ynull);
        auto y_re = flexser::yaml::parse(y_out).value();
        assert(y_re["k"].is_null());
        assert(y_re["b"].as<int>() == 1);
        assert(y_re["ip"].as_str() == "127.0.0.1");

        // 3-space compact block sequence (`- id: 1\n   name: x`)
        auto yseq = flexser::yaml::parse("items:\n - id: 1\n   name: alpha\n - id: 2\n   name: beta\n").value();
        assert(yseq["items"].size() == 2);
        assert(yseq["items"][0]["name"].as_str() == "alpha");
        assert(yseq["items"][1]["name"].as_str() == "beta");
    }

    // 6. TOML multiline typed array (`[80, 443]`)!
    {
        auto tml = flexser::toml::parse("ports = [\n  80,\n  443\n]\n").value();
        assert(tml["ports"].is_array());
        assert(tml["ports"][0].is_int() && tml["ports"][0].as<int>() == 80);
        assert(tml["ports"][1].is_int() && tml["ports"][1].as<int>() == 443);
    }

    // 7. Single-threaded & 8-thread concurrent `const Document` escaped reads (Zero UAF / Zero Data Race)!
    {
        auto doc = flexser::xml::parse("<r a=\"1&amp;2\" b=\"&#1;\">hello &amp; world</r>", {.strict_xml = false}).value();
        const flexser::Document& cdoc = doc;
        std::string_view text_sv = cdoc.root().text();
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&]() {
                for (int i = 0; i < 128; ++i) {
                    assert(cdoc.root().attr("a").value() == "1&2");
                    assert(cdoc.root().text() == "hello & world");
                }
            });
        }
        for (auto& w : workers) w.join();
        assert(text_sv == "hello & world");
    }

    // 8. Deep nesting >512 (`json max_depth=600` & `yaml` 80 levels) — Zero Stack Buffer Overflow!
    {
        std::string deep_json(550, '[');
        deep_json += "42";
        deep_json += std::string(550, ']');
        assert(!flexser::json::parse(deep_json, {.max_depth = 512}).has_value());
        auto ok_deep = flexser::json::parse(deep_json, {.max_depth = 600});
        if (!ok_deep) { std::cerr << "ok_deep err: " << ok_deep.error().format() << "\n"; } assert(ok_deep.has_value());

        std::string deep_yaml;
        for (int i = 0; i < 80; ++i) {
            deep_yaml.append(static_cast<size_t>(i * 2), ' ');
            deep_yaml += "k:\n";
        }
        auto ok_yaml = flexser::yaml::parse(deep_yaml);
        assert(ok_yaml.has_value());
    }

    // 9. 20-field aggregate reflection & Zero-Tape JSON roundtrip + exact Serde error byte offset!
    {
        WideConfig20 orig{};
        orig.f19 = 9999;
        const std::string j = flexser::to_json(orig);
        auto back = flexser::from_json<WideConfig20>(j).value();
        assert(back == orig);

        auto bad = flexser::from_json<WideConfig20>(R"({"f0": 1, "f5": "not_an_int"})");
        assert(!bad.has_value() && bad.error().offset > 10);
    }

    // 10. PullEvent repeated `unescaped_text()` caching (Zero Arena Growth)!
    {
        flexser::xml::PullParser pp("<r a=\"x&amp;y\">hello &amp; world</r>");
        auto e1 = pp.next();
        assert(e1.kind == flexser::xml::EventKind::StartElement);
        std::string_view av = e1.attr("a").value();
        assert(av == "x&y");
        auto e2 = pp.next();
        const char* p0 = e2.unescaped_text().data();
        for (int i = 0; i < 50; ++i) {
            assert(e2.unescaped_text().data() == p0);
        }
    }

    // 11. Formal invariant: unclosed deep JSON ('[' x 256 / 512) must never overflow TapeNode batch!
    {
        for (size_t n : {size_t{256}, size_t{512}, size_t{600}}) {
            std::vector<char> unclosed(n, '[');
            auto r = flexser::json::parse(std::string_view(unclosed.data(), unclosed.size()));
            assert(!r.has_value());
            assert(r.error().code == flexser::ErrorCode::UnexpectedEof ||
                   r.error().code == flexser::ErrorCode::DepthLimitExceeded);
        }
    }

    // 12. Formal invariant: escaped string crossing StringArena realloc in scan_or_unescape_quoted_wide (Zero UAF)!
    {
        std::string raw = "{\"s\":\"";
        raw.append(1600, 'a');
        for (int i = 0; i < 4000; ++i) raw += "\\n12345";
        raw += "\"}";
        auto doc = flexser::json::parse(raw).value();
        std::string expected(1600, 'a');
        for (int i = 0; i < 4000; ++i) expected += "\n12345";
        assert(doc["s"].text() == expected);
    }

    // 13. Formal invariant: CSV with multiple escaped quoted headers (Zero vector-realloc UAF)!
    {
        const std::string csv = "\"a\"\"1\",\"b\"\"2\",\"c\"\"3\",\"d\"\"4\"\n10,20,30,40\n50,60,70,80\n";
        auto doc = flexser::csv::parse(csv).value();
        assert(doc.root().size() == 2);
        assert(doc.root()[0]["a\"1"].text() == "10");
        assert(doc.root()[0]["d\"4"].text() == "40");
        assert(doc.root()[1]["b\"2"].text() == "60");
    }

    // 14. Formal invariant: JSON array-of-objects fast path with trailing spaces to exact EOF (Zero OOB read)!
    {
        std::string s = "[{\"a\":1,\"b\":2},\n{\"a\":3,\"b\":4},\n";
        s.append(80, ' ');
        std::vector<char> exact(s.begin(), s.end());
        auto r = flexser::json::parse(std::string_view(exact.data(), exact.size()));
        assert(!r.has_value());
    }

    // 15. Formal invariant: YAML BOM 64B & YAML/TOML shaped-struct safe_end margin (Zero OOB read / ptr underflow)!
    {
        std::string ybom = "\xEF\xBB\xBF";
        ybom += "items:\n- name: alpha\n  count: 1\n- name: beta\n  count: 2\n";
        while (ybom.size() < 64u) ybom.push_back(' ');
        ybom.resize(64u);
        std::vector<char> exact_bom(ybom.begin(), ybom.end());
        auto r_bom = flexser::from_yaml<YamlRootSeq>(std::string_view(exact_bom.data(), exact_bom.size()));
        assert(r_bom.has_value() && r_bom->items.size() == 2);

        std::string ylong = "items:\n";
        for (int i = 0; i < 4; ++i) ylong += "- name: \"short\"\n  count: 1\n";
        ylong += "- name: \"" + std::string(45, 'z') + "\"\n  count: 9\n";
        std::vector<char> exact_y(ylong.begin(), ylong.end());
        auto yroot2 = flexser::from_yaml<YamlRootSeq>(std::string_view(exact_y.data(), exact_y.size()));
        assert(yroot2.has_value() && yroot2->items.size() == 5 && yroot2->items[4].name == std::string(45, 'z'));

        std::string tlong;
        for (int i = 0; i < 4; ++i) {
            tlong += "[items.k" + std::to_string(i) + "]\nname = \"v" + std::to_string(i) + "\"\ncount = 1\n";
        }
        tlong += "[items.last]\nname = \"" + std::string(48, 'q') + "\"\ncount = 7\n";
        std::vector<char> exact_t(tlong.begin(), tlong.end());
        auto troot = flexser::from_toml<TomlRootMap>(std::string_view(exact_t.data(), exact_t.size()));
        assert(troot.has_value() && troot->items.at("last").name == std::string(48, 'q'));
    }

    // 16. Formal invariant: JSON typed struct seq with >32B field name near exact EOF (Zero OOB read)!
    {
        std::string j = "[";
        for (int i = 0; i < 4; ++i) {
            if (i > 0) j += ",";
            j += "{\"id\":1,\"very_long_reflected_field_name_exceeding_32b\":\"" + std::string(45, 'x') + "\"}";
        }
        j += "]";
        std::vector<char> exact(j.begin(), j.end());
        auto rows = flexser::from_json<std::vector<LongKeyRow>>(std::string_view(exact.data(), exact.size())).value();
        assert(rows.size() == 4 && rows[3].very_long_reflected_field_name_exceeding_32b == std::string(45, 'x'));
    }

    // 17. Formal invariant: write_brace_tape_linear preserves >1022B keys & >16382B values, and cross-format YAML->JSON has zero OOB read!
    {
        const std::string long_k(2000, 'k');
        const std::string long_v(20000, 'v');
        const std::string src = "{\"" + long_k + "\":\"" + long_v + "\"}";
        auto doc = flexser::json::parse(src).value();
        const std::string emitted = flexser::json::write_string(doc);
        assert(emitted == src);
        flexser::detail::ByteSink lin_sink(src.size() + 64u);
        flexser::dialect::detail::write_brace_tape_linear(lin_sink, doc);
        assert(lin_sink.to_string() == src);

        const std::string y = "k: val";
        std::vector<char> exact_y(y.begin(), y.end());
        auto ydoc = flexser::yaml::parse(std::string_view(exact_y.data(), exact_y.size())).value();
        assert(flexser::json::write_string(ydoc) == "{\"k\":\"val\"}");
        flexser::detail::ByteSink y_lin_sink(64u);
        flexser::dialect::detail::write_brace_tape_linear(y_lin_sink, ydoc);
        assert(y_lin_sink.to_string() == "{\"k\":\"val\"}");
    }

    // 18. Formal invariant: Arrow import_view_from_c rejects negative offsets, null children, and short child arrays!
    {
        std::vector<ArrowRow> rows{{1}, {2}, {3}};
        flexser::arrow::ScopedArrowSchema sc;
        flexser::arrow::ScopedArrowArray arr;
        flexser::arrow::to_c_batch<ArrowRow>(rows, sc.get(), arr.get());

        ArrowArray bad_neg = arr.ref();
        bad_neg.offset = -1;
        assert(!flexser::arrow::import_view_from_c<ArrowRow>(sc.ref(), bad_neg).has_value());

        ArrowArray bad_null_ch = arr.ref();
        bad_null_ch.children = nullptr;
        assert(!flexser::arrow::import_view_from_c<ArrowRow>(sc.ref(), bad_null_ch).has_value());

        ArrowArray short_child = *arr.ref().children[0];
        short_child.length = 1;
        ArrowArray* ch_ptrs[1] = {&short_child};
        ArrowArray bad_short = arr.ref();
        bad_short.children = ch_ptrs;
        assert(!flexser::arrow::import_view_from_c<ArrowRow>(sc.ref(), bad_short).has_value());

        const void* null_bufs[2] = {nullptr, nullptr};
        ArrowArray null_buf_child = *arr.ref().children[0];
        null_buf_child.buffers = null_bufs;
        ArrowArray* nb_ptrs[1] = {&null_buf_child};
        ArrowArray bad_buf = arr.ref();
        bad_buf.children = nb_ptrs;
        assert(!flexser::arrow::import_view_from_c<ArrowRow>(sc.ref(), bad_buf).has_value());
    }

    // 19. Architectural invariant authorities: SafeInputWindow, StringArena::realloc_slice, private TapeNode raw bitfields, tight depth reservation!
    {
        auto has_public_raw_key = []<typename T>() consteval { return requires(const T& n) { n.raw_key_len(); }; };
        auto has_public_raw_val = []<typename T>() consteval { return requires(const T& n) { n.raw_val_len(); }; };
        static_assert(!has_public_raw_key.template operator()<flexser::TapeNode>(),
                      "TapeNode::raw_key_len() must stay private; resolve via TapeView::key_len");
        static_assert(!has_public_raw_val.template operator()<flexser::TapeNode>(),
                      "TapeNode::raw_val_len() must stay private; resolve via TapeView::val_len");

        std::string bom_short = "\xEF\xBB\xBF" + std::string(103, 'x');
        const auto win = flexser::dsl::SafeInputWindow<flexser::core::SAFE_SHAPE_READ_MARGIN>::from_raw(bom_short);
        assert(win.bom == 3u && win.size() == 103u && !win.has_safe_zone() && win.safe_end == win.base);

        flexser::StringArena arena;
        uint32_t off = 0u;
        char* p = arena.alloc_raw(64u, off);
        std::memset(p, 'Z', 40u);
        char* p2 = arena.realloc_slice(off, 40u, 32768u);
        assert(std::string_view(p2, 40u) == std::string(40, 'Z'));

        auto tiny = flexser::json::parse("[1,2,3]", {.max_depth = 1000000u}).value();
        assert(tiny.memory_bytes_reserved() <= 32768u);

        flexser::Document reused_doc;
        assert(flexser::json::parse_into(reused_doc, "[1,2,3]", {.max_depth = 1000000u}).has_value());
        assert(reused_doc.memory_bytes_reserved() <= 32768u);
    }

    // 20. SWAR 64-bit integer scanner: exact 8-digit (`r2 == 0`) boundary without shift-by-64 UB + colon rejection!
    {
        const std::string pad(128, ' ');
        auto rows = flexser::from_json<std::vector<SwarInt64Row>>(
            R"([{"a":12345678,"b":87654321},{"a":-12345678,"b":99999999},{"a":123456789,"b":9876543210}])" + pad
        ).value();
        assert(rows.size() == 3u);
        assert((rows[0] == SwarInt64Row{12345678LL, 87654321ULL}));
        assert((rows[1] == SwarInt64Row{-12345678LL, 99999999ULL}));
        assert((rows[2] == SwarInt64Row{123456789LL, 9876543210ULL}));

        auto yrows = flexser::from_yaml<std::vector<SwarInt64Row>>(
            "- a: 12345678\n  b: 87654321\n- a: -12345678\n  b: 99999999\n" + std::string(128, '\n')
        ).value();
        assert(yrows.size() == 2u);
        assert((yrows[0] == SwarInt64Row{12345678LL, 87654321ULL}));
        assert((yrows[1] == SwarInt64Row{-12345678LL, 99999999ULL}));

        assert(!flexser::from_json<SwarInt64Row>(R"({"a":1:2,"b":3})" + pad).has_value());
        assert(!flexser::from_json<SwarInt64Row>(R"({"a":12345678:2,"b":3})" + pad).has_value());
    }

    // 21. Adversarial generality: spaced/multiline/exponent GeoJSON tuples, >8B/>15B commented/CRLF TOML reuse,
    //     >64B nested/escaped UTF-8 predicted objects, and multi-chunk XML quoted-interior exits!
    {
        std::string geo = "{\n  \"coordinates\": [\n";
        for (int i = 0; i < 32; ++i) {
            if (i > 0) geo += ",\n";
            if (i == 11) {
                geo += "    [ -1.25e2, 4.5E+1, 0.0 ]";
            } else {
                geo += "    [ -141.00" + std::to_string(i) + " , 41.67" + std::to_string(i) + " , " + std::to_string(i) + " ]";
            }
        }
        geo += "\n  ]\n}";
        flexser::Document gdoc;
        assert(flexser::json::parse_into(gdoc, geo).has_value());
        assert(gdoc["coordinates"].size() == 32u);
        assert(gdoc["coordinates"][0].size() == 3u);
        assert(gdoc["coordinates"][11][0].as<double>() == -125.0);
        assert(gdoc["coordinates"][31][2].as<int>() == 31);
        assert(flexser::json::validate(geo).has_value());

        const std::string tail64(80, ' ');
        assert(!flexser::json::parse("[[1.2.3, 4.0], [5.0, 6.0]]" + tail64).has_value());
        assert(!flexser::json::parse("[[-01, 4.0], [5.0, 6.0]]" + tail64).has_value());
        assert(!flexser::json::parse("[[1 2, 4.0], [5.0, 6.0]]" + tail64).has_value());
        assert(!flexser::json::parse("[[1, 2] [3, 4]]" + tail64).has_value());
        assert(!flexser::json::parse("[[1., 2], [3, 4]]" + tail64).has_value());
        assert(!flexser::json::parse("[[.5, 2], [3, 4]]" + tail64).has_value());

        std::string toml_a = "# Leading cluster header comment\r\n\r\n";
        for (int i = 0; i < 16; ++i) {
            toml_a += "# Section comment " + std::to_string(i) + "\r\n";
            toml_a += "[nodes.service_endpoint_node_" + std::to_string(1000 + i) + "] # inline note\r\n";
            toml_a += "host = \"10.24.0." + std::to_string(i) + "\"\r\n";
            toml_a += "port = " + std::to_string(9000 + i) + "\r\n\r\n";
        }
        TomlAdvCluster cluster;
        for (int pass = 0; pass < 4; ++pass) {
            assert(flexser::from_toml_into(toml_a, cluster).has_value());
            assert(cluster.nodes.size() == 16u);
            assert((cluster.nodes["service_endpoint_node_1000"] == TomlAdvEndpoint{"10.24.0.0", 9000}));
            assert((cluster.nodes["service_endpoint_node_1015"] == TomlAdvEndpoint{"10.24.0.15", 9015}));
        }
        std::string toml_b =
            "# Subset in reverse order\n"
            "[nodes.service_endpoint_node_1015]\nhost = \"10.99.0.15\"\nport = 7015\n\n"
            "# Middle comment\n"
            "[nodes.service_endpoint_node_1002]\nhost = \"10.99.0.2\"\nport = 7002\n";
        for (int pass = 0; pass < 3; ++pass) {
            assert(flexser::from_toml_into(toml_b, cluster).has_value());
            assert(cluster.nodes.size() == 2u);
            assert((cluster.nodes["service_endpoint_node_1015"] == TomlAdvEndpoint{"10.99.0.15", 7015}));
            assert((cluster.nodes["service_endpoint_node_1002"] == TomlAdvEndpoint{"10.99.0.2", 7002}));
        }

        const std::string long_unesc = "stream-segment-prefix-" + std::string(60, 'a') + "-日本語";
        const std::string long_esc = "前缀UTF8文本-" + std::string(52, 'x') + "\\n\\\"quoted\\\"-\\u65E5\\u672C";
        std::string feed_json = "[";
        for (int i = 0; i < 8; ++i) {
            if (i > 0) feed_json += ',';
            feed_json += "{\"id\":" + std::to_string(i) +
                         ",\"body\":\"" + ((i & 1) ? long_esc : long_unesc) +
                         "\",\"profile\":{\"id\":" + std::to_string(100 + i) +
                         ",\"handle\":\"engineer_handle_24chars!\",\"bio\":\"" + long_unesc + "\\tverified\",\"active\":true}}";
        }
        feed_json += "]";
        flexser::Document fdoc;
        assert(flexser::json::parse_into(fdoc, feed_json).has_value());
        assert(fdoc.root().size() == 8u);
        assert(fdoc.root()[6]["body"].as_str() == long_unesc);
        assert(fdoc.root()[7]["profile"]["handle"].as_str() == "engineer_handle_24chars!");

        std::string bad_utf8_then_bad_esc = std::string("\"") + static_cast<char>(0xFF) + "abc\\q\"" + tail64;
        auto uerr = flexser::json::parse(bad_utf8_then_bad_esc);
        assert(!uerr.has_value() && uerr.error().code == flexser::ErrorCode::InvalidUtf8);

        const std::string o = "<";
        const std::string d_path = "M 10 20 " + std::string(140, 'L') + " Z";
        std::string xml_adv =
            o + "root kind=\"canvas\">\n"
            "    " + o + "item id=\"p0\" d=\"" + d_path + "\"/>\n"
            "    " + o + "item id=\"p1\" d=\"" + d_path + "\" tone=\"#112233\"/>\n"
            "    " + o + "group route=\"" + d_path + "\">" + o + "box w=\"10\" h=\"20\"/>" + o + "/group>\n"
            + o + "/root>\n";
        auto xdoc = flexser::xml::parse(xml_adv, {.strict_xml = true}).value();
        assert(xdoc.root().size() == 3u);
        assert(xdoc.root()[0].attr("d").value() == d_path);
        assert(xdoc.root()[1].attr("tone").value() == "#112233");
        assert(xdoc.root()[2].attr("route").value() == d_path);
    }

    std::cout << "ALL 21 RED-TEAM REGRESSION SUITES PASSED!\n";
    return 0;
}
