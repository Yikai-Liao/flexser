// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/brace_engine.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/small_stack.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <bit>
#include <cstdint>
#include <cstring>

namespace flexser::core::brace_detail {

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
FLEXSER_AINLINE void emit_leaf_node(
    TapeNode*& __restrict out, const TapeNode* __restrict tape_base,
    PodBuffer<OverflowSpan>* __restrict overflows,
    NodeKind kind, uint32_t parent, const RawSpan& k,
    uint32_t voff, uint32_t vlen, bool varena, bool bflag) {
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
}

[[nodiscard]] FLEXSER_AINLINE bool scan_number_untyped(
    const char*& __restrict p, const char* const base_in,
    const char* const safe_end, const char* const end_in, size_t bom,
    uint32_t& out_off, uint32_t& out_len, NodeKind& out_kind, Error& err) noexcept {
    const char* const n_start = p;
    const auto raw_off = static_cast<uint32_t>(n_start - base_in);
    if (*p == '-') {
        if (++p >= end_in) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "lone minus in number"};
            return false;
        }
    }
    const uint8_t d0 = static_cast<uint8_t>(*p - '0');
    if (d0 > 9u) [[unlikely]] {
        err = Error{ErrorCode::InvalidNumber, bom + raw_off, "expected digit in number"};
        return false;
    }
    ++p;
    if (d0 == 0u) {
        if (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "leading zero in number"};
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
        if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing exponent digits"};
            return false;
        }
        ++p;
        while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }
    if (p < end_in && !dsl::kDefaultStopLut[static_cast<uint8_t>(*p)]) [[unlikely]] {
        err = Error{ErrorCode::InvalidNumber, bom + raw_off, "invalid trailing character in number"};
        return false;
    }
    out_off = raw_off;
    out_len = static_cast<uint32_t>(p - n_start);
    out_kind = nkind;
    return true;
}

template <bool BuildTape>
[[nodiscard]] FLEXSER_AINLINE bool scan_literal_untyped(
    const char*& __restrict p, const char* const base_in,
    const char* const safe_end, const char* const end_in, size_t bom,
    TapeNode*& __restrict out, const TapeNode* __restrict tape_base,
    PodBuffer<OverflowSpan>* __restrict overflows,
    uint32_t parent_idx, const RawSpan& key, Error& err) {
    const char c = *p;
    const size_t off = static_cast<size_t>(p - base_in);
    if (c == 't') {
        const bool ok = (p < safe_end) ? (flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le("true"))
                                       : (static_cast<size_t>(end_in - p) >= 4u && std::memcmp(p, "true", 4u) == 0);
        if (!ok || (p + 4u < end_in && !dsl::kDefaultStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid true literal"};
            return false;
        }
        p += 4u;
        emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Bool, parent_idx, key, 0u, 0u, false, true);
        return true;
    }
    if (c == 'f') {
        const bool ok = (p < safe_end)
                            ? (flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le("fals") && p[4] == 'e')
                            : (static_cast<size_t>(end_in - p) >= 5u && std::memcmp(p, "false", 5u) == 0);
        if (!ok || (p + 5u < end_in && !dsl::kDefaultStopLut[static_cast<uint8_t>(p[5])])) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid false literal"};
            return false;
        }
        p += 5u;
        emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Bool, parent_idx, key, 0u, 0u, false, false);
        return true;
    }
    const bool ok = (p < safe_end) ? (flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le("null"))
                                   : (static_cast<size_t>(end_in - p) >= 4u && std::memcmp(p, "null", 4u) == 0);
    if (!ok || (p + 4u < end_in && !dsl::kDefaultStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid null literal"};
        return false;
    }
    p += 4u;
    emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Null, parent_idx, key, 0u, 0u, false, false);
    return true;
}

template <bool BuildTape>
[[nodiscard]] bool run_brace_untyped_scalar(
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

    auto skip_ws = [&]() __attribute__((always_inline)) {
        while (p < end_in && dsl::detail::is_ws4(*p)) ++p;
    };

    auto scan_str = [&](RawSpan& span) -> bool {
        const char* const s_start = p;
        const auto raw_off = static_cast<uint32_t>(s_start - base_in);
        uint32_t aoff = 0;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
            s_start, s_start, end_in, '"', escape::kEscapeStrict,
            validate_utf8, false, BuildTape,
            arena, nullptr, aoff, out_data, out_len, escaped, after_q, eoff, base_in);
        if (ec != ErrorCode::Ok) {
            err = Error{ec, bom + eoff, "invalid string"};
            return false;
        }
        p = after_q;
        if constexpr (BuildTape) {
            span = escaped ? RawSpan{aoff, static_cast<uint32_t>(out_len), true}
                           : RawSpan{out_len == 0u ? 0u : raw_off, static_cast<uint32_t>(out_len), false};
        }
        return true;
    };

    flexser::detail::SmallStack<UntypedFrame, 64> stack;
    UntypedFrame frame{0u, '\0'};

    for (;;) {
        RawSpan key{};
        if (frame.closer == '}') {
            skip_ws();
            if (p >= end_in || *p != '"') {
                if (validate_utf8 && p < end_in && static_cast<uint8_t>(*p) >= 0x80u &&
                    utf8::valid_up_to(std::string_view(p, static_cast<size_t>(end_in - p))) == 0u) {
                    err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>(p - base_in), "invalid UTF-8"};
                    return false;
                }
                err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            bom + static_cast<size_t>(p - base_in), "expected quoted key in object"};
                return false;
            }
            ++p;
            if (!scan_str(key)) return false;
            skip_ws();
            if (p >= end_in || *p != ':') {
                err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            bom + static_cast<size_t>(p - base_in), "expected ':' after key"};
                return false;
            }
            ++p;
        }

        skip_ws();
        if (p >= end_in) {
            err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
            return false;
        }
        const char c = *p;
        if (c == '"') {
            ++p;
            RawSpan val{};
            if (!scan_str(val)) return false;
            emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::String, frame.container_idx,
                                      key, val.off, val.len, val.in_arena, false);
        } else if (static_cast<uint8_t>(c - '0') <= 9u || c == '-') {
            uint32_t noff = 0, nlen = 0;
            NodeKind nkind = NodeKind::Int;
            if (!scan_number_untyped(p, base_in, safe_end, end_in, bom, noff, nlen, nkind, err)) return false;
            emit_leaf_node<BuildTape>(out, tape_base, overflows, nkind, frame.container_idx, key, noff, nlen, false, false);
        } else if (c == '{' || c == '[') {
            if (depth_rem == 0u) {
                err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in),
                            "nesting exceeds max_depth"};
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
                if (kp > TapeNode::kMaxFastKey) {
                    kp = TapeNode::kKeySentinel;
                    overflows->push_back(OverflowSpan{child_idx, key.len, 0u});
                }
                *out++ = TapeNode::make_container(
                    is_obj ? NodeKind::Object : NodeKind::Array,
                    frame.container_idx, key.off, kp, child_idx + 1u, key.in_arena);
            }
            skip_ws();
            if (p < end_in && *p == child_closer) {
                ++p;
                ++depth_rem;
            } else {
                stack.push_unchecked_within_cap(frame);
                frame = UntypedFrame{child_idx, child_closer};
                continue;
            }
        } else if (c == 't' || c == 'f' || c == 'n') {
            if (!scan_literal_untyped<BuildTape>(
                    p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                return false;
        } else {
            if (validate_utf8 && static_cast<uint8_t>(c) >= 0x80u &&
                utf8::valid_up_to(std::string_view(p, static_cast<size_t>(end_in - p))) == 0u) {
                err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>(p - base_in), "invalid UTF-8"};
                return false;
            }
            err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                        "unexpected character in value"};
            return false;
        }

        while (frame.closer != '\0') {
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
            if (validate_utf8 && p < end_in && static_cast<uint8_t>(*p) >= 0x80u &&
                utf8::valid_up_to(std::string_view(p, static_cast<size_t>(end_in - p))) == 0u) {
                err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>(p - base_in), "invalid UTF-8"};
                return false;
            }
            err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        bom + static_cast<size_t>(p - base_in),
                        "expected ',' or closing delimiter in container"};
            return false;
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) {
                if (validate_utf8 && static_cast<uint8_t>(*p) >= 0x80u &&
                    utf8::valid_up_to(std::string_view(p, static_cast<size_t>(end_in - p))) == 0u) {
                    err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>(p - base_in), "invalid UTF-8"};
                    return false;
                }
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                            "trailing tokens after root"};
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

