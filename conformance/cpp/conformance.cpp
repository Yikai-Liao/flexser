// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {

void emit_formal_contract(std::ostream& os) {
    using JsonDialectT = flexser::json::JsonDialect;
    os << "{\n"
       << "  \"constants\": {\n"
       << "    \"SAFE_SHAPE_READ_MARGIN\": " << flexser::core::SAFE_SHAPE_READ_MARGIN << ",\n"
       << "    \"MAX_FRAMED_KEY_BYTES\": " << flexser::core::MAX_FRAMED_KEY_BYTES << ",\n"
       << "    \"TEXT_CURSOR_SAFE_ZONE_MARGIN\": " << flexser::dsl::TextCursor::SAFE_ZONE_MARGIN << ",\n"
       << "    \"BRACE_SAFE_FIELD_MARGIN\": " << JsonDialectT::kSafeFieldMargin << ",\n"
       << "    \"BRACE_DOM_SAFE_MARGIN\": " << flexser::core::brace_detail::BRACE_DOM_SAFE_MARGIN << ",\n"
       << "    \"TAPE_NODE_BYTES\": " << sizeof(flexser::TapeNode) << ",\n"
       << "    \"TAPE_MAX_FAST_KEY\": " << flexser::TapeNode::kMaxFastKey << ",\n"
       << "    \"TAPE_MAX_FAST_VAL\": " << flexser::TapeNode::kMaxFastVal << ",\n"
       << "    \"TAPE_KEY_SENTINEL\": " << flexser::TapeNode::kKeySentinel << ",\n"
       << "    \"TAPE_VAL_SENTINEL\": " << flexser::TapeNode::kValSentinel << ",\n"
       << "    \"SHAPE_MAX_WIRE_PREFIX\": 32,\n"
       << "    \"SWAR_QUOTED_SCAN_BYTES\": 64,\n"
       << "    \"BRACE_UNESCAPE_FAST_BUF_BYTES\": 2048\n"
       << "  },\n";

    static constexpr uint64_t kSampleWords[] = {
        0x0000000000000000ULL,
        0x3031323334353637ULL,
        0x3938373635343332ULL,
        0x2C31323334353637ULL,
        0x3031323A34353637ULL,
        0x2261626364656667ULL,
        0x5C61626364656667ULL,
        0x0A61626364656667ULL,
        0x2761626364656667ULL,
        0x8090A0B0C280E282ULL,
        0xFFFFFFFFFFFFFFFFULL,
        0x0102040810204080ULL,
        0x202D20200A78797AULL
    };

    os << "  \"swar_samples\": [\n";
    for (size_t i = 0; i < std::size(kSampleWords); ++i) {
        const uint64_t w = kSampleWords[i];
        alignas(8) char buf[8];
        std::memcpy(buf, &w, 8u);
        uint64_t carry0 = 0ULL;
        uint64_t carry1 = ~uint64_t{0};
        const uint64_t px0 = flexser::simd::prefix_xor_64_swar(w, carry0);
        const uint64_t px1 = flexser::simd::prefix_xor_64_swar(w, carry1);
        os << "    {\"w\": \"" << w << "\""
           << ", \"digit_run8\": " << flexser::num::detail::swar_digit_run8(buf)
           << ", \"dq_mask\": \"" << flexser::simd::quote_bs_ctrl_mask_u64<uint8_t('"')>(w) << "\""
           << ", \"sq_mask\": \"" << flexser::simd::quote_bs_ctrl_mask_u64<uint8_t('\'')>(w) << "\""
           << ", \"pxor0\": \"" << px0 << "\", \"carry0\": \"" << carry0 << "\""
           << ", \"pxor1\": \"" << px1 << "\", \"carry1\": \"" << carry1 << "\""
           << "}" << (i + 1u < std::size(kSampleWords) ? "," : "") << "\n";
    }
    os << "  ],\n";

    static constexpr struct { size_t len; uint32_t max_depth; } kTapeBounds[] = {
        {0u, 512u}, {7u, 1000000u}, {256u, 512u}, {512u, 512u}, {1024u, 64u}
    };
    os << "  \"brace_tape_bounds\": [\n";
    for (size_t i = 0; i < std::size(kTapeBounds); ++i) {
        const auto [len, md] = kTapeBounds[i];
        os << "    {\"len\": " << len << ", \"max_depth\": " << md
           << ", \"reserved\": " << flexser::core::brace_detail::max_brace_tape_nodes(len, md) << "}"
           << (i + 1u < std::size(kTapeBounds) ? "," : "") << "\n";
    }
    os << "  ]\n}\n";
}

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
    const std::string_view mode(argv[1]);
    if (mode == "formal-contract" || mode == "--formal-contract") {
        emit_formal_contract(std::cout);
        return 0;
    }
    std::string input;
    if (argc == 3) {
        std::ifstream file(argv[2], std::ios::binary);
        if (!file) return 2;
        input.assign(std::istreambuf_iterator<char>(file), {});
    } else {
        input.assign(std::istreambuf_iterator<char>(std::cin), {});
    }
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
