// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "../core/simd_hwy_internal.hpp"

#include <flexser/core/escape.hpp>
#include <flexser/core/small_stack.hpp>
#include <flexser/core/utf8_dfa.hpp>
#include <flexser/formats/json.hpp>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include <bit>
#include <cstdint>
#include <cstring>

namespace flexser::json {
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

[[nodiscard]] FLEXSER_AINLINE bool scan_number_fast(
    const char*& __restrict p, const char* const base_in,
    const char* const safe_end, const char* const end_in, size_t bom,
    uint32_t& out_off, uint32_t& out_len, NodeKind& out_kind, Error& err) noexcept {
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
        if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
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
}

template <bool BuildTape>
[[nodiscard]] FLEXSER_AINLINE bool scan_literal_fast(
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
        if (!ok || (p + 4u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON true literal"};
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
        if (!ok || (p + 5u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[5])])) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON false literal"};
            return false;
        }
        p += 5u;
        emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Bool, parent_idx, key, 0u, 0u, false, false);
        return true;
    }
    const bool ok = (p < safe_end) ? (flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le("null"))
                                   : (static_cast<size_t>(end_in - p) >= 4u && std::memcmp(p, "null", 4u) == 0);
    if (!ok || (p + 4u < end_in && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[4])])) [[unlikely]] {
        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid JSON null literal"};
        return false;
    }
    p += 4u;
    emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Null, parent_idx, key, 0u, 0u, false, false);
    return true;
}

template <bool BuildTape>
[[nodiscard]] bool run_json_untyped_scalar(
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
        while (p < end_in && dsl::detail::is_json_ws(*p)) ++p;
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
        const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
            s_start, s_start, end_in, validate_utf8, false, BuildTape,
            arena, nullptr, aoff, out_data, out_len, escaped, after_q, eoff, base_in);
        if (ec != ErrorCode::Ok) {
            err = Error{ec, bom + eoff, "invalid JSON string"};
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
                err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            bom + static_cast<size_t>(p - base_in), "expected quoted key in JSON object"};
                return false;
            }
            ++p;
            if (!scan_str(key)) return false;
            skip_ws();
            if (p >= end_in || *p != ':') {
                err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            bom + static_cast<size_t>(p - base_in), "expected ':' after JSON key"};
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
            emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::String, frame.container_idx, key, val.off, val.len, val.in_arena, false);
        } else if (static_cast<uint8_t>(c - '0') <= 9u || c == '-') {
            uint32_t noff = 0, nlen = 0;
            NodeKind nkind = NodeKind::Int;
            if (!scan_number_fast(p, base_in, safe_end, end_in, bom, noff, nlen, nkind, err)) return false;
            emit_leaf_node<BuildTape>(out, tape_base, overflows, nkind, frame.container_idx, key, noff, nlen, false, false);
        } else if (c == '{' || c == '[') {
            if (depth_rem == 0u) {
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
            if (!scan_literal_fast<BuildTape>(p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                return false;
        } else {
            err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                        "unexpected character in JSON value"};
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
            err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        bom + static_cast<size_t>(p - base_in),
                        "expected ',' or closing delimiter in JSON container"};
            return false;
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) {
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

enum class SimdDomStatus : uint8_t {
    Ok = 0,
    Error = 1,
    FallbackScalar = 2,
};

struct ShapeFieldPred {
    uint64_t w0 = 0;
    uint64_t mask0 = 0;
    uint64_t w_tail = 0;
    uint64_t mask_tail = 0;
    uint64_t w1 = 0;
    uint64_t w2 = 0;
    uint8_t tail_off = 0;
    uint8_t wire_len = 0;
    uint8_t key_rel = 0;
    uint8_t key_len = 0;
    uint8_t val_len_hint = 0;
    NodeKind kind_hint = NodeKind::Null;
};

struct DepthShape {
    ShapeFieldPred fields[8]{};
    uint64_t close_w = 0;
    uint8_t count = 0;
    uint8_t close_len = 0;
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

[[nodiscard]] FLEXSER_AINLINE bool match_wire24_safe(
    const char* p, const ShapeFieldPred& fp) noexcept {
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

FLEXSER_AINLINE void record_wire24_safe(
    const char* prefix_p, uint8_t wlen, uint8_t krel, uint8_t klen, ShapeFieldPred& fp) noexcept {
    fp.w0 = flexser::detail::load_u64_le(prefix_p);
    if (wlen <= 8u) {
        fp.mask0 = (wlen == 8u) ? ~0ULL : ((1ULL << (wlen * 8u)) - 1ULL);
        fp.tail_off = 0u;
        fp.w_tail = 0ULL;
        fp.mask_tail = 0ULL;
    } else {
        fp.mask0 = ~0ULL;
        fp.tail_off = static_cast<uint8_t>(wlen - 8u);
        fp.w_tail = flexser::detail::load_u64_le(prefix_p + fp.tail_off);
        fp.mask_tail = ~0ULL;
        if (wlen > 16u) fp.w1 = flexser::detail::load_u64_le(prefix_p + 8u);
        if (wlen > 24u) fp.w2 = flexser::detail::load_u64_le(prefix_p + 16u);
    }
    fp.wire_len = wlen;
    fp.key_rel = krel;
    fp.key_len = klen;
    fp.val_len_hint = 0u;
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
    if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[ilen])]) [[unlikely]] return false;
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
        if (dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
        return false;
    }
    if (dsl::detail::kJsonStopLut[static_cast<uint8_t>(nc)]) {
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
    if (dsl::detail::kJsonStopLut[static_cast<uint8_t>(nc)]) [[likely]] {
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
        if (dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
    }
    return false;
}

template <bool BuildTape>
[[nodiscard]] __attribute__((noinline)) bool unescape_json_to_arena_fast(
    const char* s_start, const char* first_bs, const char* end_in, const char* base_in,
    size_t bom, bool validate_utf8, StringArena* __restrict arena, RawSpan& span, const char*& out_after_q, Error& err) {
    // [s_start, first_bs) was ALREADY UTF-8 validated by caller!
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
                if (p + 1 >= end_in) [[unlikely]] { err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed JSON string"}; return false; }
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
                        err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid JSON escape"};
                        return false;
                    }
                    p += rel;
                    wpos = static_cast<size_t>(up - dst);
                } else [[unlikely]] {
                    err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid JSON escape"};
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
                err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed JSON string"};
                return false;
            a_hit:
                if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "control char in JSON string"};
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
        }
    }
    uint32_t aoff = 0u;
    const char* out_data = nullptr;
    size_t out_len = 0, eoff = 0;
    bool escaped = false;
    const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
        s_start, first_bs, end_in, validate_utf8, false, BuildTape, arena, nullptr, aoff, out_data, out_len, escaped, out_after_q, eoff, base_in);
    if (ec != ErrorCode::Ok) [[unlikely]] {
        err = Error{ec, bom + eoff, "invalid JSON string"};
        return false;
    }
    if constexpr (BuildTape) span = RawSpan{aoff, static_cast<uint32_t>(out_len), true};
    return true;
}