// ============================================================================
// Adaptive Runtime Inline-Cache (`WireShapeCache`) for Repeated Object Shapes
// ----------------------------------------------------------------------------
// Records observed wire key headers (`<= 32B`) on the first instance of an
// object at a depth slot and verifies subsequent instances with 8-byte word
// XOR guards. Tracks `miss_streak` and disables speculation after 3 consecutive
// misses so polymorphic/shuffled inputs never thrash on failed guards.
// ============================================================================

enum class SimdDomStatus : uint8_t {
    Ok = 0,
    Error = 1,
    FallbackScalar = 2,
};

struct ShapeFieldPred {
    uint64_t w0 = 0;
    uint64_t mask0 = 0;
    uint64_t w_tail = 0;
    uint64_t w1 = 0;
    uint64_t w2 = 0;
    uint8_t tail_off = 0;
    uint8_t wire_len = 0;
    uint8_t key_rel = 0;
    uint8_t key_len = 0;
    uint8_t sub_slot_or_len = 0;
    NodeKind kind_hint = NodeKind::Null;
};

struct DepthShape {
    ShapeFieldPred fields[8]{};
    uint64_t close_w = 0;
    uint8_t count = 0;
    uint8_t close_len = 0;
    uint8_t miss_streak = 0;
    bool sealed = false;
    bool all_scalars = false;
    bool can_fast_exec = false;
};

struct FastDomFrame {
    uint32_t container_idx = 0u;
    char closer = '\0';
    uint8_t shape_slot = 0u;
    uint8_t field_idx = 0u;
    bool recording = false;
    bool predicting = false;
    bool has_nested = false;
    bool has_complex_nested = false;
};

[[nodiscard]] FLEXSER_AINLINE bool match_wire_prefix(const char* p, const ShapeFieldPred& fp) noexcept {
    if (fp.wire_len <= 8u) [[likely]] {
        return ((flexser::detail::load_u64_le(p) ^ fp.w0) & fp.mask0) == 0ULL;
    }
    if (fp.wire_len <= 16u) [[likely]] {
        return flexser::detail::load_u64_le(p) == fp.w0 &&
               flexser::detail::load_u64_le(p + fp.tail_off) == fp.w_tail;
    }
    if (fp.wire_len <= 24u) [[likely]] {
        return flexser::detail::load_u64_le(p) == fp.w0 &&
               flexser::detail::load_u64_le(p + 8u) == fp.w1 &&
               flexser::detail::load_u64_le(p + fp.tail_off) == fp.w_tail;
    }
    return flexser::detail::load_u64_le(p) == fp.w0 &&
           flexser::detail::load_u64_le(p + 8u) == fp.w1 &&
           flexser::detail::load_u64_le(p + 16u) == fp.w2 &&
           flexser::detail::load_u64_le(p + fp.tail_off) == fp.w_tail;
}

FLEXSER_AINLINE void record_wire_prefix(
    const char* prefix_p, uint8_t wlen, uint8_t krel, uint8_t klen, ShapeFieldPred& fp) noexcept {
    fp.w0 = flexser::detail::load_u64_le(prefix_p);
    if (wlen <= 8u) {
        fp.mask0 = (wlen == 8u) ? ~0ULL : ((1ULL << (wlen * 8u)) - 1ULL);
        fp.tail_off = 0u;
        fp.w_tail = 0ULL;
    } else {
        fp.mask0 = ~0ULL;
        fp.tail_off = static_cast<uint8_t>(wlen - 8u);
        fp.w_tail = flexser::detail::load_u64_le(prefix_p + fp.tail_off);
        if (wlen > 16u) fp.w1 = flexser::detail::load_u64_le(prefix_p + 8u);
        if (wlen > 24u) fp.w2 = flexser::detail::load_u64_le(prefix_p + 16u);
    }
    fp.wire_len = wlen;
    fp.key_rel = krel;
    fp.key_len = klen;
    fp.sub_slot_or_len = 0u;
}

[[nodiscard]] FLEXSER_AINLINE bool scan_int_safe_inline(
    const char*& __restrict p, uint32_t& out_len) noexcept {
    constexpr uint64_t kZero = 0x3030303030303030ULL;
    constexpr uint64_t kNine = 0x3939393939393939ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    const uint32_t neg = (*p == '-') ? 1u : 0u;
    const uint64_t wi = flexser::detail::load_u64_le(p + neg);
    const uint64_t noni = (wi | (wi - kZero) | (kNine - wi)) & kHi;
    uint32_t ri = 0u;
    if (noni != 0ULL) [[likely]] {
        ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
    } else {
        if (p[neg] == '0') [[unlikely]] return false;
        const uint64_t wi2 = flexser::detail::load_u64_le(p + neg + 8u);
        const uint64_t noni2 = (wi2 | (wi2 - kZero) | (kNine - wi2)) & kHi;
        if (noni2 == 0ULL) [[unlikely]] return false;
        ri = 8u + static_cast<uint32_t>(std::countr_zero(noni2) >> 3);
    }
    if (ri == 0u || (ri > 1u && p[neg] == '0')) [[unlikely]] return false;
    const uint32_t ilen = neg + ri;
    if (!dsl::kDefaultStopLut[static_cast<uint8_t>(p[ilen])]) [[unlikely]] return false;
    out_len = ilen;
    p += ilen;
    return true;
}

