// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#include <velori/velori.hpp>

#ifdef VELORI_TEST_DENSE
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
        check(bool(velori::json::validate("null")), "nested JSON validation succeeds");
        items.push_back(item);
    }
};

void ownership_and_containers() {
    auto parsed = velori::json::parse(std::string(R"({"value":"old","items":[1,2]})"));
    check(bool(parsed), "owned JSON parses");
    auto node = parsed->root()["value"];
    auto item = (*parsed)["items"].first_child();
    velori::Document moved = std::move(*parsed);
    velori::Document reassigned;
    reassigned = std::move(moved);
    check(node.text() == "old" && node.document() == &reassigned, "move keeps text and owner identity");
    check(item.next_sibling().as<int>() == 2, "siblings survive move");
    auto xml_doc = velori::xml::parse(std::string("<r><x>stable</x></r>")).value();
    auto descendants = xml_doc.root().descendants("x");
    velori::Document xml_moved(std::move(xml_doc));
    check((*descendants.begin()).text() == "stable", "ranges survive move");
    auto missing_range = velori::Node{}.descendants();
    check(missing_range.begin() == missing_range.end(), "null descendants are empty");

    constexpr std::string_view escaped = R"({"value":"a\nb"})";
    auto live = velori::json::parse(escaped).value();
    check(velori::from_doc<Views>(live).value().value == "a\nb", "retained document owns decoded view");
    auto ephemeral = velori::from_doc<Views>(velori::json::parse(escaped).value());
    check(!ephemeral && ephemeral.error().code == velori::ErrorCode::UnbufferedEscapeInView, "temporary escaped view");
    check(velori::from_doc<Owning>(velori::json::parse(escaped).value()).value().value == "a\nb", "temporary owning value");
    auto rvalue = velori::from_json<Views>(std::string(R"({"value":"plain"})"));
    check(!rvalue && rvalue.error().code == velori::ErrorCode::UnbufferedEscapeInView, "rvalue source owns its text");
    auto xml = velori::from_xml<Views>("<r><value>a&amp;b</value></r>");
    check(!xml && xml.error().code == velori::ErrorCode::UnbufferedEscapeInView, "XML convenience view rejects arena");
    auto yaml = velori::from_yaml<Views>("value: |\n  block\n");
    check(!yaml && yaml.error().code == velori::ErrorCode::UnbufferedEscapeInView, "YAML block view rejects arena");

    using ViewMap = std::map<std::string_view, int>;
    constexpr std::string_view wire = R"({"foo":2,"":3})";
    auto map = velori::from_json<ViewMap>(wire).value();
    auto retained = velori::json::parse(wire).value();
    const auto other = velori::from_doc<ViewMap>(retained).value();
    check(map == other && map.find("foo")->first.data() == wire.data() + 2, "JSON map uses borrowed keys including empty keys");
    auto bad_map = velori::from_json<ViewMap>(R"({"f\u006fo":2})");
    check(!bad_map && bad_map.error().code == velori::ErrorCode::UnbufferedEscapeInView, "escaped map keys need retained storage");
    check(velori::from_json<std::deque<int>>("[2,3]").value() == std::deque<int>{2,3}, "deque serde");
    check(velori::to_json(std::list<int>{3,4}) == "[3,4]", "list serde");
    check(velori::from_json<std::vector<bool>>("[true,false]").value() == std::vector<bool>{true,false}, "proxy elements");
#ifdef VELORI_TEST_DENSE
    using DenseViews = ankerl::unordered_dense::map<std::string_view, int>;
    using DenseStrings = ankerl::unordered_dense::map<std::string, int>;
    static_assert(velori::reflect::StringMapLike<DenseViews>);
    static_assert(velori::reflect::StringMapLike<DenseStrings>);
    auto dense = velori::from_json<DenseViews>(wire).value();
    check(dense.find("foo")->first.data() == wire.data() + 2, "ankerl zero-copy key");
    check(velori::from_doc<DenseViews>(retained).value().at("") == 3, "ankerl DOM view map");
    check(velori::from_json<DenseStrings>(R"({"f\u006fo":2})").value().at("foo") == 2, "ankerl owning key");
    check(velori::json::validate(velori::to_json(dense)).has_value(), "ankerl writer");
#endif
}

