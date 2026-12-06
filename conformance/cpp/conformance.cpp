// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <fstream>
#include <iostream>
#include <iterator>

namespace {

void typed_toml(flexser::detail::ByteSink& sink, flexser::Node node) {
    using flexser::NodeKind;
    if (node.is_array() || node.is_object()) {
        const bool map = node.is_object();
        sink.put_char(map ? '{' : '[');
        bool first = true;
        for (auto child : node.all_children()) {
            if (!first) sink.put_char(',');
            first = false;
            if (map) {
                sink.put_double_quoted(child.name());
                sink.put_char(':');
            }
            typed_toml(sink, child);
        }
        sink.put_char(map ? '}' : ']');
        return;
    }
    std::string_view type;
    std::string value(node.text());
    switch (node.kind()) {
        case NodeKind::Bool: type = "bool"; break;
        case NodeKind::Int: type = "integer"; value = std::to_string(node.as<int64_t>()); break;
        case NodeKind::Float:
            type = "float";
            std::erase(value, '_');
            break;
        case NodeKind::String: type = "string"; break;
        case NodeKind::Date: type = "date-local"; break;
        case NodeKind::Time: type = "time-local"; break;
        case NodeKind::LocalDateTime: type = "datetime-local"; break;
        case NodeKind::OffsetDateTime: type = "datetime"; break;
        default: type = "unknown"; break;
    }
    sink.put_sv("{\"type\":");
    sink.put_double_quoted(type);
    sink.put_sv(",\"value\":");
    sink.put_double_quoted(value);
    sink.put_char('}');
}

void report(const flexser::Error& error) {
    std::cerr << flexser::error_code_name(error.code) << " @" << error.offset << ' ' << error.message() << '\n';
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) return 2;
    std::string input;
    if (argc == 3) {
        std::ifstream file(argv[2], std::ios::binary);
        if (!file) return 2;
        input.assign(std::istreambuf_iterator<char>(file), {});
    } else {
        input.assign(std::istreambuf_iterator<char>(std::cin), {});
    }
    const std::string_view mode(argv[1]);
    if (mode == "json-direct") {
        auto result = flexser::json::validate(input);
        if (!result) report(result.error());
        return result ? 0 : 1;
    }
    flexser::Format format = flexser::Format::Auto;
    if (mode == "toml") format = flexser::Format::Toml;
    else if (mode == "json") format = flexser::Format::Json;
    else if (mode == "xml") format = flexser::Format::Xml;
    else if (mode == "yaml") format = flexser::Format::Yaml;
    else return 2;
    auto document = flexser::parse(input, format);
    if (!document) {
        report(document.error());
        return 1;
    }
    if (mode == "toml") {
        flexser::detail::ByteSink sink;
        typed_toml(sink, document->root());
        std::cout << sink.view() << '\n';
    } else if (mode == "yaml") {
        std::cout << flexser::json::write_string(*document) << '\n';
    }
}
