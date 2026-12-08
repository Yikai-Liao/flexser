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
    namespace bd = flexser::core::brace_detail;
    namespace nd = flexser::num::detail;
    os << "{\n"
       << "  \"constants\": {\n"
       << "    \"SAFE_SHAPE_READ_MARGIN\": " << flexser::core::SAFE_SHAPE_READ_MARGIN << ",\n"
       << "    \"SHAPE_MAX_WIRE_PREFIX\": " << flexser::core::SHAPE_MAX_WIRE_PREFIX << ",\n"
       << "    \"SHAPE_SWAR_SCAN_BYTES\": " << flexser::core::SHAPE_SWAR_SCAN_BYTES << ",\n"
       << "    \"MAX_FRAMED_KEY_BYTES\": " << flexser::core::MAX_FRAMED_KEY_BYTES << ",\n"
       << "    \"TEXT_CURSOR_SAFE_ZONE_MARGIN\": " << flexser::dsl::TextCursor::SAFE_ZONE_MARGIN << ",\n"
       << "    \"BRACE_SAFE_FIELD_MARGIN\": " << JsonDialectT::kSafeFieldMargin << ",\n"
       << "    \"BRACE_DOM_SAFE_MARGIN\": " << bd::BRACE_DOM_SAFE_MARGIN << ",\n"
       << "    \"BRACE_SWAR_QUOTED_SCAN_BYTES\": " << bd::BRACE_SWAR_QUOTED_SCAN_BYTES << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_BUF_BYTES\": " << bd::BRACE_UNESCAPE_FAST_BUF_BYTES << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_PREFIX_LIMIT\": " << bd::BRACE_UNESCAPE_FAST_PREFIX_LIMIT << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_ESC_LIMIT\": " << bd::BRACE_UNESCAPE_FAST_ESC_LIMIT << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_W16_MAX\": " << bd::BRACE_UNESCAPE_FAST_W16_MAX << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_W8_MAX\": " << bd::BRACE_UNESCAPE_FAST_W8_MAX << ",\n"
       << "    \"BRACE_UNESCAPE_FAST_W1_LIMIT\": " << bd::BRACE_UNESCAPE_FAST_W1_LIMIT << ",\n"
       << "    \"SWAR_DIGIT_ZERO_U64\": \"" << nd::SWAR_DIGIT_ZERO_U64 << "\",\n"
       << "    \"SWAR_DIGIT_GT9_U64\": \"" << nd::SWAR_DIGIT_GT9_U64 << "\",\n"
       << "    \"SWAR_MSB_MASK_U64\": \"" << nd::SWAR_MSB_MASK_U64 << "\",\n"
       << "    \"TAPE_NODE_BYTES\": " << sizeof(flexser::TapeNode) << ",\n"
       << "    \"TAPE_MAX_FAST_KEY\": " << flexser::TapeNode::kMaxFastKey << ",\n"
       << "    \"TAPE_MAX_FAST_VAL\": " << flexser::TapeNode::kMaxFastVal << ",\n"
       << "    \"TAPE_KEY_SENTINEL\": " << flexser::TapeNode::kKeySentinel << ",\n"
       << "    \"TAPE_VAL_SENTINEL\": " << flexser::TapeNode::kValSentinel << ",\n"
       << "    \"MAX_SMF_VLQ_BYTES\": " << flexser::core::binary::MAX_SMF_VLQ_BYTES << ",\n"
       << "    \"MAX_SMF_VLQ_VALUE\": " << flexser::core::binary::MAX_SMF_VLQ_VALUE << ",\n"
       << "    \"DEFLATE_PRIMARY_BITS\": " << flexser::core::binary::DEFLATE_PRIMARY_BITS << ",\n"
       << "    \"DEFLATE_MAX_BITS\": " << flexser::core::binary::DEFLATE_MAX_BITS << ",\n"
       << "    \"DEFLATE_MAX_SYMS\": " << flexser::core::binary::DEFLATE_MAX_SYMS << ",\n"
       << "    \"DEFLATE_MAX_HUFF_TABLE\": " << flexser::core::binary::DEFLATE_MAX_HUFF_TABLE << "\n"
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
           << ", \"non_digit_mask\": \"" << nd::swar_non_digit_mask_u64(w) << "\""
           << ", \"digit_run8\": " << nd::swar_digit_run8(buf)
           << ", \"dq_mask\": \"" << flexser::simd::quote_bs_ctrl_mask_u64<uint8_t('"')>(w) << "\""
           << ", \"sq_mask\": \"" << flexser::simd::quote_bs_ctrl_mask_u64<uint8_t('\'')>(w) << "\""
           << ", \"pxor0\": \"" << px0 << "\", \"carry0\": \"" << carry0 << "\""
           << ", \"pxor1\": \"" << px1 << "\", \"carry1\": \"" << carry1 << "\""
           << "}" << (i + 1u < std::size(kSampleWords) ? "," : "") << "\n";
    }
    os << "  ],\n";

    os << "  \"scan_swar_int_probes\": [\n";
    for (uint32_t b = 0; b < 256u; ++b) {
        alignas(8) char pbuf1[80];
        alignas(8) char pbuf2[80];
        std::memset(pbuf1, ' ', sizeof(pbuf1));
        std::memset(pbuf2, ' ', sizeof(pbuf2));
        pbuf1[0] = '1';
        pbuf1[1] = static_cast<char>(b);
        pbuf1[2] = '2';
        pbuf1[3] = ',';
        std::memcpy(pbuf2, "12345678", 8u);
        pbuf2[8] = static_cast<char>(b);
        pbuf2[9] = '2';
        pbuf2[10] = ',';

        const char* p1 = pbuf1;
        int64_t v1 = 0;
        const bool ok1 = nd::scan_swar_int<flexser::dsl::kDefaultStopLut, int64_t>(p1, v1);
        const size_t adv1 = ok1 ? static_cast<size_t>(p1 - pbuf1) : 0u;

        const char* p2 = pbuf2;
        int64_t v2 = 0;
        const bool ok2 = nd::scan_swar_int<flexser::dsl::kDefaultStopLut, int64_t>(p2, v2);
        const size_t adv2 = ok2 ? static_cast<size_t>(p2 - pbuf2) : 0u;

        os << "    {\"b\": " << b
           << ", \"ok1\": " << (ok1 ? "true" : "false") << ", \"adv1\": " << adv1 << ", \"val1\": " << v1
           << ", \"ok2\": " << (ok2 ? "true" : "false") << ", \"adv2\": " << adv2 << ", \"val2\": " << v2
           << "}" << (b + 1u < 256u ? "," : "") << "\n";
    }
    os << "  ],\n";

    constexpr size_t kInitialArenaCap = 16384u;
    const size_t fast_buf = bd::BRACE_UNESCAPE_FAST_BUF_BYTES;
    auto measure_fast_unescape_arena_cap = [&](size_t prefill_bytes) -> size_t {
        std::string js = "[";
        size_t rem = prefill_bytes;
        while (rem > 0u) {
            const size_t chunk = (rem > 1000u) ? 1000u : rem;
            js.append("\"\\n");
            js.append(chunk - 1u, 'a');
            js.append("\",");
            rem -= chunk;
        }
        js.append("\"\\nb\"]");
        js.append(bd::BRACE_DOM_SAFE_MARGIN + 8u, ' ');
        flexser::Document doc;
        if (!bd::parse_strict_brace_dom(doc, js, {}, flexser::Format::Json)) return 0u;
        std::string plain = "[\"" + std::string(js.size() - 4u, 'p') + "\"]";
        flexser::Document plain_doc;
        if (!bd::parse_strict_brace_dom(plain_doc, plain, {}, flexser::Format::Json)) return 0u;
        return doc.memory_bytes_reserved() - plain_doc.memory_bytes_reserved();
    };
    const size_t arena_cap_exact =
        (fast_buf > 0u && fast_buf < kInitialArenaCap) ? measure_fast_unescape_arena_cap(kInitialArenaCap - fast_buf) : 0u;
    const size_t arena_cap_plus1 =
        (fast_buf > 0u && fast_buf < kInitialArenaCap) ? measure_fast_unescape_arena_cap(kInitialArenaCap - fast_buf + 1u) : 0u;

    os << "  \"unescape_fast_probe\": {\n"
       << "    \"initial_arena_cap\": " << kInitialArenaCap << ",\n"
       << "    \"arena_cap_at_exact_threshold\": " << arena_cap_exact << ",\n"
       << "    \"arena_cap_past_threshold\": " << arena_cap_plus1 << "\n"
       << "  },\n";

    static constexpr struct { size_t len; uint32_t max_depth; } kTapeBounds[] = {
        {0u, 512u}, {7u, 1000000u}, {256u, 512u}, {512u, 512u}, {1024u, 64u}
    };
    os << "  \"brace_tape_bounds\": [\n";
    for (size_t i = 0; i < std::size(kTapeBounds); ++i) {
        const auto [len, md] = kTapeBounds[i];
        os << "    {\"len\": " << len << ", \"max_depth\": " << md
           << ", \"reserved\": " << bd::max_brace_tape_nodes(len, md) << "}"
           << (i + 1u < std::size(kTapeBounds) ? "," : "") << "\n";
    }
    os << "  ],\n";

    os << "  \"markup_tape_bounds\": [\n";
    for (size_t i = 0; i < std::size(kTapeBounds); ++i) {
        const size_t len = kTapeBounds[i].len;
        os << "    {\"len\": " << len
           << ", \"reserved\": " << flexser::core::markup::max_markup_tape_nodes(len) << "}"
           << (i + 1u < std::size(kTapeBounds) ? "," : "") << "\n";
    }
    os << "  ],\n";

    namespace cb = flexser::core::binary;
    static constexpr int32_t kZigSamples[] = {0, -1, 1, -2, 2, -2147483647 - 1, 2147483647};
    os << "  \"rice_zigzag_probes\": [\n";
    for (size_t i = 0; i < std::size(kZigSamples); ++i) {
        const int32_t v = kZigSamples[i];
        const uint32_t u = cb::encode_rice_zigzag(v);
        const int32_t rt = cb::decode_rice_zigzag(u);
        os << "    {\"v\": " << v << ", \"u\": " << u << ", \"rt\": " << rt << "}"
           << (i + 1u < std::size(kZigSamples) ? "," : "") << "\n";
    }
    os << "  ],\n";

    static constexpr struct { int32_t l; int32_t r; } kMsSamples[] = {
        {0, 0}, {2147483647, 2147483647}, {-2147483647 - 1, -2147483647 - 1},
        {2147483647, -2147483647 - 1}, {-123456789, 987654321}
    };
    os << "  \"mid_side_probes\": [\n";
    for (size_t i = 0; i < std::size(kMsSamples); ++i) {
        int64_t m = 0, s = 0;
        int32_t rl = 0, rr = 0;
        cb::encode_mid_side_i64(kMsSamples[i].l, kMsSamples[i].r, m, s);
        cb::decode_mid_side_i64(m, s, rl, rr);
        os << "    {\"l\": " << kMsSamples[i].l << ", \"r\": " << kMsSamples[i].r
           << ", \"m\": " << m << ", \"s\": " << s << ", \"rl\": " << rl << ", \"rr\": " << rr << "}"
           << (i + 1u < std::size(kMsSamples) ? "," : "") << "\n";
    }
    os << "  ],\n";

    static constexpr uint8_t kBitSamples[3][8] = {
        {0xA5u, 0x3Cu, 0xF0u, 0x0Fu, 0x55u, 0xAAu, 0x12u, 0x34u},
        {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu},
        {0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u},
    };
    os << "  \"bit_reader_probes\": [\n";
    bool first_bp = true;
    for (size_t s = 0; s < 3u; ++s) {
        for (uint32_t n1 = 0; n1 <= 32u; ++n1) {
            const uint32_t n2 = 32u - n1;
            cb::VirtualChunkBitReader<true> lsb(kBitSamples[s], 8u);
            cb::VirtualChunkBitReader<false> msb(kBitSamples[s], 8u);
            lsb.refill();
            msb.refill();
            const uint32_t lp0 = lsb.peek_bits(n1);
            lsb.drop_bits(n1);
            const uint32_t lcnt1 = lsb.bits_available_in_buf();
            const uint32_t lp1 = lsb.peek_bits(n2);
            lsb.drop_bits(n2);
            const uint32_t lcnt2 = lsb.bits_available_in_buf();
            const uint32_t lrem = lsb.peek_bits(32u);

            const uint32_t mp0 = msb.peek_bits(n1);
            msb.drop_bits(n1);
            const uint32_t mcnt1 = msb.bits_available_in_buf();
            const uint32_t mp1 = msb.peek_bits(n2);
            msb.drop_bits(n2);
            const uint32_t mcnt2 = msb.bits_available_in_buf();
            const uint32_t mrem = msb.peek_bits(32u);

            if (!first_bp) os << ",\n";
            first_bp = false;
            os << "    {\"s\": " << s << ", \"n1\": " << n1 << ", \"n2\": " << n2
               << ", \"lsb_p0\": " << lp0 << ", \"lsb_cnt1\": " << lcnt1
               << ", \"lsb_p1\": " << lp1 << ", \"lsb_cnt2\": " << lcnt2 << ", \"lsb_rem\": " << lrem
               << ", \"msb_p0\": " << mp0 << ", \"msb_cnt1\": " << mcnt1
               << ", \"msb_p1\": " << mp1 << ", \"msb_cnt2\": " << mcnt2 << ", \"msb_rem\": " << mrem << "}";
        }
    }
    os << "\n  ]\n}\n";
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
