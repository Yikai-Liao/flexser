// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/brace_engine.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/shape_cache.hpp>
#include <flexser/core/small_stack.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <bit>
#include <cstdint>
#include <cstring>

namespace flexser::core::brace_detail {

namespace {

struct RawSpan {
    uint32_t off = 0u;
    uint32_t len = 0u;
    bool in_arena = false;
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

template <bool BuildTape>
FLEXSER_AINLINE void emit_leaf_node(
    TapeNode*& __restrict out, const TapeNode* __restrict tape_base,
    PodBuffer<OverflowSpan>* __restrict overflows,
    NodeKind kind, uint32_t parent, const RawSpan& k,
    uint32_t voff, uint32_t vlen, bool varena, bool bflag) {
    if constexpr (BuildTape) {
        if (k.len <= TapeNode::kMaxFastKey && vlen <= TapeNode::kMaxFastVal) [[likely]] {
            *out++ = TapeNode::make_fast_leaf(kind, parent, k.off, k.len, voff, vlen, bflag, k.in_arena, varena);
            return;
        }
        const auto idx = static_cast<uint32_t>(out - tape_base);
        const uint32_t kp = (k.len > TapeNode::kMaxFastKey) ? TapeNode::kKeySentinel : k.len;
        const uint32_t vp = (vlen > TapeNode::kMaxFastVal) ? TapeNode::kValSentinel : vlen;
        overflows->push_back(OverflowSpan{idx, k.len, vlen});
        *out++ = TapeNode::make_fast_leaf(kind, parent, k.off, kp, voff, vp, bflag, k.in_arena, varena);
    }
}

[[nodiscard]] FLEXSER_NOINLINE_COLD bool fail_at(
    const char* p, const char* end_in, const char* base_in, size_t bom,
    bool validate_utf8, const char* msg, Error& err) noexcept {
    const size_t off = bom + static_cast<size_t>(p - base_in);
    if (p >= end_in) {
        err = Error{ErrorCode::UnexpectedEof, off, msg};
    } else if (validate_utf8 && static_cast<uint8_t>(*p) >= 0x80u &&
               utf8::valid_up_to(std::string_view(p, static_cast<size_t>(end_in - p))) == 0u) {
        err = Error{ErrorCode::InvalidUtf8, off, "invalid UTF-8"};
    } else {
        err = Error{ErrorCode::InvalidSyntax, off, msg};
    }
    return false;
}

[[nodiscard]] FLEXSER_AINLINE bool scan_number_untyped(
    const char*& __restrict p, const char* const base_in,
    const char* const safe_end, const char* const end_in, size_t bom,
    uint32_t& out_off, uint32_t& out_len, NodeKind& out_kind, Error& err) noexcept {
    const char* const n_start = p;
    const auto raw_off = static_cast<uint32_t>(n_start - base_in);
    if (*p == '-' && ++p >= end_in) [[unlikely]] {
        err = Error{ErrorCode::InvalidNumber, bom + raw_off, "lone minus in number"};
        return false;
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
    } else {
        while (p < safe_end) {
            const size_t r = num::detail::swar_digit_run8(p);
            p += r;
            if (r < 8u) break;
        }
        while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }

    NodeKind nkind = NodeKind::Int;
    if (p < end_in && *p == '.') {
        nkind = NodeKind::Float;
        ++p;
        if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing fraction digits"};
            return false;
        }
        ++p;
        while (p < safe_end) {
            const size_t rf = num::detail::swar_digit_run8(p);
            p += rf;
            if (rf < 8u) break;
        }
        while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }
    if (p < end_in && (*p == 'e' || *p == 'E')) [[unlikely]] {
        nkind = NodeKind::Float;
        ++p;
        if (p < end_in && (*p == '+' || *p == '-')) ++p;
        if (p >= end_in || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, bom + raw_off, "missing exponent digits"};
            return false;
        }
        do { ++p; } while (p < end_in && static_cast<uint8_t>(*p - '0') <= 9u);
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
    const char* lit = (c == 't') ? "true" : ((c == 'f') ? "false" : "null");
    const size_t llen = (c == 'f') ? 5u : 4u;
    const bool ok = (p < safe_end)
        ? (flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le(lit) && (llen == 4u || p[4] == 'e'))
        : (static_cast<size_t>(end_in - p) >= llen && std::memcmp(p, lit, llen) == 0);
    if (!ok || (p + llen < end_in && !dsl::kDefaultStopLut[static_cast<uint8_t>(p[llen])])) [[unlikely]] {
        err = Error{ErrorCode::InvalidSyntax, bom + off, "invalid literal"};
        return false;
    }
    p += llen;
    emit_leaf_node<BuildTape>(
        out, tape_base, overflows, (c == 'n') ? NodeKind::Null : NodeKind::Bool,
        parent_idx, key, 0u, 0u, false, c == 't');
    return true;
}

template <bool BuildTape>
[[nodiscard]] FLEXSER_NOINLINE_COLD bool unescape_quoted_to_arena_slow(
    const char* s_start, const char* first_bs, const char* end_in, const char* base_in,
    size_t bom, bool validate_utf8, bool prefix_non_ascii, StringArena* __restrict arena,
    RawSpan& span, const char*& out_after_q, Error& err) {
    uint32_t aoff = 0u;
    const char* out_data = nullptr;
    size_t out_len = 0, eoff = 0;
    bool escaped = false;
    const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
        s_start, first_bs, end_in, '"', escape::kEscapeStrict,
        validate_utf8, prefix_non_ascii, BuildTape, arena, nullptr, aoff, out_data, out_len, escaped, out_after_q, eoff, base_in);
    if (ec != ErrorCode::Ok) [[unlikely]] {
        err = Error{ec, bom + eoff, "invalid string"};
        return false;
    }
    if constexpr (BuildTape) span = RawSpan{aoff, static_cast<uint32_t>(out_len), true};
    return true;
}

template <bool BuildTape>
[[nodiscard]] __attribute__((noinline)) bool unescape_quoted_to_arena_fast(
    const char* s_start, const char* first_bs, const char* end_in, const char* base_in,
    size_t bom, bool validate_utf8, StringArena* __restrict arena,
    RawSpan& span, const char*& out_after_q, Error& err) {
    const size_t prefix_len = static_cast<size_t>(first_bs - s_start);
    if constexpr (BuildTape) {
        if (prefix_len < BRACE_UNESCAPE_FAST_PREFIX_LIMIT) [[likely]] {
            uint64_t hi_post = 0ULL;
            uint32_t aoff = 0u;
            char* const dst = arena->alloc_raw(BRACE_UNESCAPE_FAST_BUF_BYTES, aoff);
            if (prefix_len > 0u) std::memcpy(dst, s_start, prefix_len);
            size_t wpos = prefix_len;
            const char* q = first_bs;
            const char* const safe16 = (end_in - s_start >= 16) ? (end_in - 16) : s_start;
            const char* const safe8  = (end_in - s_start >= 8)  ? (end_in - 8)  : s_start;
            for (;;) {
                const char* const bs_ptr = q;
                if (q + 1 >= end_in) [[unlikely]] {
                    err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed string"};
                    return false;
                }
                const uint8_t esc = static_cast<uint8_t>(q[1]);
                q += 2;
                if (wpos >= BRACE_UNESCAPE_FAST_ESC_LIMIT) [[unlikely]] break;
                if (const char simple = escape::detail::kStandardBackslashLut[esc]; simple != 0) [[likely]] {
                    dst[wpos++] = simple;
                } else if (esc == 'u') {
                    char* up = dst + wpos;
                    size_t rel = 0;
                    if (!escape::detail::decode_u16_escape(q, static_cast<size_t>(end_in - q), rel, up)) [[unlikely]] {
                        err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid escape"};
                        return false;
                    }
                    q += rel;
                    wpos = static_cast<size_t>(up - dst);
                } else [[unlikely]] {
                    err = Error{ErrorCode::InvalidEscape, bom + static_cast<size_t>(bs_ptr - base_in), "invalid escape"};
                    return false;
                }
                while (q <= safe16 && wpos <= BRACE_UNESCAPE_FAST_W16_MAX) {
                    const uint64_t w0 = flexser::detail::load_u64_le(q);
                    const uint64_t w1 = flexser::detail::load_u64_le(q + 8u);
                    std::memcpy(dst + wpos, &w0, 8u);
                    std::memcpy(dst + wpos + 8u, &w1, 8u);
                    if (const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0); m0 != 0ULL) {
                        const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                        if (validate_utf8 && hit > 0u) hi_post |= (w0 << ((8u - hit) * 8u));
                        q += hit; wpos += hit; goto a_hit;
                    }
                    if (validate_utf8) hi_post |= w0;
                    if (const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1); m1 != 0ULL) {
                        const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                        if (validate_utf8 && hit > 0u) hi_post |= (w1 << ((8u - hit) * 8u));
                        q += 8u + hit; wpos += 8u + hit; goto a_hit;
                    }
                    if (validate_utf8) hi_post |= w1;
                    q += 16u; wpos += 16u;
                }
                while (q <= safe8 && wpos <= BRACE_UNESCAPE_FAST_W8_MAX) {
                    const uint64_t w = flexser::detail::load_u64_le(q);
                    std::memcpy(dst + wpos, &w, 8u);
                    const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                    if (m == 0ULL) [[likely]] { if (validate_utf8) hi_post |= w; q += 8u; wpos += 8u; continue; }
                    const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
                    if (validate_utf8 && hit > 0u) hi_post |= (w << ((8u - hit) * 8u));
                    q += hit; wpos += hit;
                    goto a_hit;
                }
                while (q < end_in && wpos < BRACE_UNESCAPE_FAST_W1_LIMIT) {
                    const uint8_t b = static_cast<uint8_t>(*q);
                    if (b == '"' || b == '\\' || b < 0x20u) goto a_hit;
                    if (validate_utf8) hi_post |= (static_cast<uint64_t>(b) << 56);
                    dst[wpos++] = static_cast<char>(b);
                    ++q;
                }
                if (wpos >= BRACE_UNESCAPE_FAST_W1_LIMIT) [[unlikely]] break;
                err = Error{ErrorCode::UnclosedQuote, bom + static_cast<size_t>(end_in - base_in), "unclosed string"};
                return false;
            a_hit:
                if (static_cast<uint8_t>(*q) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(q - base_in), "control char in string"};
                    return false;
                }
                if (*q == '\\') continue;
                if (validate_utf8 && (hi_post & 0x8080808080808080ULL) != 0ULL &&
                    !simd::is_valid_utf8_l1(dst + prefix_len, wpos - prefix_len)) [[unlikely]] break;
                arena->commit_used(aoff, wpos);
                span = RawSpan{aoff, static_cast<uint32_t>(wpos), true};
                out_after_q = q + 1u;
                return true;
            }
            arena->commit_used(aoff, 0u);
        }
    }
    return unescape_quoted_to_arena_slow<BuildTape>(
        s_start, first_bs, end_in, base_in, bom, validate_utf8,
        false, arena, span, out_after_q, err);
}

