// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#include "../core/simd_hwy_internal.hpp"

#include <velori/core/small_stack.hpp>
#include <velori/core/utf8_dfa.hpp>
#include <velori/formats/json.hpp>

#include <cstdint>
#include <cstring>

namespace velori::json {
namespace detail {

namespace {

struct UntypedFrame {
    uint32_t container_idx = 0u;
    char closer = '\0';
};

struct RawSpan {
    uint32_t off = 0u;
    uint32_t len = 0u;
    bool in_arena = false;
};

template <bool BuildTape>
[[nodiscard]] bool run_json_untyped_fast(
    std::string_view input, size_t bom, uint32_t max_depth, bool validate_utf8,
    TapeBuilder* __restrict tb, Error& err) {
    const char* __restrict p = input.data();
    const char* const base_in = p;
    const char* const end_in = p + input.size();
    const char* const safe_end = input.size() >= 64u ? (end_in - 64u) : base_in;
    uint32_t depth_rem = max_depth;

    TapeNode* __restrict out = nullptr;
    TapeNode* __restrict tape_base = nullptr;
    StringArena* __restrict arena = nullptr;
    PodBuffer<OverflowSpan>* __restrict overflows = nullptr;
    if constexpr (BuildTape) {
        out = tb->reserve_raw_batch((input.size() / 2u) + 8u);
        tape_base = tb->nodes().data();
        arena = &tb->arena();
        overflows = &tb->overflows();
    }

    char esc_stack[1024];
    std::string esc_overflow;

    // Pure GPR SWAR whitespace skipper (`0` NEON->GPR reduction stalls on indentation!)
    auto skip_ws = [&]() __attribute__((always_inline)) {
        if (p < end_in && static_cast<uint8_t>(*p) > 0x20u) [[likely]] return;
        if (p < safe_end) {
            if (!dsl::detail::is_json_ws(*p)) return;
            ++p;
            if (static_cast<uint8_t>(*p) > 0x20u) return;
            while (p < safe_end && velori::detail::load_u64_le(p) == 0x2020202020202020ULL) {
                p += 8u;
            }
            if (p < safe_end && velori::detail::load_u32_le(p) == 0x20202020u) {
                p += 4u;
            }
            while (p < end_in && dsl::detail::is_json_ws(*p)) ++p;
            return;
        }
        while (p < end_in && dsl::detail::is_json_ws(*p)) ++p;
    };

    // Pure GPR SWAR `< MaxInline` scanner + single-pass `scan_or_unescape_json_wide` escape hatch!
    auto scan_string = [&]<size_t MaxInline>(RawSpan& span) __attribute__((always_inline)) -> bool {
        const char* const s_start = p;
        const auto raw_off = static_cast<uint32_t>(s_start - base_in);
        const char* resume = s_start;
        uint64_t hi_acc = 0ULL;

        if (p < safe_end) [[likely]] {
            for (size_t off = 0; off < MaxInline; off += 8u) {
                const uint64_t w = velori::detail::load_u64_le(s_start + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] {
                    hi_acc |= w;
                    continue;
                }
                const size_t rel = static_cast<size_t>(std::countr_zero(m) >> 3);
                const size_t hit = off + rel;
                if (rel > 0u) hi_acc |= (w << ((8u - rel) * 8u));
                const char ch = s_start[hit];
                if (ch == '"') [[likely]] {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        const size_t ok_len = utf8::valid_up_to(std::string_view(s_start, hit));
                        if (ok_len != hit) [[unlikely]] {
                            err = Error{ErrorCode::InvalidUtf8, bom + raw_off + ok_len,
                                        "invalid UTF-8 in JSON string"};
                            return false;
                        }
                    }
                    p = s_start + hit + 1u;
                    if constexpr (BuildTape) {
                        span = RawSpan{hit == 0u ? 0u : raw_off, static_cast<uint32_t>(hit), false};
                    }
                    return true;
                }
                if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, bom + raw_off + hit,
                                "unescaped ASCII control character inside JSON string"};
                    return false;
                }
                resume = s_start + hit;
                goto wide_str;
            }
            resume = s_start + MaxInline;
        }