template <bool BuildTape>
[[nodiscard]] FLEXSER_AINLINE bool try_exec_leaf_object(
    const char*& __restrict p, const char* const base_in, const char* const safe_end,
    bool validate_utf8, const DepthShape& sh, uint32_t parent_idx, uint32_t obj_koff, uint8_t obj_klen,
    TapeNode*& __restrict out, TapeNode* const tape_base) noexcept {
    if (p >= safe_end) [[unlikely]] return false;
    const char* q = p;
    TapeNode* const saved_out = out;
    uint32_t obj_idx = 0u;
    if constexpr (BuildTape) {
        obj_idx = static_cast<uint32_t>(out - tape_base);
        *out++ = TapeNode::make_container(NodeKind::Object, parent_idx, obj_koff, obj_klen, obj_idx + 1u + sh.count, false);
    }
    for (uint8_t fi = 0u; fi < sh.count; ++fi) {
        const ShapeFieldPred& fp = sh.fields[fi];
        if (q >= safe_end || !match_wire24_safe(q, fp)) [[unlikely]] { out = saved_out; return false; }
        const uint32_t koff = fp.key_len == 0u ? 0u : static_cast<uint32_t>((q - base_in) + fp.key_rel);
        q += fp.wire_len;
        const char vc = *q;
        if (fp.kind_hint == NodeKind::Int) {
            const uint32_t voff = static_cast<uint32_t>(q - base_in);
            uint32_t nlen = 0u;
            if (!scan_int_safe_inline(q, nlen)) [[unlikely]] {
                NodeKind nk = NodeKind::Float;
                if (!scan_float_safe_inline(q, nlen, nk)) [[unlikely]] { out = saved_out; return false; }
                if constexpr (BuildTape) *out++ = TapeNode::make_fast_leaf(nk, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
            } else {
                if constexpr (BuildTape) *out++ = TapeNode::make_fast_leaf(NodeKind::Int, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
            }
        } else if (fp.kind_hint == NodeKind::String) {
            if (vc != '"' || q >= safe_end) [[unlikely]] { out = saved_out; return false; }
            ++q;
            const char* const s0 = q;
            const uint32_t voff = static_cast<uint32_t>(s0 - base_in);
            uint64_t hi_acc = 0ULL;
            bool found_q = false;
            for (size_t off = 0; off < 64u; off += 8u) {
                const uint64_t w = flexser::detail::load_u64_le(s0 + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { if (validate_utf8) hi_acc |= w; continue; }
                const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (validate_utf8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
                const size_t hit = off + in_w;
                if (s0[hit] != '"') [[unlikely]] { out = saved_out; return false; }
                if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] { out = saved_out; return false; }
                }
                if constexpr (BuildTape) {
                    *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                      hit == 0u ? 0u : voff, static_cast<uint32_t>(hit), false, false, false);
                }
                q = s0 + hit + 1u;
                found_q = true;
                break;
            }
            if (!found_q) [[unlikely]] { out = saved_out; return false; }
        } else if (fp.kind_hint == NodeKind::Float) {
            const uint32_t voff = static_cast<uint32_t>(q - base_in);
            uint32_t nlen = 0u; NodeKind nk = NodeKind::Float;
            if (!scan_float_safe_inline(q, nlen, nk)) [[unlikely]] { out = saved_out; return false; }
            if constexpr (BuildTape) *out++ = TapeNode::make_fast_leaf(nk, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
        } else {
            if (vc != 't' && vc != 'f') [[unlikely]] { out = saved_out; return false; }
            const bool is_t = (vc == 't');
            const uint64_t w = flexser::detail::load_u64_le(q);
            const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
            const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
            const size_t adv = is_t ? 4u : 5u;
            if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[adv])]) [[unlikely]] { out = saved_out; return false; }
            q += adv;
            if constexpr (BuildTape) *out++ = TapeNode::make_fast_leaf(NodeKind::Bool, obj_idx, koff, fp.key_len, 0u, 0u, is_t, false, false);
        }
    }
    if (q >= safe_end) [[unlikely]] { out = saved_out; return false; }
    const uint64_t cdiff = flexser::detail::load_u64_le(q) ^ sh.close_w;
    const bool closed = (sh.close_len == 8u) ? (cdiff == 0ULL) : ((cdiff << ((8u - sh.close_len) * 8u)) == 0ULL);
    if (!closed) [[unlikely]] { out = saved_out; return false; }
    if constexpr (BuildTape) tape_base[obj_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    p = q + sh.close_len;
    return true;
}

