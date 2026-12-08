// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/shape_cache.hpp — Format-Agnostic Wire-Prefix Shape & Struct Speculation
// ============================================================================

#include "byte_sink.hpp"
#include "document.hpp"
#include "dsl.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "serde.hpp"
#include "simd_scan.hpp"
#include "staging.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::core {

// Single authorities for `RuntimeStructShape::try_decode` safe read-ahead bounds:
// max wire prefix (32B) + quote/delimiter margin + 56B SWAR scan / 64B numeric safe zone <= 104B.
inline constexpr size_t SHAPE_MAX_WIRE_PREFIX = 32u;
inline constexpr size_t SHAPE_SWAR_SCAN_BYTES = 56u;
inline constexpr size_t SAFE_SHAPE_READ_MARGIN = 104u;
static_assert(SAFE_SHAPE_READ_MARGIN >= SHAPE_MAX_WIRE_PREFIX + SHAPE_SWAR_SCAN_BYTES + 2u);
static_assert(SAFE_SHAPE_READ_MARGIN >= SHAPE_MAX_WIRE_PREFIX + dsl::TextCursor::SAFE_ZONE_MARGIN);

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

inline constexpr std::array<bool, 256> kStrictLfStopLut = []() consteval {
    std::array<bool, 256> t{};
    t[static_cast<uint8_t>('\n')] = true;
    return t;
}();

inline constexpr std::array<bool, 256> kNewlineBraceStopLut = []() consteval {
    std::array<bool, 256> t{};
    t[static_cast<uint8_t>('\n')] = true;
    t[static_cast<uint8_t>(',')]  = true;
    t[static_cast<uint8_t>('}')]  = true;
    t[static_cast<uint8_t>(']')]  = true;
    return t;
}();

template <char Delim>
[[nodiscard]] FLEXSER_AINLINE bool scan_num_delim_swar(
    const char*& __restrict p, uint32_t& out_len, NodeKind& out_kind) noexcept {
    const uint32_t neg = (*p == '-') ? 1u : 0u;
    const uint64_t wi = flexser::detail::load_u64_le(p + neg);
    const uint64_t noni = num::detail::swar_non_digit_mask_u64(wi);
    if (noni == 0ULL) [[unlikely]] return false;
    const uint32_t ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
    if (ri == 0u || (ri > 1u && static_cast<uint8_t>(wi) == '0')) [[unlikely]] return false;
    const uint8_t sep = static_cast<uint8_t>(wi >> (ri * 8u));
    const uint32_t ilen = neg + ri;
    if (sep == static_cast<uint8_t>('.')) [[likely]] {
        const char* const pf = p + ilen + 1u;
        const uint64_t wf = flexser::detail::load_u64_le(pf);
        const uint64_t nonf = num::detail::swar_non_digit_mask_u64(wf);
        if (nonf == 0ULL) [[unlikely]] return false;
        const uint32_t rf = static_cast<uint32_t>(std::countr_zero(nonf) >> 3);
        if (rf > 0u && static_cast<uint8_t>(wf >> (rf * 8u)) == static_cast<uint8_t>(Delim)) [[likely]] {
            out_len = ilen + 1u + rf;
            out_kind = NodeKind::Float;
            p = pf + rf + 1u;
            return true;
        }
        return false;
    }
    if (sep == static_cast<uint8_t>(Delim)) {
        out_len = ilen;
        out_kind = NodeKind::Int;
        p += ilen + 1u;
        return true;
    }
    return false;
}