void json_paths_and_float() {
    using NumberKeys = velori::reflect::CompileTimeKeyMap<Number>;
    static_assert(NumberKeys::kTable.perfect && NumberKeys::kTable.slots[0].field_plus_1 == 0);
    auto short_empty_key = velori::from_json<Number>(R"({"":0})");
    auto padded_empty_key = velori::from_json<Number>(R"({"":0,"value":17})");
    check(short_empty_key && short_empty_key->value == 0, "short empty JSON key is an unknown field");
    check(padded_empty_key && padded_empty_key->value == 17, "padded empty JSON key is an unknown field");

    ReentrantSequence nested;
    check(velori::json::read_direct_into("[12,34]", nested) && nested.items == std::vector<int>{12, 34},
          "reentrant typed read keeps the outer JSON index");
    const auto split_scalar = "[" + std::string(62, ' ') + "true]";
    check(velori::json::parse(split_scalar) && velori::json::validate(split_scalar) &&
        velori::from_json<std::vector<bool>>(std::string_view(split_scalar)).value() == std::vector<bool>{true},
        "unquoted scalar can cross the 64-byte boundary");
    for (size_t boundary : {63u, 64u, 65u}) {
        std::string pad = "{\"ignored\":";
        pad.resize(boundary, ' ');
        const auto valid = pad + R"([true,null,{"":"\u0020"}],"value":3})";
        check(velori::json::parse(valid) && velori::json::validate(valid) &&
            velori::from_json<Number>(valid).value().value == 3, "shared JSON reader accepts tokens across SIMD blocks");
        const auto invalid = pad + R"([true null],"value":3})";
        check(!velori::json::parse(invalid) && !velori::json::validate(invalid) &&
            !velori::from_json<Number>(invalid), "shared JSON reader rejects unseparated tokens across SIMD blocks");
    }
    for (auto wire : {R"({"ignored":[{]})", R"({"ignored":[1,]})", R"({"ignored":[bad]})",
                      R"({"ignored":{"x" 1}})", R"({"ignored":{"x":"\x"}})", "{\"ignored\":[0\v]}"}) {
        check(!velori::from_json<Number>(wire), "validate skipped JSON fields");
    }
    constexpr std::string_view empty_nested = R"({"ignored":[[]]})";
    check(!velori::from_json<Number>(empty_nested, {.max_depth = 2}), "skip checks empty container depth");
    check(!velori::json::parse("[[]]", {.max_depth = 1}), "DOM checks empty container depth");
    for (auto wire : {R"({"value":"1"})", R"({"value":1.0})", R"({"value":null})", R"({"value":[]})"}) {
        auto doc = velori::json::parse(wire).value();
        check(!velori::from_doc<Number>(doc) && !velori::from_json<Number>(wire), "consistent JSON numeric contract");
    }

    for (size_t size : {5u, 47u, 3000u, 40000u}) {
        std::string target(size, '\\');
        const std::string input = target;
        Views value{std::string_view(target).substr(1)};
        velori::to_json_into(value, target);
        auto result = velori::from_json<Owning>(target);
        check(result && result->value == input.substr(1), "in-place JSON output uses stable source bytes");
    }

    std::mt19937_64 rng(20261203);
    std::string output;
    auto verify = [&]<typename T, typename U>(T value, U bits) {
        if (!std::isfinite(value)) return;
        velori::to_json_into(value, output);
        const auto direct = velori::from_json<T>(output);
        auto doc = velori::json::parse(output);
        const auto dom = velori::from_doc<T>(*doc);
        check(direct && dom && std::bit_cast<U>(*direct) == bits && std::bit_cast<U>(*dom) == bits,
              "shortest output preserves IEEE representation");
    };
    check(velori::to_json(1.0) == "1" && velori::to_json(-0.0) == "-0", "shortest JSON float syntax");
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
    constexpr velori::xml::ParseOptions strict{};
    for (std::string_view invalid : {"<r>]]></r>", "<r>\x01</r>"}) {
        velori::xml::PullParser pull(invalid, strict);
        while (pull.next()) {}
        velori::xml::StreamReader stream(strict);
        auto ignore = [](auto) {};
        const auto fed = stream.feed(invalid, ignore);
        check(!velori::xml::parse(invalid, strict) && pull.has_error() && (!fed || !stream.finish(ignore)),
              "strict XML character checks agree across parsers");
    }
    {
        velori::xml::StreamReader stream(strict);
        std::string text;
        auto collect = [&](const auto& event) {
            if (event.kind == velori::xml::EventKind::Text) text.append(event.text);
        };
        check(stream.feed("\xEF\xBB\xBF<?xml version='1.0'?><r>", collect) &&
              stream.feed("\xEF\xBB\xBFx</r>", collect) && stream.finish(collect) && text == "\xEF\xBB\xBFx",
              "XML stream strips the initial BOM and preserves U+FEFF in a later fragment");
        velori::xml::StreamReader misplaced(strict);
        check(misplaced.feed("<r>", collect) && !misplaced.feed("<?xml version='1.0'?>", collect),
              "XML stream rejects a declaration at the start of a later fragment");

        constexpr std::string_view mismatched = "<r><s></r>";
        for (size_t width = 1; width <= mismatched.size(); ++width) {
            velori::xml::StreamReader reader(strict);
            velori::Result<void> result;
            for (size_t offset = 0; offset < mismatched.size() && result; offset += width)
                result = reader.feed(mismatched.substr(offset, width), collect);
            check(!result && result.error().offset == 6, "XML tag error offset is independent of chunk size");
        }
    }
    for (size_t i = 0; i < 128; ++i) {
        const auto padding = std::string(i, 'x');
        const auto xml = "<r>" + padding + "\"<leaf a='1>0'/>\"</r>";
        auto doc = velori::xml::parse(xml);
        check(doc && doc->root()["leaf"].attr("a").value() == "1>0", "XML quote before a tag");
        const auto bad = "<r>" + padding + "<a b='\"\xC0\xAF'/></r>";
        check(!velori::xml::parse(bad), "XML validates UTF-8 across windows");
    }
    for (auto invalid : {"<x a='1' a='2'/>", "<x a='&amp;' a='3'/>", "<x no?='1'/>",
                         "<x><!--x--y--></x>", "<x>foo]]>bar</x>", "<x a='&#x110000;'/>"})
        check(!velori::xml::parse(invalid), "XML rejects malformed input");
    auto xml = velori::xml::parse("<r foo='a\t\r\nb&#10;c'><x foo='2'/><![CDATA[a\rb]]></r>").value();
    check(xml.root().attr("foo").value() == "a  b\nc" && xml.root().text() == "a\nb", "XML normalizes literal line endings");
    auto attrs = velori::xml::xpath(xml, "//@foo").value();
    check(attrs.size() == 2 && attrs[1].value() == "2", "descendant attributes");

    auto dtd = velori::xml::parse(
        R"(<!DOCTYPE r [<!ENTITY % decl "<!ENTITY word 'hello'>"> %decl; <!ATTLIST r tokens NMTOKENS #IMPLIED>]><r tokens="  a   b ">&word;</r>)");
    check(dtd && dtd->root().text() == "hello" && dtd->root().attr("tokens").value() == "a b", "DTD parameter entity and attribute type");
    check(!velori::xml::parse(R"(<!DOCTYPE r [<!ENTITY loop "&loop;">]><r>&loop;</r>)"), "reject recursive entity");

    auto toml = velori::toml::parse(R"([root.leaf]
time=2024-02-29T12:34:56Z
[root]
"name.with.dot" = ["hello", { a.b = 1 }, 0x10]
)").value();
    check(toml["root"]["leaf"]["time"].kind() == velori::NodeKind::OffsetDateTime, "TOML temporal kind");
    check(toml["root"]["name.with.dot"][1]["a"]["b"].as<int>() == 1, "TOML table and array state");
    auto escaped_prefix = velori::toml::parse(R"(["a\t".one]
["a\t".two]
"x\t" = "y\t"
)");
    check(escaped_prefix && (*escaped_prefix)["a\t"]["two"]["x\t"].byte_offset() == 4,
          "repeated escaped TOML headers preserve the arena offset of later escaped fields");
    auto ydoc = velori::yaml::parse("%YAML 1.2\n---\nbase: &b {x: 1, y: 2}\nobj: {<<: *b, x: 4}\nfold: >-\n  a\n  b\n").value();
    check(ydoc["obj"]["x"].as<int>() == 4 && ydoc["obj"]["y"].as<int>() == 2, "YAML merge precedence");
    check(ydoc["fold"].text() == "a b", "YAML folded block");
    check(!velori::yaml::parse("x: &x [*x]\n"), "YAML alias cycle is rejected");
    check(!velori::yaml::parse("good: yes\nx: \"unclosed\n"), "YAML SIMD engine checks complete input");

    const std::map<std::string, std::string> conf{{"a:b", "a\\b\t\n\x01\x7f"}};
    for (auto format : {velori::Format::Toml, velori::Format::Yaml, velori::Format::Ini, velori::Format::Env}) {
        const auto text = format == velori::Format::Toml ? velori::to_toml(conf)
            : format == velori::Format::Yaml ? velori::to_yaml(conf)
            : format == velori::Format::Ini ? velori::to_ini(conf) : velori::to_env(conf);
        const auto doc = velori::parse(text, format);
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
    using namespace velori;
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
        "  host: api.velori.dev\n"
        "  port: 8443\n"
        "  tls: true\n"
        "admin:\n"
        "  host: 127.0.0.1\n"
        "  port: 9090\n"
        "  tls: false\n";
    auto direct_yaml = from_yaml<DirectNestedYamlCfg>(nested_yaml);
    check(direct_yaml && direct_yaml->upstream.host == "api.velori.dev" &&
          direct_yaml->upstream.port == 8443 && direct_yaml->upstream.tls &&
          direct_yaml->admin.host == "127.0.0.1" && direct_yaml->admin.port == 9090 && !direct_yaml->admin.tls,
          "direct multi-level YAML serde with comments");

    constexpr std::string_view direct_toml_src = "host = \"edge.velori.dev\"\nport = 443\ntls = true\n";
    auto direct_toml = from_toml<DirectEndpointCfg>(direct_toml_src);
    check(direct_toml && direct_toml->host == "edge.velori.dev" && direct_toml->port == 443 && direct_toml->tls,
          "direct TOML zero-copy serde");
    auto bad_toml_view = from_toml<Views>("value = \"a\\nb\"\n");
    check(!bad_toml_view && bad_toml_view.error().code == ErrorCode::UnbufferedEscapeInView,
          "direct TOML rejects escaped view");

    constexpr std::string_view direct_ini_src = "host = ini.velori.dev\nport = 8080\ntls = true\n";
    auto direct_ini = from_ini<DirectEndpointCfg>(direct_ini_src);
    check(direct_ini && direct_ini->host == "ini.velori.dev" && direct_ini->port == 8080 && direct_ini->tls,
          "direct INI zero-copy serde");

    constexpr std::string_view direct_env_src = "host=env.velori.dev\nport=7070\ntls=true\n";
    auto direct_env = from_env<DirectEndpointCfg>(direct_env_src);
    check(direct_env && direct_env->host == "env.velori.dev" && direct_env->port == 7070 && direct_env->tls,
          "direct ENV zero-copy serde");

    constexpr std::string_view direct_xml_src =
        "<?xml version=\"1.0\"?><cfg host=\"xml.velori.dev\"><port>6060</port><tls>true</tls></cfg>";
    auto direct_xml = from_xml<DirectEndpointCfg>(direct_xml_src);
    check(direct_xml && direct_xml->host == "xml.velori.dev" && direct_xml->port == 6060 && direct_xml->tls,
          "direct XML zero-copy attribute and child serde");

    check(!toml::parse("a = 1\nb = 2\nc = 3\nd = 4\ne = 5\na = 6\n"),
          "indexed TOML table retains keys inserted through its sibling list");
    auto toml_doc = toml::parse(R"(a = "raw\ntext"
b = 123
)");
    check(toml_doc && toml_doc->root()["a"].text() == "raw\ntext" &&
          toml_doc->root()["b"].as<int>() == 123, "TOML escape fallback preserves the prefix");
}

} // namespace

int main() {
    ownership_and_containers();
    json_paths_and_float();
    xml_and_configs();
    optimized_parser_paths();
}