template <bool BuildTape>
[[nodiscard]] FLEXSER_AINLINE bool try_exec_flat_object(
    const char*& __restrict p, const char* const base_in, const char* const safe_end, const char* const end_in,
    size_t bom, bool validate_utf8, const DepthShape* const all_shapes, const DepthShape& sh, uint32_t parent_idx, const RawSpan& obj_key,
    StringArena* __restrict arena, TapeNode*& __restrict out, TapeNode* const tape_base) {
    if (p >= safe_end || obj_key.len > TapeNode::kMaxFastKey) [[unlikely]] return false;
    const char* q = p; // right after '{'
    TapeNode* const saved_out = out;
    const size_t saved_arena_sz = (BuildTape && arena) ? arena->size() : 0u;
    uint32_t obj_idx = 0u;
    if constexpr (BuildTape) {
        obj_idx = static_cast<uint32_t>(out - tape_base);
        *out++ = TapeNode::make_container(NodeKind::Object, parent_idx, obj_key.off, obj_key.len,
                                          obj_idx + 1u + sh.count, obj_key.in_arena);
    }

    auto step_field = [&](const ShapeFieldPred& fp) __attribute__((always_inline)) -> bool {
        if (q >= safe_end || !match_wire24_safe(q, fp)) [[unlikely]] return false;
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
            if (fp.val_len_hint == 255u) {
                if constexpr (BuildTape) {
                    uint32_t aoff = 0u;
                    char* const dst = arena->alloc_raw(512u, aoff);
                    size_t wpos = 0u;
                    uint64_t hi_esc = 0ULL;
                    const char* sp = s0;
                    for (;;) {
                        while (sp <= safe_end && wpos <= 480u) {
                            const uint64_t w0 = flexser::detail::load_u64_le(sp);
                            const uint64_t w1 = flexser::detail::load_u64_le(sp + 8u);
                            std::memcpy(dst + wpos, &w0, 8u);
                            std::memcpy(dst + wpos + 8u, &w1, 8u);
                            const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                            if (m0 != 0ULL) {
                                const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                                if (validate_utf8 && hit > 0u) hi_esc |= (w0 << ((8u - hit) * 8u));
                                sp += hit; wpos += hit; goto esc1_hit;
                            }
                            if (validate_utf8) hi_esc |= w0;
                            const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
                            if (m1 != 0ULL) {
                                const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                                if (validate_utf8 && hit > 0u) hi_esc |= (w1 << ((8u - hit) * 8u));
                                sp += 8u + hit; wpos += 8u + hit; goto esc1_hit;
                            }
                            if (validate_utf8) hi_esc |= w1;
                            sp += 16u; wpos += 16u;
                        }
                        break;
                    esc1_hit:
                        const uint8_t hc = static_cast<uint8_t>(*sp);
                        if (hc == uint8_t('"')) [[likely]] {
                            if (validate_utf8 && (hi_esc & 0x8080808080808080ULL) != 0ULL) {
                                if (!simd::is_valid_utf8_l1(dst, wpos)) [[unlikely]] { arena->commit_used(aoff, 0u); return false; }
                            }
                            arena->commit_used(aoff, wpos);
                            *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                              aoff, static_cast<uint32_t>(wpos), false, false, true);
                            q = sp + 1u;
                            return true;
                        }
                        if (hc != 0x5Cu || sp + 1 >= end_in || wpos >= 496u) break;
                        ++sp;
                        const uint8_t esc = static_cast<uint8_t>(*sp++);
                        const char simple = escape::detail::kStandardBackslashLut[esc];
                        if (simple != 0) [[likely]] {
                            dst[wpos++] = simple;
                            continue;
                        }
                        if (esc == 'u') {
                            char* up = dst + wpos;
                            size_t rel = 0;
                            if (!escape::detail::decode_u16_escape(sp, static_cast<size_t>(end_in - sp), rel, up)) { arena->commit_used(aoff, 0u); return false; }
                            sp += rel;
                            wpos = static_cast<size_t>(up - dst);
                            continue;
                        }
                        arena->commit_used(aoff, 0u);
                        return false;
                    }
                    arena->commit_used(aoff, 0u);
                }
            }
            if (fp.val_len_hint >= 8u && fp.val_len_hint <= 16u && s0[fp.val_len_hint] == '"') [[likely]] {
                const uint64_t w0 = flexser::detail::load_u64_le(s0);
                const uint64_t wt = flexser::detail::load_u64_le(s0 + fp.val_len_hint - 8u);
                const uint64_t mh = validate_utf8
                    ? (simd::quote_bs_ctrl_hi_mask_u64<'"'>(w0) | simd::quote_bs_ctrl_hi_mask_u64<'"'>(wt))
                    : (simd::quote_bs_ctrl_mask_u64<'"'>(w0) | simd::quote_bs_ctrl_mask_u64<'"'>(wt));
                if (mh == 0ULL) [[likely]] {
                    if constexpr (BuildTape) {
                        *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                          voff, fp.val_len_hint, false, false, false);
                    }
                    q = s0 + fp.val_len_hint + 1u;
                    return true;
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
                                                          hit == 0u ? 0u : voff, static_cast<uint32_t>(hit), false, false, false);
                    }
                    q = s0 + hit + 1u;
                    return true;
                }
                if (ch == 0x5C) {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                    }
                    RawSpan esc_sp{};
                    const char* after_q = nullptr;
                    Error dummy_err{};
                    if (!unescape_json_to_arena_fast<BuildTape>(s0, s0 + hit, end_in, base_in, bom, validate_utf8, arena, esc_sp, after_q, dummy_err)) [[unlikely]]
                        return false;
                    if (BuildTape && esc_sp.len > TapeNode::kMaxFastVal) [[unlikely]] return false;
                    if constexpr (BuildTape) {
                        *out++ = TapeNode::make_fast_leaf(NodeKind::String, obj_idx, koff, fp.key_len,
                                                          esc_sp.off, esc_sp.len, false, false, true);
                    }
                    q = after_q;
                    return true;
                }
                return false;
            }
            return false;
        }
        if (fp.kind_hint == NodeKind::Object) {
            if (vc != '{') [[unlikely]] return false;
            const DepthShape& sub_sh = all_shapes[fp.val_len_hint & 15u];
            if (!sub_sh.all_scalars) [[unlikely]] return false;
            const char* sub_q = q + 1u;
            if (!try_exec_leaf_object<BuildTape>(sub_q, base_in, safe_end, validate_utf8, sub_sh, obj_idx, koff, fp.key_len, out, tape_base)) [[unlikely]]
                return false;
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
        if (vc != 't' && vc != 'f') [[unlikely]] return false;
        const bool is_t = (vc == 't');
        const uint64_t w = flexser::detail::load_u64_le(q);
        const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
        const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
        const size_t adv = is_t ? 4u : 5u;
        if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[adv])]) [[unlikely]]
            return false;
        q += adv;
        if constexpr (BuildTape) {
            *out++ = TapeNode::make_fast_leaf(NodeKind::Bool, obj_idx, koff, fp.key_len, 0u, 0u, is_t, false, false);
        }
        return true;
    };

    bool ok = true;
    if (sh.count == 4u) [[likely]] {
        ok = step_field(sh.fields[0]) && step_field(sh.fields[1]) &&
             step_field(sh.fields[2]) && step_field(sh.fields[3]);
    } else if (sh.count == 6u) {
        ok = step_field(sh.fields[0]) && step_field(sh.fields[1]) &&
             step_field(sh.fields[2]) && step_field(sh.fields[3]) &&
             step_field(sh.fields[4]) && step_field(sh.fields[5]);
    } else if (sh.count == 5u) {
        ok = step_field(sh.fields[0]) && step_field(sh.fields[1]) &&
             step_field(sh.fields[2]) && step_field(sh.fields[3]) && step_field(sh.fields[4]);
    } else if (sh.count == 2u) {
        ok = step_field(sh.fields[0]) && step_field(sh.fields[1]);
    } else {
        for (uint8_t fi = 0u; fi < sh.count; ++fi) {
            if (!step_field(sh.fields[fi])) { ok = false; break; }
        }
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
[[nodiscard]] SimdDomStatus run_json_simd_dom(
    std::string_view input, size_t bom, uint32_t max_depth, bool validate_utf8,
    TapeBuilder* __restrict tb, Error& err) {
    const char* __restrict p = input.data();
    const char* const base_in = p;
    const size_t len = input.size();
    const char* const end_in = p + len;
    const char* const safe_end = (len >= 64u) ? (end_in - 64u) : base_in;
    uint32_t depth_rem = max_depth;

    // Zero-branch hi_acc + L1 register UTF-8 validation (0 extra whole-document pass!)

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
            if (!dsl::detail::is_json_ws(*p)) return;
            ++p;
            if (static_cast<uint8_t>(*p) > 0x20u) return;
            while (p < safe_end && flexser::detail::load_u64_le(p) == 0x2020202020202020ULL) p += 8u;
            if (p < safe_end && flexser::detail::load_u32_le(p) == 0x20202020u) p += 4u;
            while (p < end_in && dsl::detail::is_json_ws(*p)) ++p;
            return;
        }
        while (p < end_in && dsl::detail::is_json_ws(*p)) ++p;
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
                            err = Error{ErrorCode::InvalidUtf8, bom + raw_off + ok_len, "invalid UTF-8 in JSON string"};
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
                    err = Error{ErrorCode::InvalidSyntax, bom + raw_off + hit, "unescaped control char in JSON string"};
                    return false;
                }
                if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(s_start, hit)) [[unlikely]] {
                        const size_t ok_len = utf8::valid_up_to(std::string_view(s_start, hit));
                        err = Error{ErrorCode::InvalidUtf8, bom + raw_off + ok_len, "invalid UTF-8 in JSON string"};
                        return false;
                    }
                }
                const char* after_q = nullptr;
                if (!unescape_json_to_arena_fast<BuildTape>(s_start, s_start + hit, end_in, base_in, bom, validate_utf8, arena, span, after_q, err))
                    return false;
                p = after_q;
                return true;
            }
            resume = s_start + InlineBytes;
        }
        uint32_t aoff = 0;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
            s_start, resume, end_in, validate_utf8, (hi_acc & 0x8080808080808080ULL) != 0ULL, BuildTape,
            arena, nullptr, aoff, out_data, out_len, escaped, after_q, eoff, base_in);
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, bom + eoff, "invalid JSON string"};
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
                const DepthShape& sh = shapes[frame.shape_slot];
                if (frame.field_idx < sh.count) [[likely]] {
                    const ShapeFieldPred& fp = sh.fields[frame.field_idx];
                    if (match_wire24_safe(p, fp)) [[likely]] {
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
                if (frame.field_idx > 0u) goto slow_after_val;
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
                shapes[frame.shape_slot].count = 0u;
                shapes[frame.shape_slot].close_len = 0u;
                shapes[frame.shape_slot].sealed = false;
                shapes[frame.shape_slot].all_scalars = false;
                shapes[frame.shape_slot].can_fast_exec = false;
                frame.recording = true;
            }

            if (p >= end_in || *p != '"') {
                skip_ws();
                if (p >= end_in || *p != '"') [[unlikely]] {
                    err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                bom + static_cast<size_t>(p - base_in), "expected quoted key in JSON object"};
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
                                err = Error{ErrorCode::InvalidUtf8, bom + static_cast<size_t>((p - base_in) + ok_len), "invalid UTF-8 in JSON key"};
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
                                bom + static_cast<size_t>(p - base_in), "expected ':' after JSON key"};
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
                    record_wire24_safe(member_wire_start, static_cast<uint8_t>(wlen),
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
                        rec_fp.val_len_hint = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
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
            if (depth_rem > 0u) [[likely]] {
                const uint8_t arr_obj_slot = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u) & 15u);
                DepthShape& sh = shapes[arr_obj_slot];
                if (sh.can_fast_exec) [[likely]] {
                    while (p < safe_end && *p == '{') {
                        const char* q = p + 1u;
                        if (!try_exec_flat_object<BuildTape>(q, base_in, safe_end, end_in, bom, validate_utf8, shapes, sh, frame.container_idx, RawSpan{}, arena, out, tape_base))
                            break;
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
            while (p < safe_end && *p == '[' && (p[1] == '-' || static_cast<uint8_t>(p[1] - '0') <= 9u)) {
                if (depth_rem == 0u) [[unlikely]] {
                    err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in), "JSON nesting exceeds max_depth"};
                    return SimdDomStatus::Error;
                }
                const char* q = p + 1u;
                const uint32_t off0 = static_cast<uint32_t>(q - base_in);
                uint32_t len0 = 0; NodeKind k0 = NodeKind::Float;
                if (!scan_float_safe_inline(q, len0, k0) || *q != ',') break;
                ++q;
                const uint32_t off1 = static_cast<uint32_t>(q - base_in);
                uint32_t len1 = 0; NodeKind k1 = NodeKind::Float;
                if (!scan_float_safe_inline(q, len1, k1) || *q != ']') break;
                ++q;
                if constexpr (BuildTape) {
                    const auto sub_idx = static_cast<uint32_t>(out - tape_base);
                    out[0] = TapeNode::make_container(NodeKind::Array, frame.container_idx, 0u, 0u, sub_idx + 3u, false);
                    out[1] = TapeNode::make_fast_leaf(k0, sub_idx, 0u, 0u, off0, len0, false, false, false);
                    out[2] = TapeNode::make_fast_leaf(k1, sub_idx, 0u, 0u, off1, len1, false, false, false);
                    out += 3;
                }
                p = q;
                if (*p == ',') [[likely]] { ++p; continue; }
                goto after_val;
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
                const char* const sv_start = p;
                if (!scan_str_gpr.template operator()<64u>(val)) return SimdDomStatus::Error;
                if (frame.recording && frame.field_idx > 0u) {
                    if (val.in_arena) {
                        shapes[frame.shape_slot].fields[frame.field_idx - 1u].val_len_hint = 255u;
                    } else {
                        const size_t raw_slen = static_cast<size_t>((p - 1u) - sv_start);
                        if (raw_slen >= 8u && raw_slen <= 16u) {
                            shapes[frame.shape_slot].fields[frame.field_idx - 1u].val_len_hint = static_cast<uint8_t>(raw_slen);
                        }
                    }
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
                    if (!scan_number_fast(p, base_in, safe_end, end_in, bom, noff, nlen, nk, err))
                        return SimdDomStatus::Error;
                    emit_leaf_node<BuildTape>(out, tape_base, overflows, nk, frame.container_idx, key, noff, nlen, false, false);
                }
            } else if (c == '{' || c == '[') {
                if (depth_rem == 0u) [[unlikely]] {
                    err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in), "JSON nesting exceeds max_depth"};
                    return SimdDomStatus::Error;
                }
                const bool is_obj = (c == '{');
                if (is_obj) {
                    const uint8_t slot_peek = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                    const DepthShape& sh_peek = shapes[slot_peek];
                    if (sh_peek.can_fast_exec) [[likely]] {
                        const char* q = p + 1u;
                        if (try_exec_flat_object<BuildTape>(q, base_in, safe_end, end_in, bom, validate_utf8, shapes, sh_peek, frame.container_idx, key, arena, out, tape_base)) [[likely]] {
                            p = q;
                            goto after_val;
                        }
                    }
                } else if (p < safe_end && key.len <= TapeNode::kMaxFastKey && (p[1] == '-' || static_cast<uint8_t>(p[1] - '0') <= 9u)) {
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
                    const uint8_t slot = static_cast<uint8_t>(((max_depth - depth_rem) * 3u + (key.len & 3u)) & 15u);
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
                    } else {
                        shapes[slot].count = 0u;
                        shapes[slot].close_len = 0u;
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, '}', slot, 0u, true, false, false, false};
                        continue;
                    }
                } else {
                    skip_ws();
                    if (p < end_in && *p == ']') {
                        ++p;
                        ++depth_rem;
                    } else {
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, ']', 0u, 0u, false, false, false, false};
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
                    if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[adv])]) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "invalid JSON boolean literal"};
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
                    if (!scan_literal_fast<BuildTape>(p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                        return SimdDomStatus::Error;
                }
            } else if (c == 'n') {
                if (!scan_literal_fast<BuildTape>(p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err))
                    return SimdDomStatus::Error;
            } else {
                if (validate_utf8 && static_cast<uint8_t>(c) >= 0x80u) return SimdDomStatus::FallbackScalar;
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "unexpected character in JSON value"};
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
            err = Error{p >= end_in ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        bom + static_cast<size_t>(p - base_in),
                        "expected ',' or closing delimiter in JSON container"};
            return SimdDomStatus::Error;
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) [[unlikely]] {
                if (validate_utf8 && static_cast<uint8_t>(*p) >= 0x80u) return SimdDomStatus::FallbackScalar;
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in),
                            "trailing tokens after JSON root"};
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