    wide_str:
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
            s_start, resume, end_in, validate_utf8,
            (hi_acc & 0x8080808080808080ULL) != 0ULL, BuildTape,
            esc_stack, sizeof(esc_stack), esc_overflow,
            out_data, out_len, escaped, after_q, eoff, base_in);
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, bom + eoff, "invalid JSON string"};
            return false;
        }
        p = after_q;
        if constexpr (BuildTape) {
            if (!escaped) [[likely]] {
                span = RawSpan{out_len == 0u ? 0u : raw_off, static_cast<uint32_t>(out_len), false};
            } else {
                const uint32_t aoff = arena->append(std::string_view(out_data, out_len));
                span = RawSpan{aoff, static_cast<uint32_t>(out_len), true};
            }
        }
        return true;
    };

    auto scan_number_span = [&](uint32_t& out_off, uint32_t& out_len, NodeKind& out_kind)
        __attribute__((always_inline)) -> bool {
        const char* const n_start = p;
        const auto raw_off = static_cast<uint32_t>(n_start - base_in);
        if (*p == '-') {
            if (++p >= end_in) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, bom + raw_off, "lone minus in JSON"};
                return false;
            }
        }
        const uint8_t d0 = static_cast<uint8_t>(*p - '0');
        if (d0 > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "expected digit in JSON number"};
            return false;
        }
        ++p;
        if (d0 == 0u) {
            if (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, bom + raw_off, "leading zero in JSON number"};
                return false;
            }
        } else if (p < safe_end) [[likely]] {
            size_t r = num::detail::swar_digit_run8(p);
            p += r;
            if (r == 8u) [[unlikely]] {
                while (p < safe_end) { r = num::detail::swar_digit_run8(p); p += r; if (r < 8u) break; }
                while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
            }
        } else {
            while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }

        NodeKind nkind = NodeKind::Int;
        if (p < end_in && *p == '.') {
            nkind = NodeKind::Float;
            ++p;
            if (p < safe_end) [[likely]] {
                size_t rf = num::detail::swar_digit_run8(p);
                if (rf == 0u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing fraction digits"};
                    return false;
                }
                p += rf;
                if (rf == 8u) [[unlikely]] {
                    while (p < safe_end) { rf = num::detail::swar_digit_run8(p); p += rf; if (rf < 8u) break; }
                    while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
                }
            } else {
                if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing fraction digits"};
                    return false;
                }
                do { ++p; } while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u);
            }
        }
        if (p < end_in && (*p == 'e' || *p == 'E')) [[unlikely]] {
            nkind = NodeKind::Float;
            ++p;
            if (p < end_in && (*p == '+' || *p == '-')) ++p;
            if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) {
                err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing exponent digits"};
                return false;
            }
            ++p;
            while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }
        if (p < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(*p)]) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "invalid trailing character in JSON number"};
            return false;
        }
        out_off = raw_off;
        out_len = static_cast<uint32_t>(p - n_start);
        out_kind = nkind;
        return true;
    };

    auto emit_leaf = [&](NodeKind kind, uint32_t parent, const RawSpan& k,
                         uint32_t voff, uint32_t vlen, bool varena, bool bflag) __attribute__((always_inline)) {
        if constexpr (BuildTape) {
            const auto idx = static_cast<uint32_t>(out - tape_base);
            uint32_t kp = k.len;
            uint32_t vp = vlen;
            if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
                if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
                if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
                overflows->push_back(OverflowSpan{idx, k.len, vlen});
            }
            *out++ = TapeNode::make_fast_leaf(kind, parent, k.off, kp, voff, vp, bflag, k.in_arena, varena);
        }
    };

    velori::detail::SmallStack<UntypedFrame, 64> stack;
    UntypedFrame frame{0u, '\0'};

    for (;;) {
        RawSpan key{};
        if (frame.closer == '}') {
            if (p >= end_in) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
                return false;
            }
            if (*p != '"') {
                skip_ws();
                if (p >= end_in || *p != '"') [[unlikely]] {
                    err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                bom + static_cast<size_t>(p - base_in), "expected quoted key in JSON object"};
                    return false;
                }
            }
            ++p;
            if (!scan_string.template operator()<32u>(key)) return false;
            if (p < end_in && *p == ':') [[likely]] {
                ++p;
            } else {
                skip_ws();
                if (p >= end_in || *p != ':') [[unlikely]] {
                    err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                bom + static_cast<size_t>(p - base_in), "expected ':' after JSON key"};
                    return false;
                }
                ++p;
            }
        } else if (frame.closer == ']') {
            // Fast inner array numeric run (`[-60.123456, 45.654321]` in `Float Geometry`!):
            while (p < end_in) {
                char ac = *p;
                if (static_cast<uint8_t>(ac) <= 0x20u) {
                    skip_ws();
                    if (p >= end_in) break;
                    ac = *p;
                }
                if (ac != '-' && static_cast<uint8_t>(ac - '0') > 9u) break;
                uint32_t noff = 0, nlen = 0;
                NodeKind nkind = NodeKind::Int;
                if (!scan_number_span(noff, nlen, nkind)) return false;
                if constexpr (BuildTape) {
                    const auto idx = static_cast<uint32_t>(out - tape_base);
                    uint32_t vp = nlen;
                    if (vp > TapeNode::kMaxFastVal) [[unlikely]] {
                        vp = TapeNode::kValSentinel;
                        overflows->push_back(OverflowSpan{idx, 0u, nlen});
                    }
                    *out++ = TapeNode::make_fast_leaf(nkind, frame.container_idx, 0u, 0u, noff, vp, false, false, false);
                }
                if (p < end_in && *p == ',') [[likely]] {
                    ++p;
                    continue;
                }
                goto after_value;
            }
        }

        {
            if (p >= end_in) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
                return false;
            }
            char c = *p;
            if (static_cast<uint8_t>(c) <= 0x20u) {
                skip_ws();
                if (p >= end_in) [[unlikely]] {
                    err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
                    return false;
                }
                c = *p;
            }

            switch (c) {
                case '"': {
                    ++p;
                    RawSpan val{};
                    if (!scan_string.template operator()<64u>(val)) return false;
                    emit_leaf(NodeKind::String, frame.container_idx, key, val.off, val.len, val.in_arena, false);
                    break;
                }
                case '{':
                case '[': {
                    if (depth_rem == 0u) [[unlikely]] {
                        err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in),
                                    "JSON nesting exceeds max_depth"};
                        return false;
                    }
                    --depth_rem;
                    ++p;
                    const bool is_obj = (c == '{');
                    const char child_closer = is_obj ? '}' : ']';
                    uint32_t child_idx = 0u;
                    if constexpr (BuildTape) {
                        child_idx = static_cast<uint32_t>(out - tape_base);
                        uint32_t kp = key.len;
                        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
                            kp = TapeNode::kKeySentinel;
                            overflows->push_back(OverflowSpan{child_idx, key.len, 0u});
                        }
                        *out++ = TapeNode::make_container(
                            is_obj ? NodeKind::Object : NodeKind::Array,
                            frame.container_idx, key.off, kp, child_idx + 1u, key.in_arena);
                    }
                    if (p < end_in && *p == child_closer) {
                        ++p;
                        ++depth_rem;
                        break;
                    }
                    skip_ws();
                    if (p < end_in && *p == child_closer) {
                        ++p;
                        ++depth_rem;
                        break;
                    }
                    stack.push_unchecked_within_cap(frame);
                    frame = UntypedFrame{child_idx, child_closer};
                    continue;
                }
                case 't': {
                    const size_t off = static_cast<size_t>(p - base_in);
                    const bool ok = (p < safe_end) ? (velori::detail::load_u32_le(p) == velori::detail::load_u32_le("true"))
                                                   : (static_cast<size_t>(end_in - p) >= 4u && std::memcmp(p, "true", 4u) == 0);
                    if (!ok || (p + 4u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON true literal"};
                        return false;
                    }
                    p += 4u;
                    emit_leaf(NodeKind::Bool, frame.container_idx, key, 0u, 0u, false, true);
                    break;
                }
                case 'f': {
                    const size_t off = static_cast<size_t>(p - base_in);
                    const bool ok = (p < safe_end)
                                        ? (velori::detail::load_u32_le(p) == velori::detail::load_u32_le("fals") && p[4] == 'e')
                                        : (static_cast<size_t>(end_in - p) >= 5u && std::memcmp(p, "false", 5u) == 0);
                    if (!ok || (p + 5u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[5])])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON false literal"};
                        return false;
                    }
                    p += 5u;
                    emit_leaf(NodeKind::Bool, frame.container_idx, key, 0u, 0u, false, false);
                    break;
                }
                case 'n': {
                    const size_t off = static_cast<size_t>(p - base_in);
                    const bool ok = (p < safe_end) ? (velori::detail::load_u32_le(p) == velori::detail::load_u32_le("null"))
                                                   : (static_cast<size_t>(end_in - p) >= 4u && std::memcmp(p, "null", 4u) == 0);
                    if (!ok || (p + 4u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON null literal"};
                        return false;
                    }
                    p += 4u;
                    emit_leaf(NodeKind::Null, frame.container_idx, key, 0u, 0u, false, false);
                    break;
                }
                case '-':
                case '0': case '1': case '2': case '3': case '4':
                case '5': case '6': case '7': case '8': case '9': {
                    uint32_t noff = 0, nlen = 0;
                    NodeKind nkind = NodeKind::Int;
                    if (!scan_number_span(noff, nlen, nkind)) return false;
                    emit_leaf(nkind, frame.container_idx, key, noff, nlen, false, false);
                    break;
                }
                default:
                    err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                                "unexpected character in JSON value"};
                    return false;
            }
        }

    after_value:
        while (frame.closer != '\0') {
            if (p < end_in && *p == ',') [[likely]] {
                ++p;
                break;
            }
            if (p < end_in && *p == frame.closer) [[likely]] {
                ++p;
                ++depth_rem;
                if constexpr (BuildTape) {
                    tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                }
                frame = stack.pop();
                continue;
            }
            skip_ws();
            if (p < end_in && *p == ',') {
                ++p;
                break;
            }
            if (p < end_in && *p == frame.closer) {
                ++p;
                ++depth_rem;
                if constexpr (BuildTape) {
                    tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                }
                frame = stack.pop();
                continue;
            }
            err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        bom + static_cast<size_t>(p - base_in),
                        "expected ',' or closing delimiter in JSON container"};
            return false;
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) [[unlikely]] {
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                            "trailing tokens after JSON root"};
                return false;
            }
            if constexpr (BuildTape) {
                tb->commit_raw_batch(out);
                tb->finish();
            }
            return true;
        }
    }
}

