// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#ifdef FLEXSER_TEST_DENSE
#include <ankerl/unordered_dense.h>
#endif

#include <bit>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <random>

namespace {

void check(bool condition, const char* label) {
    if (condition) return;
    std::cerr << label << '\n';
    std::abort();
}

struct Views { std::string_view value; };
struct Owning { std::string value; };
struct Number { int value; };

struct ReentrantSequence {
    using value_type = int;
    std::vector<int> items;

    void clear() { items.clear(); }
    auto begin() const { return items.begin(); }
    auto end() const { return items.end(); }
    size_t size() const { return items.size(); }
    void push_back(int item) {
        check(bool(flexser::json::validate("null")), "nested JSON validation succeeds");
        items.push_back(item);
    }
};

void ownership_and_containers() {
    auto parsed = flexser::json::parse(std::string(R"({"value":"old","items":[1,2]})"));
    check(bool(parsed), "owned JSON parses");
    auto node = parsed->root()["value"];
    auto item = (*parsed)["items"].first_child();
    flexser::Document moved = std::move(*parsed);
    flexser::Document reassigned;
    reassigned = std::move(moved);
    check(node.text() == "old" && node.document() == &reassigned, "move keeps text and owner identity");
    check(item.next_sibling().as<int>() == 2, "siblings survive move");
    auto xml_doc = flexser::xml::parse(std::string("<r><x>stable</x></r>")).value();
    auto descendants = xml_doc.root().descendants("x");
    flexser::Document xml_moved(std::move(xml_doc));
    check((*descendants.begin()).text() == "stable", "ranges survive move");
    auto missing_range = flexser::Node{}.descendants();
    check(missing_range.begin() == missing_range.end(), "null descendants are empty");

    constexpr std::string_view escaped = R"({"value":"a\nb"})";
    auto live = flexser::json::parse(escaped).value();
    check(flexser::from_doc<Views>(live).value().value == "a\nb", "retained document owns decoded view");
    auto ephemeral = flexser::from_doc<Views>(flexser::json::parse(escaped).value());
    check(!ephemeral && ephemeral.error().code == flexser::ErrorCode::UnbufferedEscapeInView, "temporary escaped view");
    check(flexser::from_doc<Owning>(flexser::json::parse(escaped).value()).value().value == "a\nb", "temporary owning value");
    auto rvalue = flexser::from_json<Views>(std::string(R"({"value":"plain"})"));
    check(!rvalue && rvalue.error().code == flexser::ErrorCode::UnbufferedEscapeInView, "rvalue source owns its text");
    auto xml = flexser::from_xml<Views>("<r><value>a&amp;b</value></r>");
    check(!xml && xml.error().code == flexser::ErrorCode::UnbufferedEscapeInView, "XML convenience view rejects arena");
    auto yaml = flexser::from_yaml<Views>("value: |\n  block\n");
    check(!yaml && yaml.error().code == flexser::ErrorCode::UnbufferedEscapeInView, "YAML block view rejects arena");

    using ViewMap = std::map<std::string_view, int>;
    constexpr std::string_view wire = R"({"foo":2,"":3})";
    auto map = flexser::from_json<ViewMap>(wire).value();
    auto retained = flexser::json::parse(wire).value();
    const auto other = flexser::from_doc<ViewMap>(retained).value();
    check(map == other && map.find("foo")->first.data() == wire.data() + 2, "JSON map uses borrowed keys including empty keys");
    auto bad_map = flexser::from_json<ViewMap>(R"({"f\u006fo":2})");
    check(!bad_map && bad_map.error().code == flexser::ErrorCode::UnbufferedEscapeInView, "escaped map keys need retained storage");
    check(flexser::from_json<std::deque<int>>("[2,3]").value() == std::deque<int>{2,3}, "deque serde");
    check(flexser::to_json(std::list<int>{3,4}) == "[3,4]", "list serde");
    check(flexser::from_json<std::vector<bool>>("[true,false]").value() == std::vector<bool>{true,false}, "proxy elements");
#ifdef FLEXSER_TEST_DENSE
    using DenseViews = ankerl::unordered_dense::map<std::string_view, int>;
    using DenseStrings = ankerl::unordered_dense::map<std::string, int>;
    static_assert(flexser::reflect::StringMapLike<DenseViews>);
    static_assert(flexser::reflect::StringMapLike<DenseStrings>);
    auto dense = flexser::from_json<DenseViews>(wire).value();
    check(dense.find("foo")->first.data() == wire.data() + 2, "ankerl zero-copy key");
    check(flexser::from_doc<DenseViews>(retained).value().at("") == 3, "ankerl DOM view map");
    check(flexser::from_json<DenseStrings>(R"({"f\u006fo":2})").value().at("foo") == 2, "ankerl owning key");
    check(flexser::json::validate(flexser::to_json(dense)).has_value(), "ankerl writer");
#endif
}

void json_paths_and_float() {
    using NumberKeys = flexser::reflect::CompileTimeKeyMap<Number>;
    static_assert(NumberKeys::kTable.perfect && NumberKeys::kTable.slots[0].field_plus_1 == 0);
    auto short_empty_key = flexser::from_json<Number>(R"({"":0})");
    auto padded_empty_key = flexser::from_json<Number>(R"({"":0,"value":17})");
    check(short_empty_key && short_empty_key->value == 0, "short empty JSON key is an unknown field");
    check(padded_empty_key && padded_empty_key->value == 17, "padded empty JSON key is an unknown field");

    ReentrantSequence nested;
    check(flexser::json::read_direct_into("[12,34]", nested) && nested.items == std::vector<int>{12, 34},
          "reentrant typed read keeps the outer JSON index");
    const auto split_scalar = "[" + std::string(62, ' ') + "true]";
    check(flexser::json::parse(split_scalar) && flexser::json::validate(split_scalar) &&
        flexser::from_json<std::vector<bool>>(std::string_view(split_scalar)).value() == std::vector<bool>{true},
        "unquoted scalar can cross the 64-byte boundary");
    for (size_t boundary : {63u, 64u, 65u}) {
        std::string pad = "{\"ignored\":";
        pad.resize(boundary, ' ');
        const auto valid = pad + R"([true,null,{"":"\u0020"}],"value":3})";
        check(flexser::json::parse(valid) && flexser::json::validate(valid) &&
            flexser::from_json<Number>(valid).value().value == 3, "shared JSON reader accepts tokens across SIMD blocks");
        const auto invalid = pad + R"([true null],"value":3})";
        check(!flexser::json::parse(invalid) && !flexser::json::validate(invalid) &&
            !flexser::from_json<Number>(invalid), "shared JSON reader rejects unseparated tokens across SIMD blocks");
    }
    for (auto wire : {R"({"ignored":[{]})", R"({"ignored":[1,]})", R"({"ignored":[bad]})",
                      R"({"ignored":{"x" 1}})", R"({"ignored":{"x":"\x"}})", "{\"ignored\":[0\v]}"}) {
        check(!flexser::from_json<Number>(wire), "validate skipped JSON fields");
    }
    constexpr std::string_view empty_nested = R"({"ignored":[[]]})";
    check(!flexser::from_json<Number>(empty_nested, {.max_depth = 2}), "skip checks empty container depth");
    check(!flexser::json::parse("[[]]", {.max_depth = 1}), "DOM checks empty container depth");
    for (auto wire : {R"({"value":"1"})", R"({"value":1.0})", R"({"value":null})", R"({"value":[]})"}) {
        auto doc = flexser::json::parse(wire).value();
        check(!flexser::from_doc<Number>(doc) && !flexser::from_json<Number>(wire), "consistent JSON numeric contract");
    }

    for (size_t size : {5u, 47u, 3000u, 40000u}) {
        std::string target(size, '\\');
        const std::string input = target;
        Views value{std::string_view(target).substr(1)};
        flexser::to_json_into(value, target);
        auto result = flexser::from_json<Owning>(target);
        check(result && result->value == input.substr(1), "in-place JSON output uses stable source bytes");
    }

    std::mt19937_64 rng(20261203);
    std::string output;
    auto verify = [&]<typename T, typename U>(T value, U bits) {
        if (!std::isfinite(value)) return;
        flexser::to_json_into(value, output);
        const auto direct = flexser::from_json<T>(output);
        auto doc = flexser::json::parse(output);
        const auto dom = flexser::from_doc<T>(*doc);
        check(direct && dom && std::bit_cast<U>(*direct) == bits && std::bit_cast<U>(*dom) == bits,
              "shortest output preserves IEEE representation");
    };
    check(flexser::to_json(1.0) == "1" && flexser::to_json(-0.0) == "-0", "shortest JSON float syntax");
    verify(-0.0, uint64_t{1} << 63);
    verify(0.0, uint64_t{0});
    verify(std::numeric_limits<double>::denorm_min(), uint64_t{1});
    verify(std::numeric_limits<double>::max(), std::bit_cast<uint64_t>(std::numeric_limits<double>::max()));
    for (size_t i = 0; i < 150000; ++i) {
        const auto bits = rng();
        verify(std::bit_cast<double>(bits), bits);
        const auto narrow = static_cast<uint32_t>(bits);
        verify(std::bit_cast<float>(narrow), narrow);
    }
}

void xml_and_configs() {
    constexpr flexser::xml::ParseOptions strict{};
    for (std::string_view invalid : {"<r>]]></r>", "<r>\x01</r>"}) {
        flexser::xml::PullParser pull(invalid, strict);
        while (pull.next()) {}
        flexser::xml::StreamReader stream(strict);
        auto ignore = [](auto) {};
        const auto fed = stream.feed(invalid, ignore);
        check(!flexser::xml::parse(invalid, strict) && pull.has_error() && (!fed || !stream.finish(ignore)),
              "strict XML character checks agree across parsers");
    }
    {
        flexser::xml::StreamReader stream(strict);
        std::string text;
        auto collect = [&](const auto& event) {
            if (event.kind == flexser::xml::EventKind::Text) text.append(event.text);
        };
        check(stream.feed("\xEF\xBB\xBF<?xml version='1.0'?><r>", collect) &&
              stream.feed("\xEF\xBB\xBFx</r>", collect) && stream.finish(collect) && text == "\xEF\xBB\xBFx",
              "XML stream strips the initial BOM and preserves U+FEFF in a later fragment");
        flexser::xml::StreamReader misplaced(strict);
        check(misplaced.feed("<r>", collect) && !misplaced.feed("<?xml version='1.0'?>", collect),
              "XML stream rejects a declaration at the start of a later fragment");

        constexpr std::string_view mismatched = "<r><s></r>";
        for (size_t width = 1; width <= mismatched.size(); ++width) {
            flexser::xml::StreamReader reader(strict);
            flexser::Result<void> result;
            for (size_t offset = 0; offset < mismatched.size() && result; offset += width)
                result = reader.feed(mismatched.substr(offset, width), collect);
            check(!result && result.error().offset == 6, "XML tag error offset is independent of chunk size");
        }
    }
    for (size_t i = 0; i < 128; ++i) {
        const auto padding = std::string(i, 'x');
        const auto xml = "<r>" + padding + "\"<leaf a='1>0'/>\"</r>";
        auto doc = flexser::xml::parse(xml);
        check(doc && doc->root()["leaf"].attr("a").value() == "1>0", "XML quote before a tag");
        const auto bad = "<r>" + padding + "<a b='\"\xC0\xAF'/></r>";
        check(!flexser::xml::parse(bad), "XML validates UTF-8 across windows");
    }
    for (auto invalid : {"<x a='1' a='2'/>", "<x a='&amp;' a='3'/>", "<x no?='1'/>",
                         "<x><!--x--y--></x>", "<x>foo]]>bar</x>", "<x a='&#x110000;'/>"})
        check(!flexser::xml::parse(invalid), "XML rejects malformed input");
    auto xml = flexser::xml::parse("<r foo='a\t\r\nb&#10;c'><x foo='2'/><![CDATA[a\rb]]></r>").value();
    check(xml.root().attr("foo").value() == "a  b\nc" && xml.root().text() == "a\nb", "XML normalizes literal line endings");
    auto attrs = flexser::xml::xpath(xml, "//@foo").value();
    check(attrs.size() == 2 && attrs[1].value() == "2", "descendant attributes");

    auto dtd = flexser::xml::parse(
        R"(<!DOCTYPE r [<!ENTITY % decl "<!ENTITY word 'hello'>"> %decl; <!ATTLIST r tokens NMTOKENS #IMPLIED>]><r tokens="  a   b ">&word;</r>)");
    check(dtd && dtd->root().text() == "hello" && dtd->root().attr("tokens").value() == "a b", "DTD parameter entity and attribute type");
    check(!flexser::xml::parse(R"(<!DOCTYPE r [<!ENTITY loop "&loop;">]><r>&loop;</r>)"), "reject recursive entity");

    auto toml = flexser::toml::parse(R"([root.leaf]
time=2024-02-29T12:34:56Z
[root]
"name.with.dot" = ["hello", { a.b = 1 }, 0x10]
)").value();
    check(toml["root"]["leaf"]["time"].kind() == flexser::NodeKind::OffsetDateTime, "TOML temporal kind");
    check(toml["root"]["name.with.dot"][1]["a"]["b"].as<int>() == 1, "TOML table and array state");
    auto escaped_prefix = flexser::toml::parse(R"(["a\t".one]
["a\t".two]
"x\t" = "y\t"
)");
    check(escaped_prefix && (*escaped_prefix)["a\t"]["two"]["x\t"].byte_offset() == 4,
          "repeated escaped TOML headers preserve the arena offset of later escaped fields");
    auto ydoc = flexser::yaml::parse("%YAML 1.2\n---\nbase: &b {x: 1, y: 2}\nobj: {<<: *b, x: 4}\nfold: >-\n  a\n  b\n").value();
    check(ydoc["obj"]["x"].as<int>() == 4 && ydoc["obj"]["y"].as<int>() == 2, "YAML merge precedence");
    check(ydoc["fold"].text() == "a b", "YAML folded block");
    check(!flexser::yaml::parse("x: &x [*x]\n"), "YAML alias cycle is rejected");
    check(!flexser::yaml::parse("good: yes\nx: \"unclosed\n"), "YAML SIMD engine checks complete input");

    const std::map<std::string, std::string> conf{{"a:b", "a\\b\t\n\x01\x7f"}};
    for (auto format : {flexser::Format::Toml, flexser::Format::Yaml, flexser::Format::Ini, flexser::Format::Env}) {
        const auto text = format == flexser::Format::Toml ? flexser::to_toml(conf)
            : format == flexser::Format::Yaml ? flexser::to_yaml(conf)
            : format == flexser::Format::Ini ? flexser::to_ini(conf) : flexser::to_env(conf);
        const auto doc = flexser::parse(text, format);
        check(doc && (*doc)["a:b"].text() == conf.begin()->second, "special config keys and controls round-trip");
    }
}

namespace {
struct DirectEndpointCfg {
    std::string_view host;
    int port = 0;
    bool tls = false;
};
struct DirectNestedYamlCfg {
    DirectEndpointCfg upstream;
    DirectEndpointCfg admin;
};
} // namespace

void optimized_parser_paths() {
    using namespace flexser;
    for (const auto invalid : {"<r a=>", "<r a=/>", R"(<r a="v"a="w"/>)",
                               R"(<r common01suffix="v" common01suffix="w"/>)"}) {
        check(!xml::parse(invalid), "fused XML tag lexer rejects malformed attributes");
    }
    auto xml_doc = xml::parse("<?xml version=\"1.0\" encoding=\"UTF-8\"?><r common01a=\"x>y\" common01b='z&#10;\tq'/>");
    check(xml_doc && xml_doc->root().attr("common01a").value() == "x>y" &&
          xml_doc->root().attr("common01b").value() == "z\n q",
          "fused XML tag lexer preserves attribute spans with XML declaration");

    constexpr std::string_view records =
        "host: example.test\r\n"
        "service:\r\n"
        "  - name: web\r\n"
        "    port: 8443\r\n"
        "  - name: db\r\n"
        "    enabled: False\r\n"
        "state: ready";
    auto yaml_doc = yaml::parse(records);
    check(yaml_doc && yaml_doc->root()["service"][1]["name"].text() == "db" &&
          yaml_doc->root()["state"].text() == "ready", "plain YAML records followed by a root field");
    check(!yaml::parse("service:\n  - name: web\n    name: db\n"), "duplicate YAML record key");
    check(!yaml::parse("host: -\n"), "YAML sequence marker cannot be a plain inline scalar");

    constexpr std::string_view nested_yaml =
        "# Gateway config\n"
        "upstream: # primary\n"
        "  host: api.flexser.dev\n"
        "  port: 8443\n"
        "  tls: true\n"
        "admin:\n"
        "  host: 127.0.0.1\n"
        "  port: 9090\n"
        "  tls: false\n";
    auto direct_yaml = from_yaml<DirectNestedYamlCfg>(nested_yaml);
    check(direct_yaml && direct_yaml->upstream.host == "api.flexser.dev" &&
          direct_yaml->upstream.port == 8443 && direct_yaml->upstream.tls &&
          direct_yaml->admin.host == "127.0.0.1" && direct_yaml->admin.port == 9090 && !direct_yaml->admin.tls,
          "direct multi-level YAML serde with comments");

    constexpr std::string_view direct_toml_src = "host = \"edge.flexser.dev\"\nport = 443\ntls = true\n";
    auto direct_toml = from_toml<DirectEndpointCfg>(direct_toml_src);
    check(direct_toml && direct_toml->host == "edge.flexser.dev" && direct_toml->port == 443 && direct_toml->tls,
          "direct TOML zero-copy serde");
    auto bad_toml_view = from_toml<Views>("value = \"a\\nb\"\n");
    check(!bad_toml_view && bad_toml_view.error().code == ErrorCode::UnbufferedEscapeInView,
          "direct TOML rejects escaped view");

    constexpr std::string_view direct_ini_src = "host = ini.flexser.dev\nport = 8080\ntls = true\n";
    auto direct_ini = from_ini<DirectEndpointCfg>(direct_ini_src);
    check(direct_ini && direct_ini->host == "ini.flexser.dev" && direct_ini->port == 8080 && direct_ini->tls,
          "direct INI zero-copy serde");

    constexpr std::string_view direct_env_src = "host=env.flexser.dev\nport=7070\ntls=true\n";
    auto direct_env = from_env<DirectEndpointCfg>(direct_env_src);
    check(direct_env && direct_env->host == "env.flexser.dev" && direct_env->port == 7070 && direct_env->tls,
          "direct ENV zero-copy serde");

    constexpr std::string_view direct_xml_src =
        "<?xml version=\"1.0\"?><cfg host=\"xml.flexser.dev\"><port>6060</port><tls>true</tls></cfg>";
    auto direct_xml = from_xml<DirectEndpointCfg>(direct_xml_src);
    check(direct_xml && direct_xml->host == "xml.flexser.dev" && direct_xml->port == 6060 && direct_xml->tls,
          "direct XML zero-copy attribute and child serde");

    check(!toml::parse("a = 1\nb = 2\nc = 3\nd = 4\ne = 5\na = 6\n"),
          "indexed TOML table retains keys inserted through its sibling list");
    auto toml_doc = toml::parse(R"(a = "raw\ntext"
b = 123
)");
    check(toml_doc && toml_doc->root()["a"].text() == "raw\ntext" &&
          toml_doc->root()["b"].as<int>() == 123, "TOML escape fallback preserves the prefix");

    // Verify single-pass zero-veto Mixed YAML (directives, anchors, merge, escapes, block scalar + clean runs)
    constexpr std::string_view mixed_yaml_src =
        "%YAML 1.2\n---\n"
        "_defs: &defs\n  port: 8443\n  tls: true\n"
        "nodes:\n"
        "  - host: clean-0.dev\n    port: 8080\n    tls: false\n"
        "  - <<: *defs\n    host: \"esc\\thost.dev\"\n"
        "  - host: clean-2.dev\n    port: 9090\n    tls: true\n";
    auto my_doc = yaml::parse(mixed_yaml_src);
    check(my_doc && my_doc->root()["nodes"][0]["host"].text() == "clean-0.dev" &&
          my_doc->root()["nodes"][1]["host"].text() == "esc\thost.dev" &&
          my_doc->root()["nodes"][1]["port"].as<int>() == 8443 &&
          my_doc->root()["nodes"][2]["port"].as<int>() == 9090,
          "unified single-pass mixed YAML DOM");

    // Verify single-pass Mixed TOML + duplicate detection + non-contiguous table promotion
    constexpr std::string_view mixed_toml_src =
        "[nodes.n0]\nhost = \"a.dev\"\nport = 80\ntls = true\n"
        "# mid-stream comment + hex literal\n"
        "[nodes.n1]\nhost = \"b.dev\"\nport = 0x1bb\ntls = false\n"
        "[nodes.n2]\nhost = \"c.dev\"\nport = 8080\ntls = true\n"
        "[extra]\nok = true\n"
        "[nodes.n0.sub]\ntag = 7\n";
    auto mt_doc = toml::parse(mixed_toml_src);
    check(mt_doc && mt_doc->root()["nodes"]["n1"]["port"].as<int>() == 443 &&
          mt_doc->root()["nodes"]["n2"]["port"].as<int>() == 8080 &&
          mt_doc->root()["nodes"]["n0"]["sub"]["tag"].as<int>() == 7,
          "unified single-pass mixed TOML DOM with mid-stream staging promotion");
    check(!toml::parse("[nodes.n0]\nhost = \"a\"\nport = 1\n[nodes.n0]\nhost = \"b\"\nport = 2\n"),
          "duplicate TOML subtable rejected");

    constexpr std::string_view yaml_short_collision_src =
        "k0: 10\nk1: 11\nk2: 12\nk3: 13\nk4: 14\n"
        "a: 1\n"
        "\"a\\0\\0\\0\\0\\x07\": 2\n"
        "\"a\\0\": 3\n"
        "abcdefgh: 4\n"
        "abcdefghi: 5\n";
    auto y_col_doc = yaml::parse(yaml_short_collision_src);
    check(y_col_doc &&
          y_col_doc->root()["a"].as<int>() == 1 &&
          y_col_doc->root()[std::string_view("a\0\0\0\0\x07", 6)].as<int>() == 2 &&
          y_col_doc->root()[std::string_view("a\0", 2)].as<int>() == 3 &&
          y_col_doc->root()["abcdefgh"].as<int>() == 4 &&
          y_col_doc->root()["abcdefghi"].as<int>() == 5,
          "promoted YAML ScopeKeyGuard preserves colliding short keys");
    check(!yaml::parse("k0: 1\nk1: 2\nk2: 3\nk3: 4\nk4: 5\na: 6\na: 7\n"),
          "promoted YAML ScopeKeyGuard rejects duplicate short key");
    check(!yaml::parse("k0: 1\nk1: 2\nk2: 3\nk3: 4\nk4: 5\nabcdefghi: 6\nabcdefghi: 7\n"),
          "promoted YAML ScopeKeyGuard rejects duplicate long key");

    constexpr std::string_view yaml_long_collision_src =
        "k0: 1\nk1: 2\nk2: 3\nk3: 4\nk4: 5\n"
        "prefix00_middleA_suffix99: 21\n"
        "prefix00_middleB_suffix99: 22\n"
        "\"prefix00_mid\\x43le_suffix99\": 23\n";
    auto y_lcol_doc = yaml::parse(yaml_long_collision_src);
    check(y_lcol_doc &&
          y_lcol_doc->root()["prefix00_middleA_suffix99"].as<int>() == 21 &&
          y_lcol_doc->root()["prefix00_middleB_suffix99"].as<int>() == 22 &&
          y_lcol_doc->root()["prefix00_midCle_suffix99"].as<int>() == 23,
          "promoted YAML ScopeKeyGuard preserves long keys with identical prefix and suffix");
    check(!yaml::parse("k0: 1\nk1: 2\nk2: 3\nk3: 4\nk4: 5\n"
                       "prefix00_middleA_suffix99: 21\nprefix00_middleB_suffix99: 22\nprefix00_middleA_suffix99: 23\n"),
          "promoted YAML ScopeKeyGuard rejects repeated long key after prefix/suffix sibling");

    constexpr std::string_view json_num_subarrays_src =
        "[[1], [2.5, -3.75], [4, 5, 6], [-7.125, 8.0, 9, -10]]";
    check(json::validate(json_num_subarrays_src).has_value(), "arbitrary-arity numeric subarrays validate");
    auto j_sub_doc = json::parse(json_num_subarrays_src);
    check(j_sub_doc &&
          j_sub_doc->root()[0].size() == 1u && j_sub_doc->root()[0][0].as<int>() == 1 &&
          j_sub_doc->root()[1].size() == 2u && j_sub_doc->root()[1][1].as<double>() == -3.75 &&
          j_sub_doc->root()[2].size() == 3u && j_sub_doc->root()[2][2].as<int>() == 6 &&
          j_sub_doc->root()[3].size() == 4u && j_sub_doc->root()[3][3].as<int>() == -10,
          "arbitrary-arity numeric subarrays DOM");
}

} // namespace

int main() {
    ownership_and_containers();
    json_paths_and_float();
    xml_and_configs();
    optimized_parser_paths();
}