template <const auto& StopLut = dsl::kDefaultStopLut>
[[nodiscard]] FLEXSER_AINLINE bool scan_num_span_swar(
    const char*& __restrict p, uint32_t& out_len, NodeKind& out_kind) noexcept {
    const uint32_t neg = (*p == '-') ? 1u : 0u;
    const uint64_t wi = flexser::detail::load_u64_le(p + neg);
    const uint64_t noni = num::detail::swar_non_digit_mask_u64(wi);
    uint32_t ri = 0u;
    uint8_t nc = 0u;
    if (noni != 0ULL) [[likely]] {
        ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
        nc = static_cast<uint8_t>(wi >> (ri * 8u));
    } else {
        if (static_cast<uint8_t>(wi) == '0') [[unlikely]] return false;
        const uint64_t wi2 = flexser::detail::load_u64_le(p + neg + 8u);
        const uint64_t noni2 = num::detail::swar_non_digit_mask_u64(wi2);
        if (noni2 == 0ULL) [[unlikely]] return false;
        const uint32_t ri2 = static_cast<uint32_t>(std::countr_zero(noni2) >> 3);
        ri = 8u + ri2;
        nc = static_cast<uint8_t>(wi2 >> (ri2 * 8u));
    }
    if (ri == 0u || (ri > 1u && static_cast<uint8_t>(wi) == '0')) [[unlikely]] return false;
    const uint32_t ilen = neg + ri;
    if (nc == static_cast<uint8_t>('.')) {
        const uint64_t wf = flexser::detail::load_u64_le(p + ilen + 1u);
        const uint64_t nonf = num::detail::swar_non_digit_mask_u64(wf);
        if (nonf == 0ULL) [[unlikely]] return false;
        const uint32_t rf = static_cast<uint32_t>(std::countr_zero(nonf) >> 3);
        const uint8_t ncf = static_cast<uint8_t>(wf >> (rf * 8u));
        if (rf > 0u && StopLut[ncf]) [[likely]] {
            out_len = ilen + 1u + rf;
            out_kind = NodeKind::Float;
            p += out_len;
            return true;
        }
        return false;
    }
    if (StopLut[nc]) [[likely]] {
        out_len = ilen;
        out_kind = NodeKind::Int;
        p += ilen;
        return true;
    }
    return false;
}