[[nodiscard]] FLEXSER_AINLINE bool scan_float_safe_inline(
    const char*& __restrict p, uint32_t& out_len, NodeKind& out_kind) noexcept {
    constexpr uint64_t kZero = 0x3030303030303030ULL;
    constexpr uint64_t kNine = 0x3939393939393939ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    const uint32_t neg = (*p == '-') ? 1u : 0u;
    const uint64_t wi = flexser::detail::load_u64_le(p + neg);
    const uint64_t noni = (wi | (wi - kZero) | (kNine - wi)) & kHi;
    if (noni == 0ULL) [[unlikely]] return false;
    const uint32_t ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
    if (ri == 0u || (ri > 1u && p[neg] == '0')) [[unlikely]] return false;
    const uint32_t ilen = neg + ri;
    const char nc = p[ilen];
    if (nc == '.') [[likely]] {
        const uint64_t wf = flexser::detail::load_u64_le(p + ilen + 1u);
        const uint64_t nonf = (wf | (wf - kZero) | (kNine - wf)) & kHi;
        if (nonf == 0ULL) [[unlikely]] return false;
        const uint32_t rf = static_cast<uint32_t>(std::countr_zero(nonf) >> 3);
        if (rf == 0u) [[unlikely]] return false;
        const uint32_t flen = ilen + 1u + rf;
        if (dsl::kDefaultStopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
        return false;
    }
    if (dsl::kDefaultStopLut[static_cast<uint8_t>(nc)]) {
        out_len = ilen;
        out_kind = NodeKind::Int;
        p += ilen;
        return true;
    }
    return false;
}

[[nodiscard]] FLEXSER_AINLINE bool scan_num_safe_inline(
    const char*& __restrict p, uint32_t& out_len, NodeKind& out_kind) noexcept {
    constexpr uint64_t kZero = 0x3030303030303030ULL;
    constexpr uint64_t kNine = 0x3939393939393939ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    const uint32_t neg = (*p == '-') ? 1u : 0u;
    const uint64_t wi = flexser::detail::load_u64_le(p + neg);
    const uint64_t noni = (wi | (wi - kZero) | (kNine - wi)) & kHi;
    uint32_t ri = 0u;
    if (noni != 0ULL) [[likely]] {
        ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
    } else {
        if (p[neg] == '0') [[unlikely]] return false;
        const uint64_t wi2 = flexser::detail::load_u64_le(p + neg + 8u);
        const uint64_t noni2 = (wi2 | (wi2 - kZero) | (kNine - wi2)) & kHi;
        if (noni2 == 0ULL) [[unlikely]] return false;
        ri = 8u + static_cast<uint32_t>(std::countr_zero(noni2) >> 3);
    }
    if (ri == 0u || (ri > 1u && p[neg] == '0')) [[unlikely]] return false;
    const uint32_t ilen = neg + ri;
    const char nc = p[ilen];
    if (dsl::kDefaultStopLut[static_cast<uint8_t>(nc)]) [[likely]] {
        out_len = ilen;
        out_kind = NodeKind::Int;
        p += ilen;
        return true;
    }
    if (nc == '.') [[likely]] {
        const uint64_t wf = flexser::detail::load_u64_le(p + ilen + 1u);
        const uint64_t nonf = (wf | (wf - kZero) | (kNine - wf)) & kHi;
        if (nonf == 0ULL) [[unlikely]] return false;
        const uint32_t rf = static_cast<uint32_t>(std::countr_zero(nonf) >> 3);
        if (rf == 0u) [[unlikely]] return false;
        const uint32_t flen = ilen + 1u + rf;
        if (dsl::kDefaultStopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
    }
    return false;
}

template <bool BuildTape>
[[nodiscard]] __attribute__((noinline)) bool unescape_quoted_to_arena_fast(
    const char* s_start, const char* first_bs, const char* end_in, const char* base_in,
    size_t bom, bool validate_utf8, StringArena* __restrict arena,
    RawSpan& span, const char*& out_after_q, Error& err) {
    const size_t prefix_len = static_cast<size_t>(first_bs - s_start);
    if constexpr (BuildTape) {
        uint64_t hi_post = 0ULL;
        if (prefix_len < 1500u) [[likely]] {
            uint32_t aoff = 0u;
            char* const dst = arena->alloc_raw(2048u, aoff);
            if (prefix_len > 0u) {
                if (prefix_len <= 64u && static_cast<size_t>(end_in - s_start) >= 64u) [[likely]] {
                    std::memcpy(dst, s_start, 16u);
                    if (prefix_len > 16u) std::memcpy(dst + 16u, s_start + 16u, 16u);
                    if (prefix_len > 32u) std::memcpy(dst + 32u, s_start + 32u, 16u);
                    if (prefix_len > 48u) std::memcpy(dst + 48u, s_start + 48u, 16u);
                } else {
                    std::memcpy(dst, s_start, prefix_len);
                }
            }
            size_t wpos = prefix_len;
            const char* p = first_bs;
            const char* const safe16 = (end_in - s_start >= 16) ? (end_in - 16) : s_start;
            const char* const safe8  = (end_in - s_start >= 8)  ? (end_in - 8)  : s_start;
            for (;;) {
                const char* const bs_ptr = p;
                if (p + 1 >= end_in) [[unlikely]] {
                    err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed string"};
                    return false;
                }
                ++p;
                const uint8_t esc = static_cast<uint8_t>(*p++);
                if (wpos >= 1980u) [[unlikely]] break;
                const char simple = escape::detail::kStandardBackslashLut[esc];
                if (simple != 0) [[likely]] {
                    dst[wpos++] = simple;
                } else if (esc == 'u') {
                    char* up = dst + wpos;
                    size_t rel = 0;
                    if (!escape::detail::decode_u16_escape(p, static_cast<size_t>(end_in - p), rel, up)) [[unlikely]] {
                        err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid escape"};
                        return false;
                    }
                    p += rel;
                    wpos = static_cast<size_t>(up - dst);
                } else [[unlikely]] {
                    err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid escape"};
                    return false;
                }
                while (p <= safe16 && wpos <= 2016u) {
                    const uint64_t w0 = flexser::detail::load_u64_le(p);
                    const uint64_t w1 = flexser::detail::load_u64_le(p + 8u);
                    std::memcpy(dst + wpos, &w0, 8u);
                    std::memcpy(dst + wpos + 8u, &w1, 8u);
                    const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                    if (m0 != 0ULL) {
                        const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                        if (validate_utf8 && hit > 0u) hi_post |= (w0 << ((8u - hit) * 8u));
                        p += hit; wpos += hit; goto a_hit;
                    }
                    if (validate_utf8) hi_post |= w0;
                    const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
                    if (m1 != 0ULL) {
                        const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                        if (validate_utf8 && hit > 0u) hi_post |= (w1 << ((8u - hit) * 8u));
                        p += 8u + hit; wpos += 8u + hit; goto a_hit;
                    }
                    if (validate_utf8) hi_post |= w1;
                    p += 16u; wpos += 16u;
                }
                while (p <= safe8 && wpos <= 2032u) {
                    const uint64_t w = flexser::detail::load_u64_le(p);
                    std::memcpy(dst + wpos, &w, 8u);
                    const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                    if (m == 0ULL) [[likely]] { if (validate_utf8) hi_post |= w; p += 8u; wpos += 8u; continue; }
                    const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
                    if (validate_utf8 && hit > 0u) hi_post |= (w << ((8u - hit) * 8u));
                    p += hit; wpos += hit;
                    goto a_hit;
                }
                while (p < end_in && wpos < 2040u) {
                    const uint8_t b = static_cast<uint8_t>(*p);
                    if (b == '"' || b == '\\' || b < 0x20u) goto a_hit;
                    if (validate_utf8) hi_post |= (static_cast<uint64_t>(b) << 56);
                    dst[wpos++] = static_cast<char>(b);
                    ++p;
                }
                if (wpos >= 2040u) [[unlikely]] break;
                err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed string"};
                return false;
            a_hit:
                if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "control char in string"};
                    return false;
                }
                if (*p == '\\') continue;
                if (validate_utf8 && (hi_post & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(dst + prefix_len, wpos - prefix_len)) [[unlikely]] {
                        arena->commit_used(aoff, 0u);
                        break;
                    }
                }
                arena->commit_used(aoff, wpos);
                span = RawSpan{aoff, static_cast<uint32_t>(wpos), true};
                out_after_q = p + 1u;
                return true;
            }
            arena->commit_used(aoff, 0u);
        }
    }
    uint32_t aoff = 0u;
    const char* out_data = nullptr;
    size_t out_len = 0, eoff = 0;
    bool escaped = false;
    const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
        s_start, first_bs, end_in, '"', escape::kEscapeStrict,
        validate_utf8, false, BuildTape, arena, nullptr, aoff, out_data, out_len, escaped, out_after_q, eoff, base_in);
    if (ec != ErrorCode::Ok) [[unlikely]] {
        err = Error{ec, bom + eoff, "invalid string"};
        return false;
    }
    if constexpr (BuildTape) span = RawSpan{aoff, static_cast<uint32_t>(out_len), true};
    return true;
}