HWY_BEFORE_NAMESPACE();

// Algebraic 64-byte SIMD numeric-tuple batch scanner for `[[x0,y0],[x1,y1],...]`.
// Out-of-line so `run_brace_dom` keeps a pure GPR register frame on non-geometry JSON.
template <bool BuildTape>
[[nodiscard]] HWY_ATTR __attribute__((noinline)) bool try_drain_simd_num_tuples(
    const char*& __restrict p, const char* const base_in, const char* const safe_end,
    uint32_t parent_idx, TapeNode*& __restrict out, TapeNode* const tape_base,
    uint32_t& io_pred_cnt) noexcept {
#if HWY_TARGET == HWY_SCALAR
    (void)p; (void)base_in; (void)safe_end; (void)parent_idx; (void)out; (void)tape_base; (void)io_pred_cnt;
    return false;
#else
    if (p >= safe_end || *p != '[') return false;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    static constexpr uint8_t kBitW[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t v_w  = vld1q_u8(kBitW);
    const uint8x16_t v_lb = vdupq_n_u8(uint8_t('['));
    const uint8x16_t v_rb = vdupq_n_u8(uint8_t(']'));
    const uint8x16_t v_cm = vdupq_n_u8(uint8_t(','));
    const uint8x16_t v_mn = vdupq_n_u8(uint8_t('-'));
    const uint8x16_t v_dt = vdupq_n_u8(uint8_t('.'));
    const uint8x16_t v_z0 = vdupq_n_u8(uint8_t('0'));
    const uint8x16_t v_10 = vdupq_n_u8(uint8_t(10));
    auto mask4 = [v_w](uint8x16_t m0, uint8x16_t m1, uint8x16_t m2, uint8x16_t m3) noexcept -> uint64_t {
        const uint8x16_t q = vpaddq_u8(
            vpaddq_u8(vandq_u8(m0, v_w), vandq_u8(m1, v_w)),
            vpaddq_u8(vandq_u8(m2, v_w), vandq_u8(m3, v_w)));
        return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(q, q)), 0);
    };
