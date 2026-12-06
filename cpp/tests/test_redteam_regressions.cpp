// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <cassert>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

struct WideConfig20 {
    int f0=0, f1=1, f2=2, f3=3, f4=4, f5=5, f6=6, f7=7, f8=8, f9=9;
    int f10=10, f11=11, f12=12, f13=13, f14=14, f15=15, f16=16, f17=17, f18=18, f19=19;
    bool operator==(const WideConfig20&) const = default;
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

    std::cout << "ALL 10 RED-TEAM REGRESSION SUITES PASSED!\n";
    return 0;
}