// Single unified predicted-object executor (`AllowNested == true` permits 1 level of
// nested scalar objects and 1D numeric arrays; `AllowNested == false` executes leaf objects).
template <bool BuildTape, bool AllowNested>
[[nodiscard]] FLEXSER_AINLINE bool try_exec_predicted_object(
    const char*& __restrict p, const char* const base_in, const char* const safe_end, const char* const end_in,
    size_t bom, bool validate_utf8, const DepthShape* const all_shapes, const DepthShape& sh,
    uint32_t parent_idx, const RawSpan& obj_key,
    StringArena* __restrict arena, TapeNode*& __restrict out, TapeNode* const tape_base) {
    if (p >= safe_end || obj_key.len > TapeNode::kMaxFastKey) [[unlikely]] return false;
    const char* q = p;
    TapeNode* const saved_out = out;
    const size_t saved_arena_sz = (BuildTape && arena) ? arena->size() : 0u;
    uint32_t obj_idx = 0u;
    if constexpr (BuildTape) {
        obj_idx = static_cast<uint32_t>(out - tape_base);
        *out++ = TapeNode::make_container(
            NodeKind::Object, parent_idx, obj_key.off, obj_key.len, obj_idx + 1u + sh.count, obj_key.in_arena);
    }

    auto step_field = [&](const ShapeFieldPred& fp) __attribute__((always_inline)) -> bool {
        if (q >= safe_end || !match_wire_prefix(q, fp)) [[unlikely]] return false;
        const uint32_t koff = fp.key_len == 0u ? 0u : static_cast<uint32_t>((q - base_in) + fp.key_rel);
        q += fp.wire_len;
        const char vc = *q;

        if (fp.kind_hint == NodeKind::Int) {
            const uint32_t voff = static_cast<uint32_t>(q - base_in);
            uint32_t nlen = 0u;
            if (!scan_int_safe_inline(q, nlen)) [[unlikely]] {
                NodeKind nk = NodeKind::Float;
                if (!scan_float_safe_inline(q, nlen, nk)) [[unlikely]] return false;
                if constexpr (BuildTape) {
                    *out++ = TapeNode::make_fast_leaf(nk, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
                }
                return true;
            }
            if constexpr (BuildTape) {
                *out++ = TapeNode::make_fast_leaf(NodeKind::Int, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
            }
            return true;
        }
        if (fp.kind_hint == NodeKind::Float) {
            const uint32_t voff = static_cast<uint32_t>(q - base_in);
            uint32_t nlen = 0u;
            NodeKind nk = NodeKind::Float;
            if (!scan_float_safe_inline(q, nlen, nk)) [[unlikely]] return false;
            if constexpr (BuildTape) {
                *out++ = TapeNode::make_fast_leaf(nk, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
            }
            return true;
        }
        if (fp.kind_hint == NodeKind::String) {
            if (vc != '"' || q >= safe_end) [[unlikely]] return false;
            ++q;
            const char* const s0 = q;
            const uint32_t voff = static_cast<uint32_t>(s0 - base_in);
            if constexpr (AllowNested) {
                if (fp.sub_slot_or_len >= 8u && fp.sub_slot_or_len <= 16u && s0[fp.sub_slot_or_len] == '"') [[likely]] {
                    const uint64_t w0 = flexser::detail::load_u64_le(s0);
                    const uint64_t wt = flexser::detail::load_u64_le(s0 + fp.sub_slot_or_len - 8u);
                    const uint64_t mh = validate_utf8
                        ? (simd::quote_bs_ctrl_hi_mask_u64<'"'>(w0) | simd::quote_bs_ctrl_hi_mask_u64<'"'>(wt))
                        : (simd::quote_bs_ctrl_mask_u64<'"'>(w0) | simd::quote_bs_ctrl_mask_u64<'"'>(wt));
                    if (mh == 0ULL) [[likely]] {
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                              voff, fp.sub_slot_or_len, false, false, false);
                        }
                        q = s0 + fp.sub_slot_or_len + 1u;
                        return true;
                    }
                }
            }
            uint64_t hi_acc = 0ULL;
            for (size_t off = 0; off < 64u; off += 8u) {
                const uint64_t w = flexser::detail::load_u64_le(s0 + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { if (validate_utf8) hi_acc |= w; continue; }
                const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (validate_utf8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
                const size_t hit = off + in_w;
                const char ch = s0[hit];
                if (ch == '"') [[likely]] {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                    }
                    if constexpr (BuildTape) {
                        *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                          hit == 0u ? 0u : voff, static_cast<uint32_t>(hit),
                                                          false, false, false);
                    }
                    q = s0 + hit + 1u;
                    return true;
                }
                if constexpr (AllowNested) {
                    if (ch == '\\') {
                        if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                            if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                        }
                        RawSpan esc_sp{};
                        const char* after_q = nullptr;
                        Error dummy_err{};
                        if (!unescape_quoted_to_arena_fast<BuildTape>(
                                s0, s0 + hit, end_in, base_in, bom, validate_utf8, arena, esc_sp, after_q, dummy_err)) [[unlikely]]
                            return false;
                        if (BuildTape && esc_sp.len > TapeNode::kMaxFastVal) [[unlikely]] return false;
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                              esc_sp.off, esc_sp.len, false, false, true);
                        }
                        q = after_q;
                        return true;
                    }
                }
                return false;
            }
            return false;
        }
        if constexpr (AllowNested) {
            if (fp.kind_hint == NodeKind::Object) {
                if (vc != '{') [[unlikely]] return false;
                const DepthShape& sub_sh = all_shapes[fp.sub_slot_or_len & 15u];
                if (!sub_sh.all_scalars) [[unlikely]] return false;
                const char* sub_q = q + 1u;
                const RawSpan sub_key{koff, fp.key_len, false};
                if (!try_exec_predicted_object<BuildTape, false>(
                        sub_q, base_in, safe_end, end_in, bom, validate_utf8, all_shapes, sub_sh,
                        obj_idx, sub_key, arena, out, tape_base)) [[unlikely]] {
                    return false;
                }
                q = sub_q;
                return true;
            }
            if (fp.kind_hint == NodeKind::Array) {
                if (vc != '[') [[unlikely]] return false;
                ++q;
                uint32_t sub_idx = 0u;
                if constexpr (BuildTape) {
                    sub_idx = static_cast<uint32_t>(out - tape_base);
                    *out++ = TapeNode::make_container(NodeKind::Array, obj_idx, koff, fp.key_len, sub_idx + 1u, false);
                }
                if (*q == ']') { ++q; return true; }
                for (;;) {
                    if (q >= safe_end) [[unlikely]] return false;
                    const uint32_t voff = static_cast<uint32_t>(q - base_in);
                    uint32_t nlen = 0u; NodeKind nk = NodeKind::Int;
                    if (!scan_num_safe_inline(q, nlen, nk)) [[unlikely]] return false;
                    if constexpr (BuildTape) {
                        *out++ = TapeNode::make_fast_leaf(nk, sub_idx, 0u, 0u, voff, nlen, false, false, false);
                    }
                    if (*q == ',') { ++q; q += (*q == ' '); continue; }
                    if (*q == ']') { ++q; break; }
                    return false;
                }
                if constexpr (BuildTape) tape_base[sub_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                return true;
            }
        }
        if (vc != 't' && vc != 'f') [[unlikely]] return false;
        const bool is_t = (vc == 't');
        const uint64_t w = flexser::detail::load_u64_le(q);
        const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
        const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
        const size_t adv = is_t ? 4u : 5u;
        if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::kDefaultStopLut[static_cast<uint8_t>(q[adv])]) [[unlikely]]
            return false;
        q += adv;
        if constexpr (BuildTape) {
            *out++ = TapeNode::make_fast_leaf(NodeKind::Bool, obj_idx, koff, fp.key_len, 0u, 0u, is_t, false, false);
        }
        return true;
    };

    // General 2-way pipelined execution across arbitrary field counts `1..8`
    bool ok = true;
    uint8_t fi = 0u;
    for (; fi + 2u <= sh.count; fi += 2u) {
        if (!step_field(sh.fields[fi]) || !step_field(sh.fields[fi + 1u])) [[unlikely]] {
            ok = false;
            break;
        }
    }
    if (ok && fi < sh.count) {
        ok = step_field(sh.fields[fi]);
    }

    if (!ok || q >= safe_end) [[unlikely]] {
        out = saved_out;
        if constexpr (BuildTape) { if (arena) arena->commit_used(0u, saved_arena_sz); }
        return false;
    }
    const uint64_t cdiff = flexser::detail::load_u64_le(q) ^ sh.close_w;
    const bool closed = (sh.close_len == 8u) ? (cdiff == 0ULL) : ((cdiff << ((8u - sh.close_len) * 8u)) == 0ULL);
    if (!closed) [[unlikely]] {
        out = saved_out;
        if constexpr (BuildTape) { if (arena) arena->commit_used(0u, saved_arena_sz); }
        return false;
    }
    if constexpr (BuildTape) tape_base[obj_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    p = q + sh.close_len;
    return true;
}