void write_dom_node_general_json(velori::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) { sink.put_raw("null", 4); return; }
    switch (n.kind()) {
        case NodeKind::Bool: sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<int64_t>()) sink.put_i64(*value);
            else if (const auto value = n.try_as<uint64_t>()) sink.put_u64(*value);
            else sink.put_raw("null", 4);
            break;
        case NodeKind::Float:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<double>()) sink.put_f64<num::FloatStyle::Shortest>(*value);
            else sink.put_raw("null", 4);
            break;
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime:
        case NodeKind::String:
        case NodeKind::Text:
        case NodeKind::CData:
            sink.put_double_quoted(n.text());
            break;
        case NodeKind::Array: {
            sink.put_char('[');
            bool first = true;
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (!first) sink.put_char(',');
                first = false;
                write_dom_node_general_json(sink, c);
            }
            sink.put_char(']');
            break;
        }
        case NodeKind::Object:
        case NodeKind::Element: {
            sink.put_char('{');
            bool first = true;
            if (n.has_attrs()) {
                for (Attribute a : n.attributes()) {
                    if (!first) sink.put_char(',');
                    first = false;
                    sink.put_double_quoted(a.name());
                    sink.put_char(':');
                    sink.put_double_quoted(a.value());
                }
            }
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (n.is_element() && c.name().empty()) continue;
                if (!first) sink.put_char(',');
                first = false;
                sink.put_double_quoted(c.name());
                sink.put_char(':');
                write_dom_node_general_json(sink, c);
            }
            sink.put_char('}');
            break;
        }
        default:
            sink.put_raw("null", 4);
            break;
    }
}