#else
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 16> d16;
    const auto v_lb = hn::Set(d16, uint8_t('['));
    const auto v_rb = hn::Set(d16, uint8_t(']'));
    const auto v_cm = hn::Set(d16, uint8_t(','));
    const auto v_mn = hn::Set(d16, uint8_t('-'));
    const auto v_dt = hn::Set(d16, uint8_t('.'));
    const auto v_z0 = hn::Set(d16, uint8_t('0'));
    const auto v_10 = hn::Set(d16, uint8_t(10));
#endif

    bool drained_any = false;
    while (p < safe_end && *p == '[') {
        const auto* const ptr = reinterpret_cast<const uint8_t*>(p);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const uint8x16_t v0 = vld1q_u8(ptr + 0);
        const uint8x16_t v1 = vld1q_u8(ptr + 16);
        const uint8x16_t v2 = vld1q_u8(ptr + 32);
        const uint8x16_t v3 = vld1q_u8(ptr + 48);

        uint64_t lb = mask4(vceqq_u8(v0, v_lb), vceqq_u8(v1, v_lb), vceqq_u8(v2, v_lb), vceqq_u8(v3, v_lb));
        uint64_t rb = mask4(vceqq_u8(v0, v_rb), vceqq_u8(v1, v_rb), vceqq_u8(v2, v_rb), vceqq_u8(v3, v_rb));
        uint64_t cm = mask4(vceqq_u8(v0, v_cm), vceqq_u8(v1, v_cm), vceqq_u8(v2, v_cm), vceqq_u8(v3, v_cm));
        const uint64_t end_comma = cm & (rb << 1);
        const uint64_t next_lb = (lb >> 1) | (static_cast<uint64_t>(p[64] == '[') << 63);
        const uint64_t tuple_link = end_comma & next_lb;
        if (tuple_link == 0ULL) break;

        uint64_t mn = mask4(vceqq_u8(v0, v_mn), vceqq_u8(v1, v_mn), vceqq_u8(v2, v_mn), vceqq_u8(v3, v_mn));
        uint64_t dt = mask4(vceqq_u8(v0, v_dt), vceqq_u8(v1, v_dt), vceqq_u8(v2, v_dt), vceqq_u8(v3, v_dt));
        uint64_t dg = mask4(
            vcltq_u8(vsubq_u8(v0, v_z0), v_10), vcltq_u8(vsubq_u8(v1, v_z0), v_10),
            vcltq_u8(vsubq_u8(v2, v_z0), v_10), vcltq_u8(vsubq_u8(v3, v_z0), v_10));
        uint64_t z0 = mask4(vceqq_u8(v0, v_z0), vceqq_u8(v1, v_z0), vceqq_u8(v2, v_z0), vceqq_u8(v3, v_z0));
#else
        const auto v0 = hn::LoadU(d16, ptr + 0);
        const auto v1 = hn::LoadU(d16, ptr + 16);
        const auto v2 = hn::LoadU(d16, ptr + 32);
        const auto v3 = hn::LoadU(d16, ptr + 48);

        uint64_t lb = simd::mask_bits_4x16(d16, hn::Eq(v0, v_lb), hn::Eq(v1, v_lb), hn::Eq(v2, v_lb), hn::Eq(v3, v_lb));
        uint64_t rb = simd::mask_bits_4x16(d16, hn::Eq(v0, v_rb), hn::Eq(v1, v_rb), hn::Eq(v2, v_rb), hn::Eq(v3, v_rb));
        uint64_t cm = simd::mask_bits_4x16(d16, hn::Eq(v0, v_cm), hn::Eq(v1, v_cm), hn::Eq(v2, v_cm), hn::Eq(v3, v_cm));
        const uint64_t end_comma = cm & (rb << 1);
        const uint64_t next_lb = (lb >> 1) | (static_cast<uint64_t>(p[64] == '[') << 63);
        const uint64_t tuple_link = end_comma & next_lb;
        if (tuple_link == 0ULL) break;

        uint64_t mn = simd::mask_bits_4x16(d16, hn::Eq(v0, v_mn), hn::Eq(v1, v_mn), hn::Eq(v2, v_mn), hn::Eq(v3, v_mn));
        uint64_t dt = simd::mask_bits_4x16(d16, hn::Eq(v0, v_dt), hn::Eq(v1, v_dt), hn::Eq(v2, v_dt), hn::Eq(v3, v_dt));
        uint64_t dg = simd::mask_bits_4x16(
            d16,
            hn::Lt(hn::Sub(v0, v_z0), v_10), hn::Lt(hn::Sub(v1, v_z0), v_10),
            hn::Lt(hn::Sub(v2, v_z0), v_10), hn::Lt(hn::Sub(v3, v_z0), v_10));
        uint64_t z0 = simd::mask_bits_4x16(d16, hn::Eq(v0, v_z0), hn::Eq(v1, v_z0), hn::Eq(v2, v_z0), hn::Eq(v3, v_z0));
#endif

        const uint64_t other = ~(lb | rb | cm | mn | dt | dg);
        const uint64_t bad_rb = rb & ~(tuple_link >> 1);
        const uint64_t stop_mask = other | bad_rb;
        uint64_t valid_links = tuple_link;
        if (stop_mask != 0ULL) {
            const auto first_stop = static_cast<uint32_t>(std::countr_zero(stop_mask));
            valid_links &= (first_stop == 0u) ? 0ULL : ((uint64_t{1} << first_stop) - 1ULL);
            if (valid_links == 0ULL) break;
        }

        const uint32_t last_e = 63u - static_cast<uint32_t>(std::countl_zero(valid_links));
        const uint64_t vmask = (last_e == 63u) ? ~uint64_t{0} : ((uint64_t{2} << last_e) - 1ULL);
        lb &= vmask; rb &= vmask; cm &= vmask; mn &= vmask; dt &= vmask; dg &= vmask; z0 &= vmask;

        auto shl1 = [vmask](uint64_t x) noexcept -> uint64_t { return (x << 1) & vmask; };
        const uint64_t ecm = cm & shl1(rb);
        const uint64_t icm = cm ^ ecm;
        const uint64_t sep = lb | cm | rb;

        const uint64_t bad_lb = lb ^ (1ULL | shl1(ecm));
        const uint64_t bad_rb_prev = rb & ~shl1(dg);
        const uint64_t bad_icm = (icm & ~shl1(dg)) | (shl1(icm) & ~(mn | dg));
        const uint64_t bad_mn = (mn & ~shl1(lb | icm)) | (shl1(mn) & ~dg);
        const uint64_t bad_dt = (dt & ~shl1(dg)) | (shl1(dt) & ~dg) | (((~sep) + dt) & dt);
        const uint64_t bad_z0 = shl1(shl1(lb | icm | mn) & z0) & dg;
        if ((bad_lb | bad_rb_prev | bad_icm | bad_mn | bad_dt | bad_z0) != 0ULL) [[unlikely]] break;

        const uint32_t n_tuples = static_cast<uint32_t>(std::popcount(lb));
        const uint32_t n_icm = static_cast<uint32_t>(std::popcount(icm));
        const bool uniform_pairs = (n_icm == n_tuples) && ((((~(lb | rb)) + icm) & icm) == 0ULL);

        if constexpr (BuildTape) {
            const auto base_off = static_cast<uint32_t>(p - base_in);
            TapeNode* dst = out;
            if (uniform_pairs) [[likely]] {
                uint64_t lbs = lb, icms = icm, rbs = rb;
                while (lbs != 0ULL) {
                    const auto lb_bit = static_cast<uint32_t>(std::countr_zero(lbs));
                    lbs &= lbs - 1ULL;
                    const auto cm_bit = static_cast<uint32_t>(std::countr_zero(icms));
                    icms &= icms - 1ULL;
                    const auto rb_bit = static_cast<uint32_t>(std::countr_zero(rbs));
                    rbs &= rbs - 1ULL;
                    const uint64_t m0 = (uint64_t{1} << cm_bit) - (uint64_t{2} << lb_bit);
                    const uint64_t m1 = (uint64_t{1} << rb_bit) - (uint64_t{2} << cm_bit);
                    const auto arr_idx = static_cast<uint32_t>(dst - tape_base);
                    *dst++ = TapeNode::make_container(NodeKind::Array, parent_idx, 0u, 0u, arr_idx + 3u, false);
                    *dst++ = TapeNode::make_fast_leaf(
                        (dt & m0) != 0ULL ? NodeKind::Float : NodeKind::Int,
                        arr_idx, 0u, 0u, base_off + lb_bit + 1u, cm_bit - lb_bit - 1u, false, false, false);
                    *dst++ = TapeNode::make_fast_leaf(
                        (dt & m1) != 0ULL ? NodeKind::Float : NodeKind::Int,
                        arr_idx, 0u, 0u, base_off + cm_bit + 1u, rb_bit - cm_bit - 1u, false, false, false);
                }
            } else {
                uint64_t lbs = lb, rbs = rb, ends = icm | rb;
                while (lbs != 0ULL) {
                    const auto lb_bit = static_cast<uint32_t>(std::countr_zero(lbs));
                    lbs &= lbs - 1ULL;
                    const auto rb_bit = static_cast<uint32_t>(std::countr_zero(rbs));
                    rbs &= rbs - 1ULL;
                    const auto arr_idx = static_cast<uint32_t>(dst - tape_base);
                    *dst++ = TapeNode::make_container(NodeKind::Array, parent_idx, 0u, 0u, 0u, false);
                    uint32_t cur_start = lb_bit + 1u;
                    for (;;) {
                        const auto e_bit = static_cast<uint32_t>(std::countr_zero(ends));
                        ends &= ends - 1ULL;
                        const uint64_t nmask = (uint64_t{1} << e_bit) - (uint64_t{1} << cur_start);
                        *dst++ = TapeNode::make_fast_leaf(
                            (dt & nmask) != 0ULL ? NodeKind::Float : NodeKind::Int,
                            arr_idx, 0u, 0u, base_off + cur_start, e_bit - cur_start, false, false, false);
                        if (e_bit == rb_bit) break;
                        cur_start = e_bit + 1u;
                    }
                    tape_base[arr_idx].val_or_end = static_cast<uint32_t>(dst - tape_base);
                }
            }
            out = dst;
        }

        if (uniform_pairs) io_pred_cnt = 2u;
        p += static_cast<size_t>(last_e) + 1u;
        drained_any = true;
    }
    return drained_any;