void write_dom_node_general_json(flexser::detail::ByteSink& sink, Node n) {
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

FLEXSER_AINLINE void copy_slice_fast(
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
    flexser::detail::SmallStack<char, 64> stack;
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
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    if (input.size() >= 128u) [[likely]] {
        const auto st = run_json_simd_dom<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err);
        if (st == SimdDomStatus::Ok) return {};
        if (st == SimdDomStatus::Error) return err;
    }
    if (!run_json_untyped_scalar<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err)) return err;
    return {};
}

Result<void> parse_dom_compiled(Document& doc, std::string_view raw_input, ParseOptions opts) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    if (input.size() >= 128u) [[likely]] {
        TapeBuilder tb(doc, Format::Json, input.data(), input.size(), (input.size() / 2u) + 16u);
        const auto st = run_json_simd_dom<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb, err);
        if (st == SimdDomStatus::Ok) return {};
        if (st == SimdDomStatus::Error) return err;
    }
    TapeBuilder tb_fallback(doc, Format::Json, input.data(), input.size(), (input.size() / 2u) + 16u);
    if (!run_json_untyped_scalar<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb_fallback, err)) return err;
    return {};
}

void write_dom_linear_into(flexser::detail::ByteSink& sink, const Document& doc) {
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
    flexser::detail::SmallStack<DomWriteFrame, 64> stack;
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
    flexser::detail::ByteSink sink(s.size() + 16u);
    sink.put_double_quoted(s);
    out.append(sink.view());
}

void write_string_into(const Document& doc, std::string& out) {
    flexser::detail::ByteSink sink(out, doc.raw_input().size() + 128u);
    detail::write_dom_linear_into(sink, doc);
    sink.finish_into_target();
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 128u);
    detail::write_dom_linear_into(sink, doc);
    return sink.to_string();
}

} // namespace flexser::json