template <char QuoteChar>
[[nodiscard]] FLEXSER_AINLINE bool scan_clean_quoted_swar(
    const char*& __restrict p, uint32_t& out_len, bool& saw_non_ascii) noexcept {
    const char* const s0 = p;
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    uint64_t hi_acc = 0ULL;
    for (size_t off = 0; off < SHAPE_SWAR_SCAN_BYTES; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t xdel = w ^ (kOne * 0x7Fu);
        const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteChar>(w) | ((xdel - kOne) & ~xdel & kHi);
        if (m == 0ULL) [[likely]] { hi_acc |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (s0[hit] != QuoteChar) [[unlikely]] return false;
        if constexpr (QuoteChar == '\'') {
            if (s0[hit + 1u] == '\'') [[unlikely]] return false;
        }
        if ((hi_acc & kHi) != 0ULL) saw_non_ascii = true;
        out_len = static_cast<uint32_t>(hit);
        p = s0 + hit + 1u;
        return true;
    }
    return false;
}

inline constexpr std::array<bool, 256> kDisallowedPlainFirstLut = []() consteval {
    std::array<bool, 256> t{};
    for (size_t i = 0; i <= 0x20u; ++i) t[i] = true;
    t[0x7Fu] = true;
    for (char c : {'-', '?', ':', ',', '[', ']', '{', '}', '#', '&', '*', '!', '|', '>', '\'', '"', '%', '@', '`', '~'}) {
        t[static_cast<uint8_t>(c)] = true;
    }
    return t;
}();

[[nodiscard]] FLEXSER_AINLINE bool scan_plain_line_swar(
    const char*& __restrict p, uint32_t& out_len, bool& saw_non_ascii) noexcept {
    const char* const s0 = p;
    if (kDisallowedPlainFirstLut[static_cast<uint8_t>(*s0)]) [[unlikely]] return false;
    constexpr uint64_t kOne  = 0x0101010101010101ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    constexpr uint64_t kCol  = kOne * uint8_t(':');
    constexpr uint64_t kHash = kOne * uint8_t('#');
    constexpr uint64_t kDel  = kOne * 0x7Fu;
    uint64_t hi_acc = 0ULL;
    for (size_t off = 0; off < SHAPE_SWAR_SCAN_BYTES; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t lt20 = (w - (kOne * 0x20u)) & ~w & kHi;
        const uint64_t xc = w ^ kCol, xh = w ^ kHash, xd = w ^ kDel;
        uint64_t m = lt20 | ((xc - kOne) & ~xc & kHi) | ((xh - kOne) & ~xh & kHi) | ((xd - kOne) & ~xd & kHi);
        if (m == 0ULL) [[likely]] { hi_acc |= w; continue; }
        const size_t first_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        const size_t first_hit = off + first_w;
        if (s0[first_hit] == '\n') [[likely]] {
            if (first_hit == 0u || s0[first_hit - 1u] == ' ' || s0[first_hit - 1u] == '\t') [[unlikely]] return false;
            if (first_w > 0u) hi_acc |= (w << ((8u - first_w) * 8u));
            if ((hi_acc & kHi) != 0ULL) saw_non_ascii = true;
            out_len = static_cast<uint32_t>(first_hit);
            p = s0 + first_hit;
            return true;
        }
        for (;;) {
            const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
            const size_t hit = off + in_w;
            const char ch = s0[hit];
            if (ch == ':' && s0[hit + 1u] != ' ' && s0[hit + 1u] != '\t' &&
                s0[hit + 1u] != '\n' && s0[hit + 1u] != '\r') {
                m &= (m - 1ULL);
                if (m == 0ULL) break;
                continue;
            }
            if (ch == '#' && hit > 0u && s0[hit - 1u] != ' ' && s0[hit - 1u] != '\t') {
                m &= (m - 1ULL);
                if (m == 0ULL) break;
                continue;
            }
            if (in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
            if (hit == 0u || ch != '\n' || s0[hit - 1u] == ' ' || s0[hit - 1u] == '\t') [[unlikely]] return false;
            if ((hi_acc & kHi) != 0ULL) saw_non_ascii = true;
            out_len = static_cast<uint32_t>(hit);
            p = s0 + hit;
            return true;
        }
        hi_acc |= w;
    }
    return false;
}

struct PlainScalarSpec {
    bool allow_plain = false;
    uint8_t comment_lead = 0;
    bool (*is_plain_string)(const char* s0, uint32_t len) noexcept = nullptr;
};

inline constexpr PlainScalarSpec kQuotedScalarOnly{};

template <typename StrT>
[[nodiscard]] FLEXSER_AINLINE bool assign_clean_slice_reg(
    const char* src, uint32_t len, bool forbid_views, StrT& target) {
    if constexpr (std::same_as<StrT, std::string_view>) {
        if (len > 0u && forbid_views) [[unlikely]] return false;
        target = (len == 0u) ? std::string_view{} : std::string_view(src, len);
        return true;
    } else {
        if (target.size() == len) [[likely]] {
            char* dst = target.data();
            if (len >= 8u && len <= 16u) [[likely]] {
                std::memcpy(dst, src, 8u);
                std::memcpy(dst + len - 8u, src + len - 8u, 8u);
                return true;
            }
            if (len > 0u) std::memcpy(dst, src, len);
            return true;
        }
        target.assign(src, len);
        return true;
    }
}

template <typename AggT>
consteval bool can_stamp_flat_struct() noexcept {
    if constexpr (!reflect::ReflectableAggregate<AggT>) {
        return false;
    } else {
        constexpr size_t N = reflect::field_count_v<AggT>;
        if constexpr (N == 0u || N > 16u) return false;
        else {
            using TieT = decltype(reflect::detail::tie_fields<N>(std::declval<AggT&>()));
            return []<size_t... Is>(std::index_sequence<Is...>) consteval {
                auto ok_one = []<typename F>() consteval {
                    using C = std::remove_cvref_t<F>;
                    using U = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<C&>()))>;
                    return std::same_as<C, U> &&
                           (std::same_as<C, bool> ||
                            (std::is_arithmetic_v<C> && std::endian::native == std::endian::little) ||
                            std::same_as<C, std::string_view> || std::same_as<C, std::string>);
                };
                return (ok_one.template operator()<std::tuple_element_t<Is, TieT>>() && ...);
            }(std::make_index_sequence<N>{});
        }
    }
}