template <bool BuildTape>
[[nodiscard]] SimdDomStatus run_brace_simd_dom(
    std::string_view input, size_t bom, uint32_t max_depth, bool validate_utf8,
    TapeBuilder* __restrict tb, Error& err) {
    const char* __restrict p = input.data();
    const char* const base_in = p;
    const size_t len = input.size();
    const char* const end_in = p + len;
    const char* const safe_end = (len >= 64u) ? (end_in - 64u) : base_in;
    uint32_t depth_rem = max_depth;

    TapeNode* __restrict out = nullptr;
    TapeNode* __restrict tape_base = nullptr;
    StringArena* __restrict arena = nullptr;
    PodBuffer<OverflowSpan>* __restrict overflows = nullptr;
    if constexpr (BuildTape) {
        out = tb->reserve_raw_batch((len / 2u) + 16u);
        tape_base = tb->nodes().data();
        arena = &tb->arena();
        overflows = &tb->overflows();
    }

    auto skip_ws = [&]() __attribute__((always_inline)) {
        if (p < end_in && static_cast<uint8_t>(*p) > 0x20u) [[likely]] return;
        if (p < safe_end) {
            if (!dsl::detail::is_ws4(*p)) return;
            ++p;
            if (static_cast<uint8_t>(*p) > 0x20u) return;
            while (p < safe_end && flexser::detail::load_u64_le(p) == 0x2020202020202020ULL) p += 8u;
            if (p < safe_end && flexser::detail::load_u32_le(p) == 0x20202020u) p += 4u;
            while (p < end_in && dsl::detail::is_ws4(*p)) ++p;
            return;
        }
        while (p < end_in && dsl::detail::is_ws4(*p)) ++p;
    };

    auto scan_str_gpr = [&]<size_t InlineBytes>(RawSpan& span) __attribute__((always_inline)) -> bool {
        const char* const s_start = p;
        const auto raw_off = static_cast<uint32_t>(s_start - base_in);
        const char* resume = s_start;
        uint64_t hi_acc = 0ULL;
        if (s_start < safe_end) [[likely]] {
            for (size_t off = 0; off < InlineBytes; off += 8u) {
                const uint64_t w = flexser::detail::load_u64_le(s_start + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { if (validate_utf8) hi_acc |= w; continue; }
                const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (validate_utf8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
                const size_t hit = off + in_w;
                const char ch = s_start[hit];
                if (ch == '"') [[likely]] {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        if (!simd::is_valid_utf8_l1(s_start, hit)) [[unlikely]] {
                            const size_t ok_len = utf8::valid_up_to(std::string_view(s_start, hit));
                            err = Error{ErrorCode::InvalidUtf8, bom + raw_off + ok_len, "invalid UTF-8 in string"};
                            return false;
                        }
                    }
                    p = s_start + hit + 1u;
                    if constexpr (BuildTape) {
                        span = RawSpan{hit == 0u ? 0u : raw_off, static_cast<uint32_t>(hit), false};
                    }
                    return true;
                }
                if (ch == '\\') {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        if (!simd::is_valid_utf8_l1(s_start, hit)) [[unlikely]] {
                            const size_t ok_len = utf8::valid_up_to(std::string_view(s_start, hit));
                            err = Error{ErrorCode::InvalidUtf8, bom + raw_off + ok_len, "invalid UTF-8 in string"};
                            return false;
                        }
                    }
                    const char* after_q = nullptr;
                    if (!unescape_quoted_to_arena_fast<BuildTape>(
                            s_start, s_start + hit, end_in, base_in, bom, validate_utf8, arena, span, after_q, err)) [[unlikely]]
                        return false;
                    p = after_q;
                    return true;
                }
                if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, bom + raw_off + hit, "unescaped control char in string"};
                    return false;
                }
                resume = s_start + hit;
                break;
            }
            if (resume == s_start) resume = s_start + InlineBytes;
        }
        uint32_t aoff = 0;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
            s_start, resume, end_in, '"', escape::kEscapeStrict,
            validate_utf8, (hi_acc & 0x8080808080808080ULL) != 0ULL, BuildTape,
            arena, nullptr, aoff, out_data, out_len, escaped, after_q, eoff, base_in);
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, bom + eoff, "invalid string"};
            return false;
        }
        p = after_q;
        if constexpr (BuildTape) {
            span = escaped ? RawSpan{aoff, static_cast<uint32_t>(out_len), true}
                           : RawSpan{out_len == 0u ? 0u : raw_off, static_cast<uint32_t>(out_len), false};
        }
        return true;
    };

    DepthShape shapes[16]{};
    flexser::detail::SmallStack<FastDomFrame, 64> stack;
    FastDomFrame frame{};
    const char* member_wire_start = p;

    for (;;) {
        RawSpan key{};
        if (frame.closer == '}') {
            if (frame.predicting && p < safe_end) [[likely]] {
                DepthShape& sh = shapes[frame.shape_slot];
                if (frame.field_idx < sh.count) [[likely]] {
                    const ShapeFieldPred& fp = sh.fields[frame.field_idx];
                    if (match_wire_prefix(p, fp)) [[likely]] {
                        if constexpr (BuildTape) {
                            key = RawSpan{fp.key_len == 0u ? 0u : static_cast<uint32_t>((p - base_in) + fp.key_rel),
                                          fp.key_len, false};
                        }
                        p += fp.wire_len;
                        ++frame.field_idx;
                        goto parse_val;
                    }
                }
                frame.predicting = false;
                if (frame.field_idx > 0u) {
                    if (++sh.miss_streak > 3u) [[unlikely]] {
                        sh.sealed = false;
                        sh.can_fast_exec = false;
                    }
                    goto slow_after_val;
                }
                member_wire_start = p;
                skip_ws();
                if (p < end_in && *p == '}') {
                    ++p;
                    ++depth_rem;
                    if constexpr (BuildTape) {
                        tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                    }
                    frame = stack.pop();
                    goto after_val;
                }
                const uint8_t next_streak = static_cast<uint8_t>(sh.miss_streak + 1u);
                sh.count = 0u;
                sh.close_len = 0u;
                sh.sealed = false;
                sh.all_scalars = false;
                sh.can_fast_exec = false;
                sh.miss_streak = next_streak;
                if (next_streak <= 4u) {
                    frame.recording = true;
                }
            }

            if (p >= end_in || *p != '"') {
                skip_ws();
                if (p >= end_in || *p != '"') [[unlikely]] {
                    if (validate_utf8 && p < end_in && static_cast<uint8_t>(*p) >= 0x80u) return SimdDomStatus::FallbackScalar;
                    err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                bom + static_cast<size_t>(p - base_in), "expected quoted key in object"};
                    return SimdDomStatus::Error;
                }
            }
            const char* const key_chars_start = ++p;
            if (p < safe_end) [[likely]] {
                const uint64_t w0 = flexser::detail::load_u64_le(p);
                const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                if (m0 != 0ULL) [[likely]] {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                    if (p[hit] == '"' && p[hit + 1u] == ':') [[likely]] {
                        if (validate_utf8 && hit > 0u && ((w0 << ((8u - hit) * 8u)) & 0x8080808080808080ULL) != 0ULL) {
                            if (!simd::is_valid_utf8_l1(p, hit)) [[unlikely]] {
                                const size_t ok_len = utf8::valid_up_to(std::string_view(p, hit));
                                err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>((p - base_in) + ok_len), "invalid UTF-8 in key"};
                                return SimdDomStatus::Error;
                            }
                        }
                        key = RawSpan{hit == 0u ? 0u : static_cast<uint32_t>(p - base_in), static_cast<uint32_t>(hit), false};
                        p += hit + 2u;
                        if (*p == ' ') ++p;
                        goto maybe_record_shape;
                    }
                }
            }
            if (!scan_str_gpr.template operator()<32u>(key)) return SimdDomStatus::Error;
            if (p < end_in && *p == ':') [[likely]] {
                ++p;
                if (p < end_in && *p == ' ') ++p;
            } else {
                skip_ws();
                if (p >= end_in || *p != ':') [[unlikely]] {
                    err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                bom + static_cast<size_t>(p - base_in), "expected ':' after key"};
                    return SimdDomStatus::Error;
                }
                ++p;
                skip_ws();
            }

        maybe_record_shape:
            if (frame.recording) {
                const size_t wlen = static_cast<size_t>(p - member_wire_start);
                const size_t krel = static_cast<size_t>(key_chars_start - member_wire_start);
                if (!key.in_arena && frame.field_idx < 8u && wlen <= 32u && key.len <= 200u && member_wire_start < safe_end) {
                    DepthShape& sh = shapes[frame.shape_slot];
                    ShapeFieldPred& rec_fp = sh.fields[frame.field_idx];
                    record_wire_prefix(member_wire_start, static_cast<uint8_t>(wlen),
                                       static_cast<uint8_t>(krel), static_cast<uint8_t>(key.len), rec_fp);
                    const char peek_vc = (p < end_in) ? *p : '\0';
                    if (peek_vc == '"') {
                        rec_fp.kind_hint = NodeKind::String;
                    } else if (peek_vc == 't' || peek_vc == 'f') {
                        rec_fp.kind_hint = NodeKind::Bool;
                    } else if (peek_vc == '[') {
                        rec_fp.kind_hint = NodeKind::Array;
                    } else if (peek_vc == '{') {
                        rec_fp.kind_hint = NodeKind::Object;
                        rec_fp.sub_slot_or_len = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                    } else {
                        rec_fp.kind_hint = NodeKind::Int;
                    }
                    ++frame.field_idx;
                    sh.count = frame.field_idx;
                } else {
                    frame.recording = false;
                    shapes[frame.shape_slot].count = 0u;
                    shapes[frame.shape_slot].sealed = false;
                }
            }
        } else if (frame.closer == ']') {
            if (p < end_in && static_cast<uint8_t>(*p) <= 0x20u) skip_ws();
            if (depth_rem >= 2u) [[likely]] {
                const uint8_t arr_obj_slot = frame.shape_slot;
                DepthShape& sh = shapes[arr_obj_slot];
                if (sh.can_fast_exec) [[likely]] {
                    while (p < safe_end && *p == '{') {
                        const char* q = p + 1u;
                        if (!try_exec_predicted_object<BuildTape, true>(
                                q, base_in, safe_end, end_in, bom, validate_utf8, shapes, sh,
                                frame.container_idx, RawSpan{}, arena, out, tape_base)) [[unlikely]] {
                            break;
                        }
                        if (sh.miss_streak != 0u) [[unlikely]] sh.miss_streak = 0u;
                        p = q;
                        if (*p == ',') [[likely]] {
                            ++p;
                            if (*p == '\n') {
                                ++p;
                                while (p < safe_end && flexser::detail::load_u64_le(p) == 0x2020202020202020ULL) p += 8u;
                                while (*p == ' ') ++p;
                            } else if (*p == ' ') {
                                ++p;
                            }
                            continue;
                        }
                        goto slow_after_val;
                    }
                }
            }
            // General N-element 2D numeric sub-array fast loop (`[[x0, x1, ...], ...]`)
            // with guarded optimistic tuple-arity prediction (`frame.field_idx`).
            if (depth_rem > 0u) [[likely]] {
                uint32_t pred_arity = frame.field_idx;
                while (p < safe_end && *p == '[' && (p[1] == '-' || static_cast<uint8_t>(p[1] - '0') <= 9u)) {
                    const char* q = p + 1u;
                    TapeNode* const saved_sub = out;
                    uint32_t sub_idx = 0u;
                    if constexpr (BuildTape) {
                        sub_idx = static_cast<uint32_t>(out - tape_base);
                        *out++ = TapeNode::make_container(NodeKind::Array, frame.container_idx, 0u, 0u, sub_idx + 1u, false);
                    }
                    if (pred_arity > 0u) [[likely]] {
                        uint32_t rem = pred_arity - 1u;
                        bool fast_ok = true;
                        while (rem >= 2u) {
                            const uint32_t off0 = static_cast<uint32_t>(q - base_in);
                            uint32_t len0 = 0u; NodeKind k0 = NodeKind::Float;
                            if (!scan_float_safe_inline(q, len0, k0) || *q != ',') [[unlikely]] { fast_ok = false; break; }
                            ++q; q += (*q == ' ');
                            const uint32_t off1 = static_cast<uint32_t>(q - base_in);
                            uint32_t len1 = 0u; NodeKind k1 = NodeKind::Float;
                            if (!scan_float_safe_inline(q, len1, k1) || *q != ',') [[unlikely]] { fast_ok = false; break; }
                            ++q; q += (*q == ' ');
                            if constexpr (BuildTape) {
                                out[0] = TapeNode::make_fast_leaf(k0, sub_idx, 0u, 0u, off0, len0, false, false, false);
                                out[1] = TapeNode::make_fast_leaf(k1, sub_idx, 0u, 0u, off1, len1, false, false, false);
                                out += 2;
                            }
                            rem -= 2u;
                            if (q >= safe_end) [[unlikely]] { fast_ok = false; break; }
                        }
                        if (fast_ok && rem != 0u) {
                            const uint32_t off0 = static_cast<uint32_t>(q - base_in);
                            uint32_t len0 = 0u; NodeKind k0 = NodeKind::Float;
                            if (scan_float_safe_inline(q, len0, k0) && *q == ',') [[likely]] {
                                ++q; q += (*q == ' ');
                                if constexpr (BuildTape) {
                                    *out++ = TapeNode::make_fast_leaf(k0, sub_idx, 0u, 0u, off0, len0, false, false, false);
                                }
                            } else {
                                fast_ok = false;
                            }
                        }
                        if (fast_ok) [[likely]] {
                            const uint32_t off_last = static_cast<uint32_t>(q - base_in);
                            uint32_t len_last = 0u; NodeKind k_last = NodeKind::Float;
                            if (scan_float_safe_inline(q, len_last, k_last) && *q == ']') [[likely]] {
                                ++q;
                                if constexpr (BuildTape) {
                                    *out++ = TapeNode::make_fast_leaf(k_last, sub_idx, 0u, 0u, off_last, len_last, false, false, false);
                                    tape_base[sub_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                                }
                                p = q;
                                if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                                frame.field_idx = static_cast<uint8_t>(pred_arity);
                                goto after_val;
                            }
                        }
                        out = saved_sub;
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_container(NodeKind::Array, frame.container_idx, 0u, 0u, sub_idx + 1u, false);
                        }
                        q = p + 1u;
                        pred_arity = 0u;
                    }
                    bool sub_ok = true;
                    uint32_t cur_arity = 0u;
                    for (;;) {
                        if (q >= safe_end) { sub_ok = false; break; }
                        const uint32_t voff = static_cast<uint32_t>(q - base_in);
                        uint32_t nlen = 0u; NodeKind nk = NodeKind::Float;
                        if (!scan_float_safe_inline(q, nlen, nk)) { sub_ok = false; break; }
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_fast_leaf(nk, sub_idx, 0u, 0u, voff, nlen, false, false, false);
                        }
                        ++cur_arity;
                        if (*q == ',') [[likely]] { ++q; q += (*q == ' '); continue; }
                        if (*q == ']') [[likely]] { ++q; break; }
                        sub_ok = false; break;
                    }
                    if (!sub_ok) { out = saved_sub; break; }
                    if constexpr (BuildTape) tape_base[sub_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                    if (cur_arity > 0u && cur_arity <= 64u) pred_arity = cur_arity;
                    p = q;
                    if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                    frame.field_idx = static_cast<uint8_t>(pred_arity);
                    goto after_val;
                }
                frame.field_idx = static_cast<uint8_t>(pred_arity);
            }
        }

    parse_val:
        if (p >= end_in) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
            return SimdDomStatus::Error;
        }
        if (static_cast<uint8_t>(*p) <= 0x20u) {
            skip_ws();
            if (p >= end_in) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
                return SimdDomStatus::Error;
            }
        }
        {
            const char c = *p;
            if (c == '"') {
                ++p;
                RawSpan val{};
                if (!scan_str_gpr.template operator()<64u>(val)) return SimdDomStatus::Error;
                if (frame.recording && frame.field_idx > 0u) {
                    shapes[frame.shape_slot].fields[frame.field_idx - 1u].sub_slot_or_len =
                        val.in_arena ? 255u : (val.len <= 64u ? static_cast<uint8_t>(val.len) : 0u);
                }
                if constexpr (BuildTape) {
                    if (key.len <= TapeNode::kMaxFastKey && val.len <= TapeNode::kMaxFastVal) [[likely]] {
                        *out++ = TapeNode::make_fast_leaf(NodeKind::String, frame.container_idx,
                                                          key.off, key.len, val.off, val.len, false, key.in_arena, val.in_arena);
                    } else {
                        emit_leaf_node<true>(out, tape_base, overflows, NodeKind::String, frame.container_idx,
                                             key, val.off, val.len, val.in_arena, false);
                    }
                }
            } else if (static_cast<uint8_t>(c - '0') <= 9u || c == '-') {
                const uint32_t raw_off = static_cast<uint32_t>(p - base_in);
                uint32_t nlen = 0;
                NodeKind nk = NodeKind::Int;
                if (p < safe_end && scan_num_safe_inline(p, nlen, nk)) [[likely]] {
                    if (frame.recording && frame.field_idx > 0u) {
                        shapes[frame.shape_slot].fields[frame.field_idx - 1u].kind_hint = nk;
                    }
                    if constexpr (BuildTape) {
                        if (key.len <= TapeNode::kMaxFastKey) [[likely]] {
                            *out++ = TapeNode::make_fast_leaf(nk, frame.container_idx,
                                                              key.off, key.len, raw_off, nlen, false, key.in_arena, false);
                        } else {
                            emit_leaf_node<true>(out, tape_base, overflows, nk, frame.container_idx, key, raw_off, nlen, false, false);
                        }
                    }
                } else {
                    uint32_t noff = 0;
                    if (!scan_number_untyped(p, base_in, safe_end, end_in, bom, noff, nlen, nk, err))
                        return SimdDomStatus::Error;
                    emit_leaf_node<BuildTape>(out, tape_base, overflows, nk, frame.container_idx, key, noff, nlen, false, false);
                }
            } else if (c == '{' || c == '[') {
                if (depth_rem == 0u) [[unlikely]] {
                    err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in), "nesting exceeds max_depth"};
                    return SimdDomStatus::Error;
                }
                const bool is_obj = (c == '{');
                if (is_obj && frame.closer != ']' && depth_rem >= 2u) {
                    const uint8_t slot_peek = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                    DepthShape& sh_peek = shapes[slot_peek];
                    if (sh_peek.can_fast_exec) [[likely]] {
                        const char* q = p + 1u;
                        if (try_exec_predicted_object<BuildTape, true>(
                                q, base_in, safe_end, end_in, bom, validate_utf8, shapes, sh_peek,
                                frame.container_idx, key, arena, out, tape_base)) [[likely]] {
                            if (sh_peek.miss_streak != 0u) [[unlikely]] sh_peek.miss_streak = 0u;
                            p = q;
                            goto after_val;
                        }
                    }
                } else if (!is_obj && p < safe_end && key.len <= TapeNode::kMaxFastKey &&
                           (p[1] == '-' || static_cast<uint8_t>(p[1] - '0') <= 9u)) {
                    const char* q = p + 1u;
                    TapeNode* const saved_out = out;
                    uint32_t arr_idx = 0u;
                    if constexpr (BuildTape) {
                        arr_idx = static_cast<uint32_t>(out - tape_base);
                        *out++ = TapeNode::make_container(NodeKind::Array, frame.container_idx, key.off, key.len, arr_idx + 1u, key.in_arena);
                    }
                    bool ok_1d = true;
                    for (;;) {
                        if (q >= safe_end) { ok_1d = false; break; }
                        const uint32_t voff = static_cast<uint32_t>(q - base_in);
                        uint32_t nlen = 0u; NodeKind nk = NodeKind::Int;
                        if (!scan_num_safe_inline(q, nlen, nk)) { ok_1d = false; break; }
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_fast_leaf(nk, arr_idx, 0u, 0u, voff, nlen, false, false, false);
                        }
                        if (*q == ',') { ++q; q += (*q == ' '); continue; }
                        if (*q == ']') { ++q; break; }
                        ok_1d = false; break;
                    }
                    if (ok_1d) [[likely]] {
                        if constexpr (BuildTape) tape_base[arr_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                        frame.has_nested = true;
                        p = q;
                        goto after_val;
                    }
                    out = saved_out;
                }
                frame.has_nested = true;
                if (!is_obj) frame.has_complex_nested = true;
                --depth_rem;
                ++p;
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
                } else if (is_obj) {
                    const uint8_t slot = (frame.closer == ']')
                        ? frame.shape_slot
                        : static_cast<uint8_t>(((max_depth - depth_rem) * 3u + (key.len & 3u)) & 15u);
                    const DepthShape& sh = shapes[slot];
                    if (sh.sealed) [[likely]] {
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, '}', slot, 0u, false, true, false, false};
                        continue;
                    }
                    member_wire_start = p;
                    skip_ws();
                    if (p < end_in && *p == '}') {
                        ++p;
                        ++depth_rem;
                    } else if (sh.miss_streak <= 4u) {
                        shapes[slot].count = 0u;
                        shapes[slot].close_len = 0u;
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, '}', slot, 0u, true, false, false, false};
                        continue;
                    } else {
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, '}', slot, 0u, false, false, false, false};
                        continue;
                    }
                } else {
                    skip_ws();
                    if (p < end_in && *p == ']') {
                        ++p;
                        ++depth_rem;
                    } else {
                        const uint8_t arr_child_slot = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, ']', arr_child_slot, 0u, false, false, false, false};
                        continue;
                    }
                }
            } else if (c == 't' || c == 'f') {
                const bool is_t = (c == 't');
                if (p < safe_end) [[likely]] {
                    const uint64_t w = flexser::detail::load_u64_le(p);
                    const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
                    const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
                    const size_t adv = is_t ? 4u : 5u;
                    if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::kDefaultStopLut[static_cast<uint8_t>(p[adv])]) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "invalid boolean literal"};
                        return SimdDomStatus::Error;
                    }
                    p += adv;
                    if constexpr (BuildTape) {
                        if (key.len <= TapeNode::kMaxFastKey) [[likely]] {
                            *out++ = TapeNode::make_fast_leaf(NodeKind::Bool, frame.container_idx, key.off, key.len, 0u, 0u, is_t, key.in_arena, false);
                        } else {
                            emit_leaf_node<true>(out, tape_base, overflows, NodeKind::Bool, frame.container_idx, key, 0u, 0u, false, is_t);
                        }
                    }
                } else {
                    if (!scan_literal_untyped<BuildTape>(p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                        return SimdDomStatus::Error;
                }
            } else if (c == 'n') {
                if (!scan_literal_untyped<BuildTape>(p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                    return SimdDomStatus::Error;
            } else {
                if (validate_utf8 && static_cast<uint8_t>(c) >= 0x80u) return SimdDomStatus::FallbackScalar;
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "unexpected character in value"};
                return SimdDomStatus::Error;
            }
        }

    after_val:
        if (frame.closer == '}' && frame.predicting && p < safe_end) [[likely]] {
            const DepthShape& sh = shapes[frame.shape_slot];
            if (frame.field_idx < sh.count) [[likely]] {
                continue;
            }
            if (sh.close_len > 0u) [[likely]] {
                const uint64_t diff = flexser::detail::load_u64_le(p) ^ sh.close_w;
                const bool closed = (sh.close_len == 8u) ? (diff == 0ULL) : ((diff << ((8u - sh.close_len) * 8u)) == 0ULL);
                if (closed) [[likely]] {
                    if (shapes[frame.shape_slot].miss_streak != 0u) [[unlikely]] {
                        shapes[frame.shape_slot].miss_streak = 0u;
                    }
                    p += sh.close_len;
                    ++depth_rem;
                    if constexpr (BuildTape) {
                        tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                    }
                    const bool child_not_leaf = frame.has_nested;
                    frame = stack.pop();
                    if (child_not_leaf) frame.has_complex_nested = true;
                    goto after_val;
                }
            }
            frame.predicting = false;
        }

    slow_after_val:
        while (frame.closer != '\0') {
            member_wire_start = p;
            if (p < end_in && *p == ',') [[likely]] {
                ++p;
                break;
            }
            if (p < end_in && *p == frame.closer) [[likely]] {
                if (frame.recording && frame.field_idx > 0u && member_wire_start < safe_end) {
                    DepthShape& sh = shapes[frame.shape_slot];
                    sh.close_w = flexser::detail::load_u64_le(member_wire_start);
                    sh.close_len = 1u;
                    sh.sealed = true;
                    sh.all_scalars = !frame.has_nested;
                    sh.can_fast_exec = !frame.has_complex_nested;
                }
                ++p;
                ++depth_rem;
                if constexpr (BuildTape) {
                    tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                }
                const bool child_not_leaf = frame.has_nested;
                frame = stack.pop();
                if (child_not_leaf) frame.has_complex_nested = true;
                if (frame.closer == '}' && frame.predicting) goto after_val;
                continue;
            }
            skip_ws();
            if (p < end_in && *p == ',') {
                ++p;
                break;
            }
            if (p < end_in && *p == frame.closer) {
                if (frame.recording && frame.field_idx > 0u && member_wire_start < safe_end) {
                    const size_t clen = static_cast<size_t>((p + 1u) - member_wire_start);
                    if (clen <= 8u) {
                        DepthShape& sh = shapes[frame.shape_slot];
                        sh.close_w = flexser::detail::load_u64_le(member_wire_start);
                        sh.close_len = static_cast<uint8_t>(clen);
                        sh.sealed = true;
                        sh.all_scalars = !frame.has_nested;
                        sh.can_fast_exec = !frame.has_complex_nested;
                    }
                }
                ++p;
                ++depth_rem;
                if constexpr (BuildTape) {
                    tape_base[frame.container_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
                }
                const bool child_not_leaf = frame.has_nested;
                frame = stack.pop();
                if (child_not_leaf) frame.has_complex_nested = true;
                if (frame.closer == '}' && frame.predicting) goto after_val;
                continue;
            }
            if (validate_utf8 && p < end_in && static_cast<uint8_t>(*p) >= 0x80u) return SimdDomStatus::FallbackScalar;
            err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        bom + static_cast<size_t>(p - base_in),
                        "expected ',' or closing delimiter in container"};
            return SimdDomStatus::Error;
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) [[unlikely]] {
                if (validate_utf8 && static_cast<uint8_t>(*p) >= 0x80u) return SimdDomStatus::FallbackScalar;
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                            "trailing tokens after root"};
                return SimdDomStatus::Error;
            }
            if constexpr (BuildTape) {
                tb->commit_raw_batch(out);
                tb->finish();
            }
            return SimdDomStatus::Ok;
        }
    }
}

} // namespace