VELORI_AINLINE void copy_slice_fast(
    char*& __restrict dst, const char* __restrict src, size_t n, const char* in_safe_end) noexcept {
    if (n <= 16u && src <= in_safe_end) [[likely]] {
        std::memcpy(dst, src, 16u);
        dst += n;
        return;
    }
    if (n <= 32u && src + 16u <= in_safe_end) [[likely]] {
        std::memcpy(dst, src, 16u);
        std::memcpy(dst + 16u, src + 16u, 16u);
        dst += n;
        return;
    }
    std::memcpy(dst, src, n);
    dst += n;
}

} // namespace

bool skip_json_subtree(dsl::TextCursor& cur, Error& err) noexcept {
    velori::detail::SmallStack<char, 64> stack;
    char closer = '\0';
    for (;;) {
        if (closer == '}') {
            cur.skip_json_ws();
            if (!cur.consume_if('"')) {
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected quoted key during JSON skip");
            }
            dialect::ValidateSink vs{};
            if (!dsl::scan_json_quoted(cur, vs, err)) return false;
            cur.skip_json_ws();
            if (!cur.consume_if(':')) {
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ':' during JSON skip");
            }
        }
        cur.skip_json_ws();
        if (cur.eof()) return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF during JSON skip");
        const char c = cur.peek_unchecked();
        if (c == '{' || c == '[') {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const char cc = (c == '{') ? '}' : ']';
            cur.skip_json_ws();
            if (cur.consume_if(cc)) {
                cur.leave_depth();
            } else {
                stack.push_unchecked_within_cap(closer);
                closer = cc;
                continue;
            }
        } else if (c == '"') {
            cur.advance(1u);
            dialect::ValidateSink vs{};
            if (!dsl::scan_json_quoted(cur, vs, err)) return false;
        } else if (c == 't') {
            const size_t off = cur.offset();
            if (!cur.match_advance<4u>("true") ||
                (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON literal"};
                return false;
            }
        } else if (c == 'f') {
            const size_t off = cur.offset();
            if (!cur.match_advance<5u>("false") ||
                (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON literal"};
                return false;
            }
        } else if (c == 'n') {
            const size_t off = cur.offset();
            if (!cur.match_advance<4u>("null") ||
                (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON literal"};
                return false;
            }
        } else if (c == '-' || static_cast<uint8_t>(c - '0') <= 9u) {
            dialect::ValidateSink vs{};
            if (!dsl::scan_json_number(cur, vs, err)) return false;
        } else {
            return cur.fail(err, ErrorCode::InvalidSyntax, "invalid token during JSON skip");
        }

        while (closer != '\0') {
            cur.skip_json_ws();
            if (cur.consume_if(',')) break;
            if (cur.consume_if(closer)) {
                cur.leave_depth();
                closer = stack.pop();
                continue;
            }
            return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            "expected ',' or closing delimiter during JSON skip");
        }
        if (closer == '\0') return true;
    }
}

Result<void> validate_compiled(std::string_view raw_input, ParseOptions opts) noexcept {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(input);
    if (!run_json_untyped_fast<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err)) return err;
    return {};
}

Result<void> parse_dom_compiled(Document& doc, std::string_view raw_input, ParseOptions opts) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(input);
    TapeBuilder tb(doc, Format::Json, input.data(), input.size(), (input.size() / 2u) + 8u);
    if (!run_json_untyped_fast<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb, err)) return err;
    return {};
}