template <typename AggT, PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut>
struct RuntimeStructShape {
    static constexpr size_t N = reflect::field_count_v<AggT>;
    ShapeFieldPred fields[N]{};
    bool valid = false;

    void stamp(std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead) noexcept {
        constexpr auto& names = reflect::field_names_v<AggT>;
        alignas(8) char buf[64]{};
        for (size_t i = 0; i < N; ++i) {
            const std::string_view lead = (i == 0u) ? first_lead : next_lead;
            const std::string_view key = names[i];
            const size_t total = lead.size() + key.size() + kv_sep.size();
            if (total > SHAPE_MAX_WIRE_PREFIX || key.size() > 200u) { valid = false; return; }
            std::memset(buf, 0, 40u);
            if (!lead.empty()) std::memcpy(buf, lead.data(), lead.size());
            std::memcpy(buf + lead.size(), key.data(), key.size());
            if (!kv_sep.empty()) std::memcpy(buf + lead.size() + key.size(), kv_sep.data(), kv_sep.size());
            record_wire_prefix(buf, static_cast<uint8_t>(total), static_cast<uint8_t>(lead.size()),
                               static_cast<uint8_t>(key.size()), fields[i]);
        }
        valid = true;
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool decode_scalar_field(
        const char*& __restrict q, bool forbid_views, bool& saw_non_ascii, F& fref) {
        if constexpr (std::same_as<F, bool>) {
            return dsl::scan_safe_bool<StopLut>(q, fref);
        } else if constexpr (std::is_floating_point_v<F>) {
            double dv = 0.0;
            if (!dsl::scan_safe_f64<StopLut>(q, dv)) [[unlikely]] return false;
            if constexpr (std::same_as<F, float>) {
                if (!std::isfinite(static_cast<float>(dv))) [[unlikely]] return false;
            }
            fref = static_cast<F>(dv);
            return true;
        } else if constexpr (std::is_integral_v<F>) {
            return num::detail::scan_swar_int<StopLut>(q, fref);
        } else {
            const char qc = *q;
            if (qc == '"' || qc == '\'') {
                ++q;
                const char* const s0 = q;
                uint32_t slen = 0u;
                const bool ok = (qc == '"')
                    ? scan_clean_quoted_swar<'"'>(q, slen, saw_non_ascii)
                    : scan_clean_quoted_swar<'\''>(q, slen, saw_non_ascii);
                if (!ok || !StopLut[static_cast<uint8_t>(*q)]) [[unlikely]] return false;
                return assign_clean_slice_reg(s0, slen, forbid_views, fref);
            }
            if constexpr (PlainSpec.allow_plain) {
                const char* const s0 = q;
                if constexpr (PlainSpec.comment_lead != 0u) {
                    const uint8_t b1 = static_cast<uint8_t>(s0[1]);
                    if (static_cast<uint8_t>(*s0) == PlainSpec.comment_lead &&
                        (b1 == PlainSpec.comment_lead || b1 == 0x2Au)) [[unlikely]] return false;
                }
                uint32_t slen = 0u;
                if (!scan_plain_line_swar(q, slen, saw_non_ascii)) [[unlikely]] return false;
                if constexpr (PlainSpec.is_plain_string != nullptr) {
                    if (!PlainSpec.is_plain_string(s0, slen)) [[unlikely]] return false;
                }
                return assign_clean_slice_reg(s0, slen, forbid_views, fref);
            }
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool try_decode(
        const char*& __restrict p, const char* const safe_end,
        bool forbid_views, bool& saw_non_ascii, AggT& obj) const {
        const char* q = p;
        auto refs = reflect::detail::tie_fields<N>(obj);
        const bool ok = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) -> bool {
            auto step_i = [&]<size_t I>() __attribute__((always_inline)) -> bool {
                if (q >= safe_end || !match_wire_prefix(q, fields[I])) [[unlikely]] return false;
                q += fields[I].wire_len;
                return decode_scalar_field(q, forbid_views, saw_non_ascii, std::get<I>(refs));
            };
            return (step_i.template operator()<Is>() && ...);
        }(std::make_index_sequence<N>{});
        if (!ok) [[unlikely]] return false;
        p = q;
        return true;
    }
};

enum class ShapedSeqStep : uint8_t {
    Continue = 0,
    FinishedContainer = 1,
    Stop = 2,
};

// Format-agnostic SWAR delimiter predicate for newline-prefixed record continuations
// (e.g. YAML `\n  - `, Hjson `\n  `, custom line-record separators).
struct LinePrefixCont {
    uint64_t w0 = 0;
    uint64_t mask0 = 0;
    uint8_t total_len = 0;
    uint8_t skip_len = 0;

    void init(const char* pat, size_t total, size_t skip) noexcept {
        total_len = static_cast<uint8_t>(total);
        skip_len = static_cast<uint8_t>(skip);
        if (total <= 8u) {
            w0 = flexser::detail::pack_first8(pat, total);
            mask0 = (total == 8u) ? ~0ULL : ((1ULL << (total * 8u)) - 1ULL);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool try_consume(const char*& q, const char* lim) const noexcept {
        if (total_len <= 8u && static_cast<size_t>(lim - q) >= 8u &&
            ((flexser::detail::load_u64_le(q) ^ w0) & mask0) == 0ULL) [[likely]] {
            q += skip_len;
            return true;
        }
        return false;
    }
};

template <typename AggT>
FLEXSER_AINLINE void rebase_tail_views(AggT& v, const char* tail_buf, size_t tail_cap, const char* real_p) noexcept {
    reflect::for_each_field(v, [&](std::string_view, auto& f, auto) {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(f)>, std::string_view>) {
            if (f.data() >= tail_buf && f.data() <= tail_buf + tail_cap)
                f = std::string_view(real_p + (f.data() - tail_buf), f.size());
        }
    });
}

template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename ObjScopeT, typename AfterStructFn>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_flat_struct_scope(
    const char*& p, const char* safe_end, bool& saw_non_ascii,
    std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead,
    ObjScopeT& obj_scope, AfterStructFn&& after_struct, const char* real_end = nullptr) {
    using ScopeClean = std::remove_cvref_t<ObjScopeT>;
    if constexpr (ScopeClean::kIsStructScope) {
        using AggT = typename ScopeClean::struct_type;
        if constexpr (can_stamp_flat_struct<AggT>()) {
            RuntimeStructShape<AggT, PlainSpec, StopLut> shape{};
            shape.stamp(first_lead, kv_sep, next_lead);
            if (!shape.valid) return false;
            auto step_after = [&](const char*& q, const char* lim) noexcept -> bool {
                if constexpr (std::is_invocable_v<AfterStructFn&, const char*&, const char*>) return after_struct(q, lim);
                else return after_struct(q);
            };
            if (p < safe_end && match_wire_prefix(p, shape.fields[0])) {
                const char* q = p;
                AggT tmp{};
                if (shape.try_decode(q, safe_end, obj_scope.forbid_views, saw_non_ascii, tmp) &&
                    step_after(q, real_end ? real_end : safe_end)) {
                    obj_scope.obj = std::move(tmp);
                    obj_scope.seen_mask = ScopeClean::kAllMask;
                    p = q;
                    return true;
                }
            }
            if (real_end && p < real_end && static_cast<size_t>(real_end - p) < 192u) {
                const size_t rem = static_cast<size_t>(real_end - p);
                alignas(8) char tail_buf[256]{};
                std::memcpy(tail_buf, p, rem);
                const char* q = tail_buf;
                const char* const tend = tail_buf + rem;
                AggT tmp{};
                if (match_wire_prefix(q, shape.fields[0]) &&
                    shape.try_decode(q, tend + 1u, obj_scope.forbid_views, saw_non_ascii, tmp) &&
                    step_after(q, tend)) {
                    rebase_tail_views(tmp, tail_buf, sizeof(tail_buf), p);
                    obj_scope.obj = std::move(tmp);
                    obj_scope.seen_mask = ScopeClean::kAllMask;
                    p += static_cast<size_t>(q - tail_buf);
                    return true;
                }
            }
        }
    }
    return false;
}

template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename ArrScopeT, typename AfterRecordFn>
[[nodiscard]] FLEXSER_AINLINE bool try_drain_shaped_struct_seq(
    const char*& p, const char* safe_end, bool& saw_non_ascii,
    std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead,
    ArrScopeT& arr, AfterRecordFn&& after_record, const char* real_end = nullptr) {
    if constexpr (requires { typename ArrScopeT::elem_type; arr.seq; } &&
                  ArrScopeT::kIsReflectableStructSeqScope) {
        using ElemT = typename ArrScopeT::elem_type;
        if constexpr (can_stamp_flat_struct<ElemT>()) {
            RuntimeStructShape<ElemT, PlainSpec, StopLut> shape{};
            shape.stamp(first_lead, kv_sep, next_lead);
            if (!shape.valid) return false;

            auto step_after = [&](const char*& q, const char* lim) noexcept -> ShapedSeqStep {
                if constexpr (std::is_invocable_v<AfterRecordFn&, const char*&, const char*>) return after_record(q, lim);
                else return after_record(q);
            };

            size_t idx_local = arr.idx;
            while (p < safe_end && match_wire_prefix(p, shape.fields[0])) {
                const char* q = p;
                bool ok_i = false;
                if (idx_local < arr.seq.size()) [[likely]] {
                    ok_i = shape.try_decode(q, safe_end, arr.forbid_views, saw_non_ascii, arr.seq[idx_local]);
                } else {
                    ElemT tmp{};
                    if (shape.try_decode(q, safe_end, arr.forbid_views, saw_non_ascii, tmp)) [[likely]] {
                        arr.seq.push_back(std::move(tmp));
                        ok_i = true;
                    }
                }
                if (!ok_i) [[unlikely]] {
                    if (idx_local < arr.seq.size()) arr.seq[idx_local] = ElemT{};
                    break;
                }
                const ShapedSeqStep step = step_after(q, real_end ? real_end : safe_end);
                if (step == ShapedSeqStep::Stop) [[unlikely]] {
                    if (idx_local < arr.seq.size()) arr.seq[idx_local] = ElemT{};
                    break;
                }
                ++idx_local;
                p = q;
                if (step == ShapedSeqStep::FinishedContainer) { arr.idx = idx_local; return true; }
            }
            if (real_end && p < real_end && static_cast<size_t>(real_end - p) < 192u) {
                alignas(8) char tail_buf[256]{};
                while (p < real_end) {
                    const size_t rem = static_cast<size_t>(real_end - p);
                    if (rem >= 192u) break;
                    std::memset(tail_buf, 0, sizeof(tail_buf));
                    std::memcpy(tail_buf, p, rem);
                    const char* q = tail_buf;
                    const char* const tend = tail_buf + rem;
                    if (!match_wire_prefix(q, shape.fields[0])) break;
                    ElemT tmp{};
                    ElemT* dst = (idx_local < arr.seq.size()) ? &arr.seq[idx_local] : &tmp;
                    if (!shape.try_decode(q, tend + 1u, arr.forbid_views, saw_non_ascii, *dst)) {
                        if (dst != &tmp) *dst = ElemT{};
                        break;
                    }
                    const ShapedSeqStep step = step_after(q, tend);
                    if (step == ShapedSeqStep::Stop) {
                        if (dst != &tmp) *dst = ElemT{};
                        break;
                    }
                    rebase_tail_views(*dst, tail_buf, sizeof(tail_buf), p);
                    if (dst == &tmp) arr.seq.push_back(std::move(tmp));
                    ++idx_local;
                    p += static_cast<size_t>(q - tail_buf);
                    if (step == ShapedSeqStep::FinishedContainer) { arr.idx = idx_local; return true; }
                }
            }
            arr.idx = idx_local;
        }
    }
    return false;
}

inline constexpr auto kIdentByteLut = []() consteval {
    std::array<bool, 256> t{};
    for (size_t c = 0; c < 128u; ++c) t[c] = simd::is_ident_char(static_cast<char>(c));
    return t;
}();

template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename MapScopeT>
[[nodiscard]] FLEXSER_AINLINE bool try_drain_keyed_struct_map(
    const char*& p, const char* safe_end, const char* end, bool& saw_non_ascii,
    std::string_view header_prefix, std::string_view kv_sep,
    size_t bom_base, const char* src_base, MapScopeT& map_scope, Error& err) {
    if constexpr (requires { map_scope.map; }) {
        using MapT = std::remove_cvref_t<decltype(map_scope.map)>;
        using KeyT = typename MapT::key_type;
        using ValT = typename MapT::mapped_type;
        if constexpr (can_stamp_flat_struct<ValT>()) {
            if (header_prefix.empty() || p >= end) return true;
            const size_t hlen = header_prefix.size();
            if constexpr (requires { map_scope.map.reserve(size_t{}); }) {
                if (map_scope.map.empty() && static_cast<size_t>(end - p) >= 256u) {
                    map_scope.map.reserve(std::min<size_t>(static_cast<size_t>(end - p) / 56u + 4u, 65536u));
                }
            }
            RuntimeStructShape<ValT, PlainSpec, StopLut> shape{};
            shape.stamp("", kv_sep, "\n");
            if (!shape.valid) return true;
            const uint64_t hdr_w = (hlen <= 8u) ? flexser::detail::pack_first8(header_prefix.data(), hlen) : 0ULL;
            const uint64_t hdr_m = (hlen == 8u) ? ~0ULL : ((hlen < 8u) ? ((1ULL << (hlen * 8u)) - 1ULL) : 0ULL);
            alignas(8) char tail_buf[256]{};
            while (p < end && *p == '\n') ++p;
            while (p < end) {
                const size_t rem_bytes = static_cast<size_t>(end - p);
                if (rem_bytes <= hlen + 2u) break;
                const bool use_tail = (rem_bytes < 160u);
                const char* buf_p = p;
                const char* buf_safe = safe_end;
                const char* buf_end = end;
                if (use_tail) [[unlikely]] {
                    std::memset(tail_buf, 0, sizeof(tail_buf));
                    std::memcpy(tail_buf, p, rem_bytes);
                    buf_p = tail_buf;
                    buf_end = tail_buf + rem_bytes;
                    buf_safe = buf_end + 1u;
                }
                const bool hdr_ok = (hlen <= 8u)
                    ? (((flexser::detail::load_u64_le(buf_p) ^ hdr_w) & hdr_m) == 0ULL)
                    : (std::memcmp(buf_p, header_prefix.data(), hlen) == 0);
                if (!hdr_ok) break;
                const char* const bk0 = buf_p + hlen;
                if constexpr (std::same_as<KeyT, std::string_view>) {
                    if (map_scope.forbid_views) break;
                }
                auto fix_views_if_tail = [&](ValT& v) __attribute__((always_inline)) {
                    if (use_tail) [[unlikely]] rebase_tail_views(v, tail_buf, sizeof(tail_buf), p);
                };

                size_t klen = 0u;
                const char* q = nullptr;
                if constexpr (requires { map_scope.reuse_active; }) {
                    if (map_scope.reuse_active) [[likely]] {
                        bool dup = false;
                        ReuseVal* slot_p = nullptr;
                        const KeyT* kp = nullptr;
                        ValT* vp = map_scope.try_match_wire_bracket_key(
                            bk0, static_cast<size_t>(buf_end - bk0), !use_tail, klen, dup, slot_p, &kp);
                        if (vp) [[likely]] {
                            q = bk0 + klen + 2u;
                        } else {
                            const char* bkend = bk0;
                            while (bkend < buf_end && kIdentByteLut[static_cast<uint8_t>(*bkend)]) ++bkend;
                            if (bkend == bk0 || bkend + 1 >= buf_end || bkend[0] != ']' || bkend[1] != '\n') break;
                            klen = static_cast<size_t>(bkend - bk0);
                            q = bkend + 2u;
                            vp = map_scope.lookup_reused(bk0, klen, !use_tail, dup, slot_p, &kp);
                        }
                        if (vp) [[likely]] {
                            if (dup) [[unlikely]] {
                                err = Error{ErrorCode::InvalidSyntax, bom_base + static_cast<size_t>(p - src_base), "duplicate TOML table"};
                                return false;
                            }
                            if (!shape.try_decode(q, buf_safe, map_scope.forbid_views, saw_non_ascii, *vp) ||
                                q >= buf_end || *q != '\n') [[unlikely]] {
                                *vp = ValT{};
                                break;
                            }
                            const char* q_next = q + 1u;
                            while (q_next < buf_end && *q_next == '\n') ++q_next;
                            if (q_next < buf_end && *q_next != '[') [[unlikely]] {
                                *vp = ValT{};
                                break;
                            }
                            fix_views_if_tail(*vp);
                            if constexpr (std::same_as<KeyT, std::string_view>) {
                                *const_cast<KeyT*>(kp) = std::string_view(p + hlen, klen);
                            }
                            map_scope.mark_reused_visited(slot_p);
                            p += static_cast<size_t>(q_next - buf_p);
                            continue;
                        }
                        map_scope.flush_unvisited();
                    }
                }

                if (!q) {
                    const char* bkend = bk0;
                    while (bkend < buf_end && kIdentByteLut[static_cast<uint8_t>(*bkend)]) ++bkend;
                    if (bkend == bk0 || bkend + 1 >= buf_end || bkend[0] != ']' || bkend[1] != '\n') break;
                    klen = static_cast<size_t>(bkend - bk0);
                    q = bkend + 2u;
                }
                const char* const real_k0 = p + hlen;
                const std::string_view ksv(real_k0, klen);

                ValT tmp{};
                if (!shape.try_decode(q, buf_safe, map_scope.forbid_views, saw_non_ascii, tmp) ||
                    q >= buf_end || *q != '\n') break;
                const char* q_next = q + 1u;
                while (q_next < buf_end && *q_next == '\n') ++q_next;
                if (q_next < buf_end && *q_next != '[') break;
                fix_views_if_tail(tmp);
                bool inserted = false;
                if constexpr (std::same_as<KeyT, std::string_view>) {
                    inserted = map_scope.map.try_emplace(ksv, std::move(tmp)).second;
                } else {
                    inserted = map_scope.map.try_emplace(KeyT(real_k0, klen), std::move(tmp)).second;
                }
                if (!inserted) {
                    err = Error{ErrorCode::InvalidSyntax, bom_base + static_cast<size_t>(p - src_base), "duplicate TOML table"};
                    return false;
                }
                p += static_cast<size_t>(q_next - buf_p);
            }
        }
    }
    return true;
}

} // namespace flexser::core
