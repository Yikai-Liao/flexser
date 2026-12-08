// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <cassert>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

struct WideConfig20 {
    int f0=0, f1=1, f2=2, f3=3, f4=4, f5=5, f6=6, f7=7, f8=8, f9=9;
    int f10=10, f11=11, f12=12, f13=13, f14=14, f15=15, f16=16, f17=17, f18=18, f19=19;
    bool operator==(const WideConfig20&) const = default;
};

struct TomlReopenB { int x = 0; };
struct TomlReopenA { TomlReopenB b{}; int y = 0; };
struct TomlReopenC { int z = 0; };
struct TomlReopenRoot { TomlReopenA a{}; TomlReopenC c{}; };
struct YamlMergeOv { int a = 0; int port = 0; std::string host{}; };
struct YamlShadowVal { int v = 0; };
struct YamlShadowDoc { YamlShadowVal first{}; YamlShadowVal second{}; };
struct MidiSummaryView { uint16_t format = 0; uint16_t division = 0; };
struct PngDimsView { uint32_t width = 0; uint32_t height = 0; uint8_t channels = 0; };
struct CsvDefaultRow { int a = 0; int b = 42; };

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

    // 21. Single-Engine Red-Team Invariants: TOML B1 reopen, YAML B2 merge precedence, B3 epoch shadowing, M2 >16 merges, M3 tabs
    {
        auto tr = flexser::from_toml<TomlReopenRoot>("[a.b]\nx = 7\n[c]\nz = 9\n[a]\ny = 11\n").value();
        assert(tr.a.b.x == 7 && tr.c.z == 9 && tr.a.y == 11);
        assert(!flexser::from_toml<TomlReopenRoot>("[a]\ny = 1\n[c]\nz = 2\n[a]\ny = 3\n").has_value());

        const std::string y_b2 =
            "defs: &d\n  a: 99\n  port: \"invalid_placeholder\"\n  host: db.internal\n"
            "svc:\n  a: 1\n  <<: *d\n  port: 5432\n";
        struct YamlB2Root { YamlMergeOv svc{}; };
        auto yb2 = flexser::from_yaml<YamlB2Root>(y_b2).value();
        assert(yb2.svc.a == 1 && yb2.svc.port == 5432 && yb2.svc.host == "db.internal");

        const std::string y_b3 = "t1: &x\n  v: 10\nfirst: *x\nt2: &x\n  v: 20\nsecond: *x\n";
        auto yb3 = flexser::from_yaml<YamlShadowDoc>(y_b3).value();
        assert(yb3.first.v == 10 && yb3.second.v == 20);

        std::string y_m2;
        for (int i = 0; i < 20; ++i)
            y_m2 += "m" + std::to_string(i) + ": &m" + std::to_string(i) + " { f" + std::to_string(i) + ": " + std::to_string(100 + i) + " }\n";
        y_m2 += "merged:\n  <<: [";
        for (int i = 0; i < 20; ++i) y_m2 += (i ? ", *m" : "*m") + std::to_string(i);
        y_m2 += "]\n";
        struct YamlM2Root { WideConfig20 merged{}; };
        auto ym2 = flexser::from_yaml<YamlM2Root>(y_m2).value();
        assert(ym2.merged.f0 == 100 && ym2.merged.f15 == 115 && ym2.merged.f19 == 119);
        assert(!flexser::yaml::validate("a:\n\tb: 1\n").has_value());
        assert(!flexser::yaml::validate("a:\n \tb: 1\n").has_value());
        assert(!flexser::from_yaml<YamlShadowVal>("v: 1\nv: 2\n").has_value());
        assert(!flexser::from_toml<TomlReopenRoot>("[a]\ny = 1\n[a]\ny = 2\n").has_value());

        // >32-deep TOML/INI SectionPath serialization preserves every path segment
        std::string deep_hdr = "[";
        for (int i = 0; i < 36; ++i) {
            if (i > 0) deep_hdr += '.';
            deep_hdr += 's' + std::to_string(i);
        }
        deep_hdr += "]";
        auto deep_doc = flexser::toml::parse(deep_hdr + "\nk = 7\n").value();
        const std::string ini_deep = flexser::ini::write_string(deep_doc);
        assert(ini_deep.find(deep_hdr) != std::string::npos);

        // Short reused CSV row restores declared struct defaults (b = 42) rather than zero
        std::vector<CsvDefaultRow> csv_rows{{99, 99}};
        assert(flexser::csv::read_direct_into("a,b\n7\n", csv_rows).has_value());
        assert(csv_rows.size() == 1u && csv_rows[0].a == 7 && csv_rows[0].b == 42);
    }

    // 22. SMF MIDI 1.0 Single-Engine Codec: Running-Status compression, Meta/SysEx, DOM & firewall
    {
        flexser::midi::MidiFile mf{};
        mf.format = 1u; mf.num_tracks = 2u; mf.division = 480u;
        flexser::midi::MidiTrack t0{}, t1{};
        t0.events.push_back({0u, 0xFFu, 0x51u, 0u, {0x07u, 0xA1u, 0x20u}});
        t0.events.push_back({0u, 0xF0u, 0u, 0u, {0x7Eu, 0x7Fu, 0x09u, 0x01u, 0xF7u}});
        t0.events.push_back({0u, 0xFFu, 0x2Fu, 0u, {}});
        t1.events.push_back({0u, 0xC0u, 40u, 0u, {}});
        t1.events.push_back({0u, 0x90u, 60u, 100u, {}});
        t1.events.push_back({120u, 0x90u, 64u, 96u, {}});
        t1.events.push_back({240u, 0x80u, 60u, 0u, {}});
        t1.events.push_back({0u, 0x80u, 64u, 0u, {}});
        t1.events.push_back({0u, 0xFFu, 0x2Fu, 0u, {}});
        mf.tracks = {t0, t1};

        const std::string wire = flexser::to_midi(mf);
        assert(flexser::detect_format(wire) == flexser::Format::Midi);
        assert(flexser::midi::validate(wire).has_value());
        auto rt = flexser::from_midi<flexser::midi::MidiFile>(wire).value();
        assert(rt == mf);
        auto sum = flexser::from_midi<MidiSummaryView>(wire).value();
        assert(sum.format == 1u && sum.division == 480u);
        auto mdoc = flexser::parse(wire).value();
        assert(flexser::midi::write_bytes(mdoc) == wire);

        // Reject data byte without running status & 5-byte VLQ overflow (T16)
        std::string bad_rs("MThd\x00\x00\x00\x06\x00\x00\x00\x01\x01\xE0MTrk\x00\x00\x00\x04\x00\x3C\x64\x00", 26u);
        assert(!flexser::midi::validate(bad_rs).has_value());
        std::string bad_vlq("MThd\x00\x00\x00\x06\x00\x00\x00\x01\x01\xE0MTrk\x00\x00\x00\x06\x81\x81\x81\x81\x01\xFF", 28u);
        assert(!flexser::midi::validate(bad_vlq).has_value());
    }

    // 23. PNG Single-Engine Codec: SIMD scanlines, B7 1-byte fragmented IDAT chunks, B8 zero-bloat DOM & CRC/Adler32 firewall
    {
        flexser::png::PngImage img{};
        img.width = 24u; img.height = 16u; img.bit_depth = 8u; img.color_type = 6u;
        img.interlace = 0u; img.channels = 4u; img.stride = 96u;
        img.texts.push_back({"Software", "Flexser Universal Engine"});
        img.pixels.resize(24u * 16u * 4u);
        for (uint32_t y = 0; y < 16u; ++y) {
            for (uint32_t x = 0; x < 24u; ++x) {
                const size_t o = (y * 24u + x) * 4u;
                img.pixels[o + 0] = static_cast<uint8_t>(x * 10u + y);
                img.pixels[o + 1] = static_cast<uint8_t>(y * 15u);
                img.pixels[o + 2] = static_cast<uint8_t>((x ^ y) * 9u);
                img.pixels[o + 3] = 255u;
            }
        }
        const std::string png_wire = flexser::to_png(img);
        assert(flexser::detect_format(png_wire) == flexser::Format::Png);
        assert(flexser::png::validate(png_wire).has_value());
        auto rt_png = flexser::from_png<flexser::png::PngImage>(png_wire).value();
        assert(rt_png == img);
        auto dims = flexser::from_png<PngDimsView>(png_wire).value();
        assert(dims.width == 24u && dims.height == 16u && dims.channels == 4u);
        auto pdoc = flexser::parse(png_wire).value();
        assert(pdoc.root()["pixels"].kind() == flexser::NodeKind::Bytes);
        assert(pdoc.node_count() < 32u);

        // B7 adversarial test: split IDAT payload into 1-byte IDAT chunks separated by 12B [CRC32|len|4CC] boundaries!
        const size_t idat_tag = png_wire.find("IDAT");
        assert(idat_tag != std::string::npos && idat_tag >= 4u);
        const auto* ub = reinterpret_cast<const uint8_t*>(png_wire.data());
        const uint32_t idat_len = flexser::core::binary::load_be32(ub + idat_tag - 4u);
        std::string frag_png(png_wire.substr(0, idat_tag - 4u));
        flexser::detail::ByteSink fsink(frag_png.size() + idat_len * 13u + 32u);
        fsink.put_sv(frag_png);
        for (uint32_t i = 0; i < idat_len; ++i) {
            flexser::core::binary::put_be32(fsink, 1u);
            fsink.put_raw("IDAT", 4u);
            const uint8_t one = ub[idat_tag + 4u + i];
            fsink.put_char(static_cast<char>(one));
            uint32_t c = flexser::core::binary::crc32_ieee(reinterpret_cast<const uint8_t*>("IDAT"), 4u, 0u);
            c = flexser::core::binary::crc32_ieee(&one, 1u, c);
            flexser::core::binary::put_be32(fsink, c);
        }
        fsink.put_sv(png_wire.substr(idat_tag + 4u + idat_len + 4u));
        const std::string frag_wire = fsink.to_string();
        auto rt_frag = flexser::from_png<flexser::png::PngImage>(frag_wire).value();
        assert(rt_frag.pixels == img.pixels);

        std::string bad_crc = png_wire;
        bad_crc[idat_tag + 5u] ^= 0x01;
        assert(!flexser::png::validate(bad_crc).has_value());

        // Non-consecutive IDAT chunks (interleaved ancillary chunk) must be rejected per PNG spec
        if (idat_len >= 2u) {
            flexser::detail::ByteSink ncsink(png_wire.size() + 64u);
            ncsink.put_sv(png_wire.substr(0, idat_tag - 4u));
            auto put_chk = [&](const char t4[4], const uint8_t* d, size_t n) {
                flexser::core::binary::put_be32(ncsink, static_cast<uint32_t>(n));
                ncsink.put_raw(t4, 4u);
                if (n > 0u) ncsink.put_raw(reinterpret_cast<const char*>(d), n);
                uint32_t c = flexser::core::binary::crc32_ieee(reinterpret_cast<const uint8_t*>(t4), 4u, 0u);
                if (n > 0u) c = flexser::core::binary::crc32_ieee(d, n, c);
                flexser::core::binary::put_be32(ncsink, c);
            };
            put_chk("IDAT", ub + idat_tag + 4u, 1u);
            const uint8_t txt[] = {'k', 0u, 'v'};
            put_chk("tEXt", txt, sizeof(txt));
            put_chk("IDAT", ub + idat_tag + 5u, idat_len - 1u);
            ncsink.put_sv(png_wire.substr(idat_tag + 4u + idat_len + 4u));
            assert(!flexser::png::validate(ncsink.to_string()).has_value());
        }
    }

    // 24. FLAC Single-Engine Codec: 16-bit & 32-bit full-scale Mid-Side (T18), VorbisComment, zero-bloat DOM & CRC8/16/MD5 firewall
    {
        flexser::flac::FlacAudio fa{};
        fa.min_block_size = 256u; fa.max_block_size = 256u;
        fa.sample_rate = 48000u; fa.channels = 2u; fa.bits_per_sample = 32u;
        fa.vendor = "Flexser 1.0";
        fa.comments = {"TITLE=Universal Engine", "ENCODER=Flexser"};
        std::vector<int32_t> pcm(512u * 2u);
        pcm[0] = 2147483646;  pcm[1] = 2147483644;  // T18: L + R > INT32_MAX (requires 33-bit Mid-Side!)
        pcm[2] = -2147483646; pcm[3] = -2147483640;
        pcm[4] = 2147483645;  pcm[5] = -2147483645; // T18: L - R > INT32_MAX (33-bit Side subframe!)
        for (size_t i = 3; i < 512u; ++i) {
            const int32_t base_v = static_cast<int32_t>((i * 4096u) - 1048576);
            pcm[i * 2u + 0] = base_v + static_cast<int32_t>(i & 15u);
            pcm[i * 2u + 1] = base_v - static_cast<int32_t>((i * 3u) & 15u);
        }
        fa.set_samples_i32(pcm);

        const std::string flac_wire = flexser::to_flac(fa);
        assert(flexser::detect_format(flac_wire) == flexser::Format::Flac);
        assert(flexser::flac::validate(flac_wire).has_value());
        auto rt_flac = flexser::from_flac<flexser::flac::FlacAudio>(flac_wire).value();
        assert(rt_flac.sample_rate == 48000u && rt_flac.channels == 2u && rt_flac.bits_per_sample == 32u);
        assert(rt_flac.vendor == "Flexser 1.0" && rt_flac.comments.size() == 2u);
        assert(rt_flac.pcm_s32le == fa.pcm_s32le);
        auto fdoc = flexser::parse(flac_wire).value();
        assert(fdoc.root()["pcm_s32le"].kind() == flexser::NodeKind::Bytes);
        assert(fdoc.node_count() < 32u);

        std::string bad_md5 = flac_wire;
        bad_md5[26] ^= 0xFF;
        assert(!flexser::flac::validate(bad_md5).has_value());
        std::string bad_crc16 = flac_wire;
        bad_crc16.back() ^= 0x01;
        assert(!flexser::flac::validate(bad_crc16).has_value());

        // Regression: negative mid-side stereo reconstruction without signed-shift UB
        {
            int64_t mid = 0, side = 0;
            int32_t out_l = 0, out_r = 0;
            flexser::core::binary::encode_mid_side_i64(-1000, -1001, mid, side);
            assert(mid < 0);
            flexser::core::binary::decode_mid_side_i64(mid, side, out_l, out_r);
            assert(out_l == -1000 && out_r == -1001);
        }

        // Regression: MIDI delta-time 0x0FFFFFFF round-trip and > 0x0FFFFFFF split into valid SMF
        {
            flexser::midi::MidiFile mf{};
            mf.format = 0u; mf.division = 480u;
            flexser::midi::MidiTrack trk{};
            trk.events.push_back({0x0FFFFFFFu, 0x90u, 60u, 100u, {}});
            trk.events.push_back({0x10000000u, 0x80u, 60u, 0u, {}});
            mf.tracks.push_back(std::move(trk));
            const std::string midi_wire = flexser::to_midi(mf);
            assert(flexser::midi::validate(midi_wire).has_value());
            auto rt_m = flexser::from_midi<flexser::midi::MidiFile>(midi_wire).value();
            assert(rt_m.tracks.size() == 1u);
            assert(rt_m.tracks[0].events[0].delta_ticks == 0x0FFFFFFFu);
            uint64_t total_ticks = 0;
            for (const auto& ev : rt_m.tracks[0].events) total_ticks += ev.delta_ticks;
            assert(total_ticks == uint64_t{0x0FFFFFFFu} + uint64_t{0x10000000u});
        }

        // Regression: TOML EOF without trailing newline, short trailing '[', and >=18-segment typed paths
        {
            struct SimplePort { int port = 0; };
            auto p1 = flexser::from_toml<SimplePort>("port = 42").value();
            auto p2 = flexser::from_toml<SimplePort>("port = 42\n").value();
            assert(p1.port == 42 && p2.port == 42);
            assert(!flexser::from_toml<SimplePort>("port = 42\n[").has_value());

            struct L18 { int val = 0; };
            struct L17 { L18 s18; }; struct L16 { L17 s17; }; struct L15 { L16 s16; };
            struct L14 { L15 s15; }; struct L13 { L14 s14; }; struct L12 { L13 s13; };
            struct L11 { L12 s12; }; struct L10 { L11 s11; }; struct L09 { L10 s10; };
            struct L08 { L09 s09; }; struct L07 { L08 s08; }; struct L06 { L07 s07; };
            struct L05 { L06 s06; }; struct L04 { L05 s05; }; struct L03 { L04 s04; };
            struct L02 { L03 s03; }; struct L01 { L02 s02; }; struct L00 { L01 s01; };
            auto deep = flexser::from_toml<L00>(
                "[s01.s02.s03.s04.s05.s06.s07.s08.s09.s10.s11.s12.s13.s14.s15.s16.s17.s18]\nval = 777").value();
            assert(deep.s01.s02.s03.s04.s05.s06.s07.s08.s09.s10.s11.s12.s13.s14.s15.s16.s17.s18.val == 777);
        }
    }

    std::cout << "ALL 24 RED-TEAM REGRESSION SUITES PASSED!\n";
    return 0;
}