void write_dom_linear_into(velori::detail::ByteSink& sink, const Document& doc) {
    const core::TapeView tv{doc};
    const size_t total = tv.count();
    if (total <= 1u) {
        sink.put_raw("null", 4u);
        return;
    }
    if (tv.format() != Format::Json || tv.has_overflows()) [[unlikely]] {
        write_dom_node_general_json(sink, doc.root());
        return;
    }

    const TapeNode* __restrict const nodes = tv.raw_nodes();
    const char* __restrict const in_base = tv.input_base();
    const char* __restrict const in_end = tv.input_end();
    const char* __restrict const in_safe_end = (in_end - in_base >= 16) ? (in_end - 16) : in_base;
    const char* __restrict const arena_base = tv.arena_base();

    sink.ensure(doc.raw_input().size() + 64u);
    char* __restrict p = sink.raw_cursor();
    char* __restrict pend = sink.raw_end();

    struct DomWriteFrame {
        uint32_t end_idx;
        char closer;
    };
    velori::detail::SmallStack<DomWriteFrame, 64> stack;
    DomWriteFrame frame{static_cast<uint32_t>(total), '\0'};
    bool first_in_container = true;

    auto ensure_room = [&](size_t need) __attribute__((always_inline)) {
        if (static_cast<size_t>(pend - p) < need) [[unlikely]] {
            sink.set_raw_cursor(p);
            sink.ensure(need + 4096u);
            p = sink.raw_cursor();
            pend = sink.raw_end();
        }
    };

    for (uint32_t idx = 1u; idx < total; ++idx) {
        while (frame.closer != '\0' && idx == frame.end_idx) {
            ensure_room(16u);
            *p++ = frame.closer;
            frame = stack.pop();
            first_in_container = false;
        }

        const TapeNode& n = nodes[idx];
        ensure_room(64u);

        if (!first_in_container && frame.closer != '\0') {
            *p++ = ',';
        }

        if (frame.closer == '}') {
            const uint32_t klen = n.raw_key_len();
            if (klen == 0u) [[unlikely]] {
                p[0] = '"'; p[1] = '"'; p[2] = ':'; p += 3;
            } else if (!n.has_key_in_arena()) [[likely]] {
                ensure_room(klen + 8u);
                const char* ksrc = in_base + n.key_or_len - 1u;
                if (ksrc + klen + 2u < in_end && ksrc[klen + 2u] == ':') [[likely]] {
                    copy_slice_fast(p, ksrc, klen + 3u, in_safe_end);
                } else {
                    copy_slice_fast(p, ksrc, klen + 2u, in_safe_end);
                    *p++ = ':';
                }
            } else {
                sink.set_raw_cursor(p);
                sink.put_double_quoted(std::string_view(arena_base + n.key_or_len, klen));
                sink.put_char(':');
                p = sink.raw_cursor();
                pend = sink.raw_end();
            }
        }

        switch (n.kind()) {
            case NodeKind::Object:
            case NodeKind::Array: {
                const bool is_obj = (n.kind() == NodeKind::Object);
                const char opn = is_obj ? '{' : '[';
                const char cls = is_obj ? '}' : ']';
                if (n.val_or_end == idx + 1u) {
                    p[0] = opn;
                    p[1] = cls;
                    p += 2;
                    first_in_container = false;
                } else {
                    *p++ = opn;
                    stack.push_unchecked_within_cap(frame);
                    frame = DomWriteFrame{n.val_or_end, cls};
                    first_in_container = true;
                }
                break;
            }
            case NodeKind::String: {
                const uint32_t vlen = n.raw_val_len();
                if (vlen == 0u) {
                    p[0] = '"'; p[1] = '"'; p += 2;
                } else if (!n.has_val_in_arena()) [[likely]] {
                    ensure_room(vlen + 8u);
                    copy_slice_fast(p, in_base + n.val_or_end - 1u, vlen + 2u, in_safe_end);
                } else {
                    sink.set_raw_cursor(p);
                    sink.put_double_quoted(std::string_view(arena_base + n.val_or_end, vlen));
                    p = sink.raw_cursor();
                    pend = sink.raw_end();
                }
                first_in_container = false;
                break;
            }
            case NodeKind::Int:
            case NodeKind::Float: {
                const uint32_t vlen = n.raw_val_len();
                ensure_room(vlen + 8u);
                if (!n.has_val_in_arena()) [[likely]] {
                    copy_slice_fast(p, in_base + n.val_or_end, vlen, in_safe_end);
                } else {
                    std::memcpy(p, arena_base + n.val_or_end, vlen);
                    p += vlen;
                }
                first_in_container = false;
                break;
            }
            case NodeKind::Bool:
                if (n.bool_val()) { std::memcpy(p, "true", 4u); p += 4; }
                else              { std::memcpy(p, "false", 5u); p += 5; }
                first_in_container = false;
                break;
            default:
                std::memcpy(p, "null", 4u);
                p += 4;
                first_in_container = false;
                break;
        }
    }

    while (frame.closer != '\0') {
        ensure_room(16u);
        *p++ = frame.closer;
        frame = stack.pop();
    }
    sink.set_raw_cursor(p);
}

} // namespace detail

void write_escaped_json_string(std::string& out, std::string_view s) {
    velori::detail::ByteSink sink(s.size() + 16u);
    sink.put_double_quoted(s);
    out.append(sink.view());
}

void write_string_into(const Document& doc, std::string& out) {
    velori::detail::ByteSink sink(out, doc.raw_input().size() + 128u);
    detail::write_dom_linear_into(sink, doc);
    sink.finish_into_target();
}

std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 128u);
    detail::write_dom_linear_into(sink, doc);
    return sink.to_string();
}

} // namespace velori::json