bool skip_strict_brace_subtree(dsl::TextCursor& cur, Error& err) noexcept {
    flexser::detail::SmallStack<char, 64> stack;
    char closer = '\0';
    for (;;) {
        if (closer == '}') {
            cur.skip_ws();
            if (!cur.consume_if('"')) {
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected quoted key during skip");
            }
            dialect::ValidateSink vs{};
            if (!dsl::scan_quoted(cur, vs, err)) return false;
            cur.skip_ws();
            if (!cur.consume_if(':')) {
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ':' during skip");
            }
        }
        cur.skip_ws();
        if (cur.eof()) return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF during skip");
        const char c = cur.peek_unchecked();
        if (c == '{' || c == '[') {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const char cc = (c == '{') ? '}' : ']';
            cur.skip_ws();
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
            if (!dsl::scan_quoted(cur, vs, err)) return false;
        } else if (c == 't') {
            const size_t off = cur.offset();
            if (!cur.match_advance<4u>("true") ||
                (!cur.eof() && !dsl::kDefaultStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid literal"};
                return false;
            }
        } else if (c == 'f') {
            const size_t off = cur.offset();
            if (!cur.match_advance<5u>("false") ||
                (!cur.eof() && !dsl::kDefaultStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid literal"};
                return false;
            }
        } else if (c == 'n') {
            const size_t off = cur.offset();
            if (!cur.match_advance<4u>("null") ||
                (!cur.eof() && !dsl::kDefaultStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) {
                err = Error{ErrorCode::InvalidSyntax, off, "invalid literal"};
                return false;
            }
        } else if (c == '-' || static_cast<uint8_t>(c - '0') <= 9u) {
            dialect::ValidateSink vs{};
            if (!dsl::scan_number(cur, vs, err)) return false;
        } else {
            return cur.fail(err, ErrorCode::InvalidSyntax, "invalid token during skip");
        }

        while (closer != '\0') {
            cur.skip_ws();
            if (cur.consume_if(',')) break;
            if (cur.consume_if(closer)) {
                cur.leave_depth();
                closer = stack.pop();
                continue;
            }
            return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            "expected ',' or closing delimiter during skip");
        }
        if (closer == '\0') return true;
    }
}

Result<void> validate_strict_brace(std::string_view raw_input, BraceParseOptions opts) noexcept {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    if (input.size() >= 128u) [[likely]] {
        const auto st = run_brace_simd_dom<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err);
        if (st == SimdDomStatus::Ok) return {};
        if (st == SimdDomStatus::Error) return err;
    }
    if (!run_brace_untyped_scalar<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err)) return err;
    return {};
}

Result<void> parse_strict_brace_dom(
    Document& doc, std::string_view raw_input, BraceParseOptions opts, Format fmt) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    if (input.size() >= 128u) [[likely]] {
        TapeBuilder tb(doc, fmt, input.data(), input.size(), (input.size() / 2u) + 16u);
        const auto st = run_brace_simd_dom<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb, err);
        if (st == SimdDomStatus::Ok) return {};
        if (st == SimdDomStatus::Error) return err;
    }
    TapeBuilder tb_fallback(doc, fmt, input.data(), input.size(), (input.size() / 2u) + 16u);
    if (!run_brace_untyped_scalar<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb_fallback, err)) return err;
    return {};
}

} // namespace flexser::core::brace_detail