#endif
}

HWY_AFTER_NAMESPACE();

template <bool BuildTape, bool AllowEmpty>
[[nodiscard]] FLEXSER_AINLINE bool try_scan_num_array(
    const char*& __restrict p, const char* const base_in, const char* const safe_end,
    uint32_t parent_idx, const RawSpan& key,
    TapeNode*& __restrict out, TapeNode* const tape_base, uint32_t* out_arity = nullptr) noexcept {
    const char* q = p;
    TapeNode* const saved_out = out;
    const uint32_t arr_idx = BuildTape ? static_cast<uint32_t>(out - tape_base) : 0u;
    if constexpr (BuildTape) {
        *out++ = TapeNode::make_container(NodeKind::Array, parent_idx, key.off, key.len, arr_idx + 1u, key.in_arena);
    }
    if constexpr (AllowEmpty) {
        if (*q == ']') { ++q; p = q; return true; }
    }
    uint32_t cnt = 0u;
    for (;;) {
        if (q >= safe_end) [[unlikely]] { out = saved_out; return false; }
        const uint32_t voff = static_cast<uint32_t>(q - base_in);
        uint32_t nlen = 0u;
        NodeKind nk = NodeKind::Float;
        if (!core::scan_num_span_swar(q, nlen, nk)) [[unlikely]] { out = saved_out; return false; }
        if constexpr (BuildTape) {
            *out++ = TapeNode::make_fast_leaf(nk, arr_idx, 0u, 0u, voff, nlen, false, false, false);
        }
        ++cnt;
        if (*q == ',') [[likely]] { ++q; q += (*q == ' '); continue; }
        if (*q == ']') [[likely]] { ++q; break; }
        out = saved_out;
        return false;
    }
    if constexpr (BuildTape) tape_base[arr_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    if (out_arity) *out_arity = cnt;
    p = q;
    return true;
}

template <bool BuildTape, bool AllowNested>
[[nodiscard]] FLEXSER_AINLINE bool try_exec_predicted_object(
    const char*& __restrict p, const char* const base_in, const char* const safe_end, const char* const end_in,
    size_t bom, bool validate_utf8, const core::DepthShape* const all_shapes, const core::DepthShape& sh,
    uint32_t parent_idx, const RawSpan& obj_key,
    StringArena* __restrict arena, TapeNode*& __restrict out, TapeNode* const tape_base) {
    (void)bom;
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

    auto step_field = [&](const core::ShapeFieldPred& fp) __attribute__((always_inline)) -> bool {
        if (q >= safe_end || !core::match_wire_prefix(q, fp)) [[unlikely]] return false;
        const uint32_t koff = fp.key_len == 0u ? 0u : static_cast<uint32_t>((q - base_in) + fp.key_rel);
        q += fp.wire_len;
        const char vc = *q;

        if (fp.kind_hint == NodeKind::Int || fp.kind_hint == NodeKind::Float) {
            const uint32_t voff = static_cast<uint32_t>(q - base_in);
            uint32_t nlen = 0u;
            NodeKind nk = fp.kind_hint;
            if (!core::scan_num_span_swar(q, nlen, nk)) [[unlikely]] return false;
            if constexpr (BuildTape) {
                *out++ = TapeNode::make_fast_leaf(nk, obj_idx, koff, fp.key_len, voff, nlen, false, false, false);
            }
            return true;
        }
        if (fp.kind_hint == NodeKind::String) {
            if (vc != '"' || q >= safe_end) [[unlikely]] return false;
            const char* const s0 = ++q;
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
                            *out++ = TapeNode::make_fast_leaf(
                                NodeKind::String, obj_idx, koff, fp.key_len, voff, fp.sub_slot_or_len, false, false, false);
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
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL &&
                        !simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                    if constexpr (BuildTape) {
                        *out++ = TapeNode::make_fast_leaf(
                            NodeKind::String, obj_idx, koff, fp.key_len, hit == 0u ? 0u : voff,
                            static_cast<uint32_t>(hit), false, false, false);
                    }
                    q = s0 + hit + 1u;
                    return true;
                }
                if constexpr (AllowNested) {
                    if (ch == '\\') {
                        if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL &&
                            !simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                        RawSpan esc_sp{};
                        const char* after_q = nullptr;
                        Error dummy_err{};
                        if (!unescape_quoted_to_arena_fast<BuildTape>(
                                s0, s0 + hit, end_in, base_in, bom, validate_utf8, arena, esc_sp, after_q, dummy_err)) [[unlikely]]
                            return false;
                        if (BuildTape && esc_sp.len > TapeNode::kMaxFastVal) [[unlikely]] return false;
                        if constexpr (BuildTape) {
                            *out++ = TapeNode::make_fast_leaf(
                                NodeKind::String, obj_idx, koff, fp.key_len, esc_sp.off, esc_sp.len, false, false, true);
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
                const core::DepthShape& sub_sh = all_shapes[fp.sub_slot_or_len & 15u];
                if (!sub_sh.all_scalars) [[unlikely]] return false;
                const char* sub_q = q + 1u;
                if (!try_exec_predicted_object<BuildTape, false>(
                        sub_q, base_in, safe_end, end_in, bom, validate_utf8, all_shapes, sub_sh,
                        obj_idx, RawSpan{koff, fp.key_len, false}, arena, out, tape_base)) [[unlikely]]
                    return false;
                q = sub_q;
                return true;
            }
            if (fp.kind_hint == NodeKind::Array) {
                if (vc != '[') [[unlikely]] return false;
                ++q;
                return try_scan_num_array<BuildTape, true>(
                    q, base_in, safe_end, obj_idx, RawSpan{koff, fp.key_len, false}, out, tape_base);
            }
        }
        bool is_t = false;
        if (!dsl::scan_safe_bool<dsl::kDefaultStopLut>(q, is_t)) [[unlikely]] return false;
        if constexpr (BuildTape) {
            *out++ = TapeNode::make_fast_leaf(NodeKind::Bool, obj_idx, koff, fp.key_len, 0u, 0u, is_t, false, false);
        }
        return true;
    };

    bool ok = true;
    uint8_t fi = 0u;
    for (; fi + 2u <= sh.count; fi += 2u) {
        if (!step_field(sh.fields[fi]) || !step_field(sh.fields[fi + 1u])) [[unlikely]] { ok = false; break; }
    }
    if (ok && fi < sh.count) ok = step_field(sh.fields[fi]);

    if (!ok || q >= safe_end) [[unlikely]] {
        out = saved_out;
        if constexpr (BuildTape) { if (arena) arena->commit_used(0u, saved_arena_sz); }
        return false;
    }
    const uint64_t cdiff = flexser::detail::load_u64_le(q) ^ sh.close_w;
    if (((sh.close_len == 8u) ? cdiff : (cdiff << ((8u - sh.close_len) * 8u))) != 0ULL) [[unlikely]] {
        out = saved_out;
        if constexpr (BuildTape) { if (arena) arena->commit_used(0u, saved_arena_sz); }
        return false;
    }
    if constexpr (BuildTape) tape_base[obj_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    p = q + sh.close_len;
    return true;
}

template <bool BuildTape>
[[nodiscard]] bool run_brace_dom(
    std::string_view input, size_t bom, uint32_t max_depth, bool validate_utf8,
    TapeBuilder* __restrict tb, Error& err) {
    const auto win = dsl::SafeInputWindow<BRACE_DOM_SAFE_MARGIN>::from_stripped(input, bom);
    const char* p = win.base;
    const char* const base_in = win.base;
    const size_t len = win.size();
    const char* const end_in = win.end;
    const char* const safe_end = win.safe_end;
    uint32_t depth_rem = max_depth;

    TapeNode* out = nullptr;
    TapeNode* __restrict tape_base = nullptr;
    StringArena* __restrict arena = nullptr;
    PodBuffer<OverflowSpan>* __restrict overflows = nullptr;
    if constexpr (BuildTape) {
        out = tb->reserve_raw_batch(max_brace_tape_nodes(len, max_depth));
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
        }
        while (p < end_in && dsl::detail::is_ws4(*p)) ++p;
    };

    auto scan_str_gpr = [&]<size_t InlineBytes>(RawSpan& span) __attribute__((always_inline)) -> bool {
        const char* const s_start = p;
        const auto raw_off = static_cast<uint32_t>(s_start - base_in);
        const char* resume = (s_start < safe_end) ? (s_start + InlineBytes) : s_start;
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
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL &&
                        !simd::is_valid_utf8_l1(s_start, hit)) [[unlikely]] {
                        err = Error{ErrorCode::InvalidUtf8,
                                    bom + raw_off + utf8::valid_up_to(std::string_view(s_start, hit)),
                                    "invalid UTF-8 in string"};
                        return false;
                    }
                    p = s_start + hit + 1u;
                    if constexpr (BuildTape) {
                        span = RawSpan{hit == 0u ? 0u : raw_off, static_cast<uint32_t>(hit), false};
                    }
                    return true;
                }
                if (ch == '\\') [[likely]] {
                    if (validate_utf8 && (hi_acc & 0x8080808080808080ULL) != 0ULL &&
                        !simd::is_valid_utf8_l1(s_start, hit)) [[unlikely]] {
                        err = Error{ErrorCode::InvalidUtf8,
                                    bom + raw_off + utf8::valid_up_to(std::string_view(s_start, hit)),
                                    "invalid UTF-8 in string"};
                        return false;
                    }
                    const char* after_q = nullptr;
                    if (!unescape_quoted_to_arena_fast<BuildTape>(
                            s_start, s_start + hit, end_in, base_in, bom, validate_utf8, arena, span, after_q, err))
                        return false;
                    p = after_q;
                    return true;
                }
                err = Error{ErrorCode::InvalidSyntax, bom + raw_off + hit, "unescaped control char in string"};
                return false;
            }
        }
        uint32_t aoff = 0;
        const char* out_data = nullptr;
        const char* after_q = nullptr;
        size_t out_len = 0, eoff = 0;
        bool escaped = false;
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

    core::DepthShape shapes[16]{};
    flexser::detail::SmallStack<FastDomFrame, 64> stack;
    FastDomFrame frame{};
    const char* member_wire_start = p;

    for (;;) {
        RawSpan key{};
        if (frame.closer == '}') {
            if (frame.predicting && p < safe_end) [[likely]] {
                core::DepthShape& sh = shapes[frame.shape_slot];
                if (frame.field_idx < sh.count) [[likely]] {
                    const core::ShapeFieldPred& fp = sh.fields[frame.field_idx];
                    if (core::match_wire_prefix(p, fp)) [[likely]] {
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
                    if (++sh.miss_streak > 3u) [[unlikely]] { sh.sealed = false; sh.can_fast_exec = false; }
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
                sh.count = 0u; sh.close_len = 0u; sh.sealed = false; sh.all_scalars = false; sh.can_fast_exec = false;
                sh.miss_streak = next_streak;
                if (next_streak <= 4u) frame.recording = true;
            }

            if (p >= end_in || *p != '"') {
                skip_ws();
                if (p >= end_in || *p != '"') [[unlikely]] {
                    return fail_at(p, end_in, base_in, bom, validate_utf8, "expected quoted key in object", err);
                }
            }
            const char* const key_chars_start = ++p;
            if (p < safe_end) [[likely]] {
                const uint64_t w0 = flexser::detail::load_u64_le(p);
                const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                if (m0 != 0ULL) [[likely]] {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                    if (p[hit] == '"' && p[hit + 1u] == ':') [[likely]] {
                        if (validate_utf8 && hit > 0u && ((w0 << ((8u - hit) * 8u)) & 0x8080808080808080ULL) != 0ULL &&
                            !simd::is_valid_utf8_l1(p, hit)) [[unlikely]] {
                            err = Error{ErrorCode::InvalidUtf8,
                                        bom + static_cast<size_t>(p - base_in) + utf8::valid_up_to(std::string_view(p, hit)),
                                        "invalid UTF-8 in key"};
                            return false;
                        }
                        key = RawSpan{hit == 0u ? 0u : static_cast<uint32_t>(p - base_in), static_cast<uint32_t>(hit), false};
                        p += hit + 2u;
                        if (*p == ' ') ++p;
                        goto maybe_record_shape;
                    }
                }
            }
            if (!scan_str_gpr.template operator()<32u>(key)) return false;
            if (p < end_in && *p == ':') [[likely]] {
                ++p;
                if (p < end_in && *p == ' ') ++p;
            } else {
                skip_ws();
                if (p >= end_in || *p != ':') [[unlikely]] {
                    return fail_at(p, end_in, base_in, bom, validate_utf8, "expected ':' after key", err);
                }
                ++p;
                skip_ws();
            }

        maybe_record_shape:
            if (frame.recording) {
                const size_t wlen = static_cast<size_t>(p - member_wire_start);
                const size_t krel = static_cast<size_t>(key_chars_start - member_wire_start);
                if (!key.in_arena && frame.field_idx < 8u && wlen <= 32u && key.len <= 200u && member_wire_start < safe_end) {
                    core::DepthShape& sh = shapes[frame.shape_slot];
                    core::ShapeFieldPred& rec_fp = sh.fields[frame.field_idx];
                    core::record_wire_prefix(member_wire_start, static_cast<uint8_t>(wlen),
                                             static_cast<uint8_t>(krel), static_cast<uint8_t>(key.len), rec_fp);
                    const char pvc = (p < end_in) ? *p : '\0';
                    rec_fp.kind_hint = (pvc == '"') ? NodeKind::String
                        : ((pvc == 't' || pvc == 'f') ? NodeKind::Bool
                        : ((pvc == '[') ? NodeKind::Array : ((pvc == '{') ? NodeKind::Object : NodeKind::Int)));
                    if (pvc == '{') {
                        rec_fp.sub_slot_or_len = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                    }
                    sh.count = ++frame.field_idx;
                } else {
                    frame.recording = false;
                    shapes[frame.shape_slot].count = 0u;
                    shapes[frame.shape_slot].sealed = false;
                }
            }
        } else if (frame.closer == ']') {
            if (p < end_in && static_cast<uint8_t>(*p) <= 0x20u) skip_ws();
            if (depth_rem >= 2u) [[likely]] {
                core::DepthShape& sh = shapes[frame.shape_slot];
                if (sh.can_fast_exec) [[likely]] {
                    while (p < safe_end && *p == '{') {
                        const char* q = p + 1u;
                        if (!try_exec_predicted_object<BuildTape, true>(
                                q, base_in, safe_end, end_in, bom, validate_utf8, shapes, sh,
                                frame.container_idx, RawSpan{}, arena, out, tape_base)) [[unlikely]] break;
                        if (sh.miss_streak != 0u) [[unlikely]] sh.miss_streak = 0u;
                        p = q;
                        if (*p == ',') [[likely]] {
                            ++p;
                            if (*p == '\n') {
                                ++p;
                                while (p < safe_end && flexser::detail::load_u64_le(p) == 0x2020202020202020ULL) p += 8u;
                                while (p < end_in && *p == ' ') ++p;
                            } else if (*p == ' ') {
                                ++p;
                            }
                            continue;
                        }
                        goto slow_after_val;
                    }
                }
            }
            if (depth_rem > 0u) [[likely]] {
                uint32_t pred_cnt = frame.field_idx;
                if (p < safe_end && *p == '[' && (p[1] == '-' || static_cast<uint8_t>(p[1] - '0') <= 9u)) {
                    (void)try_drain_simd_num_tuples<BuildTape>(
                        p, base_in, safe_end, frame.container_idx, out, tape_base, pred_cnt);
                }
                uint32_t cur_idx = BuildTape ? static_cast<uint32_t>(out - tape_base) : 0u;
                while (p < safe_end && *p == '[') {
                    if (pred_cnt > 0u) [[likely]] {
                        const char* q = p + 1u;
                        TapeNode* dst = out;
                        if constexpr (BuildTape) {
                            *dst++ = TapeNode::make_container(
                                NodeKind::Array, frame.container_idx, 0u, 0u, cur_idx + 1u + pred_cnt, false);
                        }
                        bool pred_ok = true;
                        for (uint32_t i = 1u; i < pred_cnt; ++i) {
                            const uint32_t off_i = static_cast<uint32_t>(q - base_in);
                            uint32_t len_i = 0u;
                            NodeKind kind_i = NodeKind::Float;
                            if (q >= safe_end || !core::scan_num_delim_swar<','>(q, len_i, kind_i)) [[unlikely]] {
                                pred_ok = false;
                                break;
                            }
                            if constexpr (BuildTape) {
                                *dst++ = TapeNode::make_fast_leaf(kind_i, cur_idx, 0u, 0u, off_i, len_i, false, false, false);
                            }
                            q += (*q == ' ');
                        }
                        if (pred_ok && q < safe_end) [[likely]] {
                            const uint32_t off_n = static_cast<uint32_t>(q - base_in);
                            uint32_t len_n = 0u;
                            NodeKind kind_n = NodeKind::Float;
                            if (core::scan_num_delim_swar<']'>(q, len_n, kind_n)) [[likely]] {
                                if constexpr (BuildTape) {
                                    *dst++ = TapeNode::make_fast_leaf(kind_n, cur_idx, 0u, 0u, off_n, len_n, false, false, false);
                                    out = dst;
                                    cur_idx += pred_cnt + 1u;
                                }
                                p = q;
                                if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                                frame.field_idx = static_cast<uint8_t>(pred_cnt);
                                goto after_val;
                            }
                        }
                        pred_cnt = 0u;
                    }
                    const char* q = p + 1u;
                    if (*q != '-' && static_cast<uint8_t>(*q - '0') > 9u) break;
                    uint32_t cur_cnt = 0u;
                    if (!try_scan_num_array<BuildTape, false>(
                            q, base_in, safe_end, frame.container_idx, RawSpan{}, out, tape_base, &cur_cnt))
                        break;
                    if constexpr (BuildTape) cur_idx = static_cast<uint32_t>(out - tape_base);
                    if (cur_cnt <= 64u) pred_cnt = cur_cnt;
                    p = q;
                    if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                    frame.field_idx = static_cast<uint8_t>(pred_cnt);
                    goto after_val;
                }
                frame.field_idx = static_cast<uint8_t>(pred_cnt);
            }
        }

    parse_val:
        if (p < end_in && static_cast<uint8_t>(*p) <= 0x20u) skip_ws();
        if (p >= end_in) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, bom + static_cast<size_t>(p - base_in), "unexpected EOF"};
            return false;
        }
        {
            const char c = *p;
            if (c == '"') {
                ++p;
                RawSpan val{};
                if (!scan_str_gpr.template operator()<64u>(val)) return false;
                if (frame.recording && frame.field_idx > 0u) {
                    shapes[frame.shape_slot].fields[frame.field_idx - 1u].sub_slot_or_len =
                        val.in_arena ? 255u : (val.len <= 64u ? static_cast<uint8_t>(val.len) : 0u);
                }
                emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::String, frame.container_idx,
                                          key, val.off, val.len, val.in_arena, false);
            } else if (static_cast<uint8_t>(c - '0') <= 9u || c == '-') {
                const uint32_t raw_off = static_cast<uint32_t>(p - base_in);
                uint32_t nlen = 0;
                NodeKind nk = NodeKind::Int;
                if (p < safe_end && core::scan_num_span_swar(p, nlen, nk)) [[likely]] {
                    if (frame.recording && frame.field_idx > 0u) {
                        shapes[frame.shape_slot].fields[frame.field_idx - 1u].kind_hint = nk;
                    }
                    emit_leaf_node<BuildTape>(out, tape_base, overflows, nk, frame.container_idx, key, raw_off, nlen, false, false);
                } else {
                    uint32_t noff = 0;
                    if (!scan_number_untyped(p, base_in, safe_end, end_in, bom, noff, nlen, nk, err)) return false;
                    emit_leaf_node<BuildTape>(out, tape_base, overflows, nk, frame.container_idx, key, noff, nlen, false, false);
                }
            } else if (c == '{' || c == '[') {
                if (depth_rem == 0u) [[unlikely]] {
                    err = Error{ErrorCode::DepthLimitExceeded, bom + static_cast<size_t>(p - base_in), "nesting exceeds max_depth"};
                    return false;
                }
                const bool is_obj = (c == '{');
                if (is_obj && frame.closer != ']' && depth_rem >= 2u) {
                    const uint8_t slot_peek = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                    core::DepthShape& sh_peek = shapes[slot_peek];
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
                    if (try_scan_num_array<BuildTape, false>(
                            q, base_in, safe_end, frame.container_idx, key, out, tape_base)) [[likely]] {
                        frame.has_nested = true;
                        p = q;
                        goto after_val;
                    }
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
                    const core::DepthShape& sh = shapes[slot];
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
                        if (sh.miss_streak <= 4u) { shapes[slot].count = 0u; shapes[slot].close_len = 0u; }
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, '}', slot, 0u, sh.miss_streak <= 4u, false, false, false};
                        continue;
                    }
                } else {
                    skip_ws();
                    if (p < end_in && *p == ']') {
                        ++p;
                        ++depth_rem;
                    } else {
                        const uint8_t arr_slot = static_cast<uint8_t>(((max_depth - depth_rem + 1u) * 3u + (key.len & 3u)) & 15u);
                        stack.push_unchecked_within_cap(frame);
                        frame = FastDomFrame{child_idx, ']', arr_slot, 0u, false, false, false, false};
                        continue;
                    }
                }
            } else if (c == 't' || c == 'f' || c == 'n') {
                if ((c == 't' || c == 'f') && p < safe_end) [[likely]] {
                    const bool is_t = (c == 't');
                    const uint64_t w = flexser::detail::load_u64_le(p);
                    const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
                    const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
                    const size_t adv = is_t ? 4u : 5u;
                    if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::kDefaultStopLut[static_cast<uint8_t>(p[adv])]) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base_in), "invalid boolean literal"};
                        return false;
                    }
                    p += adv;
                    emit_leaf_node<BuildTape>(out, tape_base, overflows, NodeKind::Bool, frame.container_idx, key, 0u, 0u, false, is_t);
                } else if (!scan_literal_untyped<BuildTape>(
                               p, base_in, safe_end, end_in, bom, out, tape_base, overflows, frame.container_idx, key, err)) {
                    return false;
                }
            } else {
                return fail_at(p, end_in, base_in, bom, validate_utf8, "unexpected character in value", err);
            }
        }

    after_val:
        if (frame.closer == '}' && frame.predicting && p < safe_end) [[likely]] {
            const core::DepthShape& sh = shapes[frame.shape_slot];
            if (frame.field_idx < sh.count) [[likely]] continue;
            if (sh.close_len > 0u) [[likely]] {
                const uint64_t diff = flexser::detail::load_u64_le(p) ^ sh.close_w;
                if (((sh.close_len == 8u) ? diff : (diff << ((8u - sh.close_len) * 8u))) == 0ULL) [[likely]] {
                    if (shapes[frame.shape_slot].miss_streak != 0u) [[unlikely]] shapes[frame.shape_slot].miss_streak = 0u;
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
            if (p < end_in && (*p == ',' || *p == frame.closer)) [[likely]] {
                if (*p == ',') { ++p; break; }
            } else {
                skip_ws();
                if (p < end_in && *p == ',') { ++p; break; }
                if (p >= end_in || *p != frame.closer) [[unlikely]] {
                    return fail_at(p, end_in, base_in, bom, validate_utf8,
                                   "expected ',' or closing delimiter in container", err);
                }
            }
            if (frame.recording && frame.field_idx > 0u && member_wire_start < safe_end) {
                const size_t clen = static_cast<size_t>((p + 1u) - member_wire_start);
                if (clen <= 8u) {
                    core::DepthShape& sh = shapes[frame.shape_slot];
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
        }
        if (frame.closer == '\0') {
            skip_ws();
            if (p != end_in) [[unlikely]] {
                return fail_at(p, end_in, base_in, bom, validate_utf8, "trailing tokens after root", err);
            }
            if constexpr (BuildTape) {
                tb->commit_raw_batch(out);
                tb->finish();
            }
            return true;
        }
    }
}

} // namespace

Result<void> validate_strict_brace(std::string_view raw_input, BraceParseOptions opts) noexcept {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    if (!run_brace_dom<false>(input, bom, opts.max_depth, opts.validate_utf8, nullptr, err)) return err;
    return {};
}

Result<void> parse_strict_brace_dom(
    Document& doc, std::string_view raw_input, BraceParseOptions opts, Format fmt) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(input);
    TapeBuilder tb(doc, fmt, input.data(), input.size(), max_brace_tape_nodes(input.size(), opts.max_depth));
    if (!run_brace_dom<true>(input, bom, opts.max_depth, opts.validate_utf8, &tb, err)) return err;
    return {};
}

} // namespace flexser::core::brace_detail
