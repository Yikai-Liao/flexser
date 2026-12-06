// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/shape_cache.hpp — Format-Agnostic Wire-Prefix Shape & Struct Speculation
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. `WireShapeCache` (`ShapeFieldPred` / `DepthShape`): learns up to 32B
//          inter-value wire prefixes (`w0..w_tail`) + optimistic `NodeKind`
//          hints from Record #0 so homogeneous records across JSON, JSON5,
//          Hjson, TOML, YAML, and INI verify indentation, delimiters, and keys
//          in 1-2 64-bit `XOR` instructions with O(0) duplicate-key re-checks.
//       2. `RuntimeStructShape<AggT, ...>`: stamps C++20 reflected field names
//          with runtime indentation and `KeyValSep` (`": "`, `" = "`, `":"`)
//          once per container scope (~15 ns) and decodes directly into `AggT`
//          fields via shared SWAR scalar micro-kernels, requiring zero custom
//          fast-path adaptation in downstream `formats/*.hpp` bindings.
//   - Caller obligations: Grammar drivers pass `safe_end = end - 64` to the
//     scope-level combinators (`try_decode_flat_struct_scope`,
//     `try_drain_shaped_struct_seq`, `try_drain_keyed_struct_map`) so internal
//     sink traits (`kIsStructScope`, `RuntimeStructShape`) stay hidden in `core/`.
//   - Failure semantics: Returns `false` without side effects on any wire
//     deviation (comments, escapes, out-of-order/missing keys, multiline
//     continuations, or `< 64B` buffer tail) so callers resume cleanly.
// ============================================================================

#include "byte_sink.hpp"
#include "serde.hpp"
#include "dsl.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "simd_scan.hpp"
#include "document.hpp"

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

// ============================================================================
// 1. Universal Inter-Value Wire-Prefix Descriptors (`ShapeFieldPred`, `DepthShape`)
// ============================================================================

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

// Requires at least 8 readable bytes starting at `prefix_p` (guaranteed when `prefix_p < safe_end`
// or when stamping from a zero-padded stack buffer of size `>= 40`).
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

// ============================================================================
// 2. Shared SWAR Scalar Span & Value Micro-Kernels (Safe Zone `p < end - 64`)
// ============================================================================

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

template <const auto& StopLut = dsl::kDefaultStopLut>
[[nodiscard]] FLEXSER_AINLINE bool scan_int_span_swar(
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
    if (!StopLut[static_cast<uint8_t>(p[ilen])]) [[unlikely]] return false;
    out_len = ilen;
    p += ilen;
    return true;
}

template <const auto& StopLut = dsl::kDefaultStopLut>
[[nodiscard]] FLEXSER_AINLINE bool scan_float_span_swar(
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
        if (StopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
        return false;
    }
    if (StopLut[static_cast<uint8_t>(nc)]) {
        out_len = ilen;
        out_kind = NodeKind::Int;
        p += ilen;
        return true;
    }
    return false;
}

template <const auto& StopLut = dsl::kDefaultStopLut>
[[nodiscard]] FLEXSER_AINLINE bool scan_num_span_swar(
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
    if (StopLut[static_cast<uint8_t>(nc)]) [[likely]] {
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
        if (StopLut[static_cast<uint8_t>(p[flen])]) [[likely]] {
            out_len = flen;
            out_kind = NodeKind::Float;
            p += flen;
            return true;
        }
    }
    return false;
}

// Scans an unescaped `"..."` or `'...'` literal up to 56B inside `safe_end` (`p` points AFTER opening quote).
// Also rejects `0x7F` (DEL) so TOML/YAML control-char rules are strictly preserved.
template <char QuoteChar>
[[nodiscard]] FLEXSER_AINLINE bool scan_clean_quoted_swar(
    const char*& __restrict p, uint32_t& out_len, bool& saw_non_ascii) noexcept {
    const char* const s0 = p;
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    uint64_t hi_acc = 0ULL;
    for (size_t off = 0; off < 56u; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t xdel = w ^ (kOne * 0x7Fu);
        const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteChar>(w) | ((xdel - kOne) & ~xdel & kHi);
        if (m == 0ULL) [[likely]] { hi_acc |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (s0[hit] != QuoteChar) [[unlikely]] return false;
        if constexpr (QuoteChar == '\'') {
            // Guard YAML `''` escaped single quote and TOML `'''` multiline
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

// Scans a single-line unquoted plain scalar (`in-block` YAML 1.2 / Hjson / INI) up to `'\n'` within `safe_end`.
// Leaves `p` pointing AT `'\n'` so the next field's `\n...` wire prefix matches seamlessly!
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
    for (size_t off = 0; off < 56u; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t lt20 = (w - (kOne * 0x20u)) & ~w & kHi;
        const uint64_t xc = w ^ kCol;
        const uint64_t xh = w ^ kHash;
        const uint64_t xd = w ^ kDel;
        const uint64_t m = lt20 | ((xc - kOne) & ~xc & kHi) | ((xh - kOne) & ~xh & kHi) | ((xd - kOne) & ~xd & kHi);
        if (m == 0ULL) [[likely]] { hi_acc |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (hit == 0u || s0[hit] != '\n' || s0[hit - 1u] == ' ') [[unlikely]] return false;
        if ((hi_acc & kHi) != 0ULL) saw_non_ascii = true;
        out_len = static_cast<uint32_t>(hit);
        p = s0 + hit;
        return true;
    }
    return false;
}

// Format-agnostic plain-line scalar traits supplied by a dialect when unquoted strings are permitted.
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

// ============================================================================
// 3. `RuntimeStructShape<AggT>` — Format-Agnostic Optimistic Struct Decoder
// ============================================================================

template <typename AggT>
consteval bool can_stamp_flat_struct() noexcept {
    if constexpr (!reflect::ReflectableAggregate<AggT>) {
        return false;
    } else {
        constexpr size_t N = reflect::field_count_v<AggT>;
        if constexpr (N == 0u || N > 16u) {
            return false;
        } else {
            using TieT = decltype(reflect::detail::tie_fields<N>(std::declval<AggT&>()));
            return []<size_t... Is>(std::index_sequence<Is...>) consteval {
                auto ok_one = []<typename F>() consteval {
                    using C = std::remove_cvref_t<F>;
                    using U = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<C&>()))>;
                    if constexpr (!std::same_as<C, U>) return false;
                    return std::same_as<C, bool> ||
                           (std::is_arithmetic_v<C> && std::endian::native == std::endian::little) ||
                           std::same_as<C, std::string_view> ||
                           std::same_as<C, std::string>;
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

    // Stamps `fields[0..N-1]` once on the stack:
    //   field 0: `first_lead + name[0] + kv_sep`
    //   field i: `next_lead  + name[i] + kv_sep`
    void stamp(std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead) noexcept {
        constexpr auto& names = reflect::field_names_v<AggT>;
        alignas(8) char buf[64]{};
        for (size_t i = 0; i < N; ++i) {
            const std::string_view lead = (i == 0u) ? first_lead : next_lead;
            const std::string_view key = names[i];
            const size_t total = lead.size() + key.size() + kv_sep.size();
            if (total > 32u || key.size() > 200u) {
                valid = false;
                return;
            }
            std::memset(buf, 0, 40u);
            if (!lead.empty()) std::memcpy(buf, lead.data(), lead.size());
            std::memcpy(buf + lead.size(), key.data(), key.size());
            if (!kv_sep.empty()) std::memcpy(buf + lead.size() + key.size(), kv_sep.data(), kv_sep.size());
            record_wire_prefix(
                buf,
                static_cast<uint8_t>(total),
                static_cast<uint8_t>(lead.size()),
                static_cast<uint8_t>(key.size()),
                fields[i]);
        }
        valid = true;
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool decode_scalar_field(
        const char*& __restrict q, bool forbid_views, bool& saw_non_ascii, F& fref) {
        if constexpr (std::same_as<F, bool>) {
            const char c = *q;
            if (c != 't' && c != 'f') [[unlikely]] return false;
            const bool is_t = (c == 't');
            const uint64_t w = flexser::detail::load_u64_le(q);
            const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
            const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
            const size_t adv = is_t ? 4u : 5u;
            if (((w ^ exp_w) & msk_w) != 0ULL || !StopLut[static_cast<uint8_t>(q[adv])]) [[unlikely]]
                return false;
            fref = is_t;
            q += adv;
            return true;
        } else if constexpr (std::is_floating_point_v<F>) {
            double dv = 0.0;
            if (!dsl::scan_safe_f64<StopLut>(q, dv)) [[unlikely]] return false;
            if constexpr (std::same_as<F, float>) {
                if (!std::isfinite(static_cast<float>(dv))) [[unlikely]] return false;
            }
            fref = static_cast<F>(dv);
            return true;
        } else if constexpr (std::is_unsigned_v<F>) {
            if (*q == '0') {
                if (!StopLut[static_cast<uint8_t>(q[1])]) [[unlikely]] return false;
                fref = 0;
                ++q;
                return true;
            }
            if (static_cast<uint8_t>(*q - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni != 0ULL) [[likely]] {
                const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                if (!StopLut[static_cast<uint8_t>(q[r])]) [[unlikely]] return false;
                const uint64_t v = num::detail::swar_parse_1_to_8_digits_le(wi, r);
                if (v > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
                fref = static_cast<F>(v);
                q += r;
                return true;
            }
            if constexpr (sizeof(F) == 8u) {
                const uint64_t wi2 = flexser::detail::load_u64_le(q + 8u);
                const uint64_t noni2 = (wi2 | (wi2 - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi2)) & 0x8080808080808080ULL;
                if (noni2 != 0ULL) [[likely]] {
                    const size_t r2 = static_cast<size_t>(std::countr_zero(noni2) >> 3);
                    if (!StopLut[static_cast<uint8_t>(q[8u + r2])]) [[unlikely]] return false;
                    fref = num::detail::swar_parse_1_to_8_digits_le(wi, 8u) * num::detail::kPow10U64_8[r2] +
                           num::detail::swar_parse_1_to_8_digits_le(wi2, r2);
                    q += 8u + r2;
                    return true;
                }
            }
            return false;
        } else if constexpr (std::is_integral_v<F>) {
            const uint32_t neg = (*q == '-') ? 1u : 0u;
            if (!neg && *q == '0') {
                if (!StopLut[static_cast<uint8_t>(q[1])]) [[unlikely]] return false;
                fref = 0;
                ++q;
                return true;
            }
            if (static_cast<uint8_t>(q[neg] - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q + neg);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni != 0ULL) [[likely]] {
                const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                if (!StopLut[static_cast<uint8_t>(q[neg + r])]) [[unlikely]] return false;
                const int64_t v = static_cast<int64_t>(num::detail::swar_parse_1_to_8_digits_le(wi, r));
                const int64_t sv = neg ? -v : v;
                if (sv < static_cast<int64_t>(std::numeric_limits<F>::min()) ||
                    sv > static_cast<int64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
                fref = static_cast<F>(sv);
                q += neg + r;
                return true;
            }
            if constexpr (sizeof(F) == 8u) {
                const uint64_t wi2 = flexser::detail::load_u64_le(q + neg + 8u);
                const uint64_t noni2 = (wi2 | (wi2 - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi2)) & 0x8080808080808080ULL;
                if (noni2 != 0ULL) [[likely]] {
                    const size_t r2 = static_cast<size_t>(std::countr_zero(noni2) >> 3);
                    if (!StopLut[static_cast<uint8_t>(q[neg + 8u + r2])]) [[unlikely]] return false;
                    const uint64_t uv = num::detail::swar_parse_1_to_8_digits_le(wi, 8u) * num::detail::kPow10U64_8[r2] +
                                        num::detail::swar_parse_1_to_8_digits_le(wi2, r2);
                    if (uv > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) [[unlikely]] return false;
                    const int64_t sv = neg ? -static_cast<int64_t>(uv) : static_cast<int64_t>(uv);
                    fref = static_cast<F>(sv);
                    q += neg + 8u + r2;
                    return true;
                }
            }
            return false;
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

// Format-agnostic single-object optimistic struct decoder: hides DirectSink's
// `kIsStructScope`, `RuntimeStructShape`, and `seen_mask` invariants behind a
// single non-destructive step that returns `false` on any complex syntax.
template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename ObjScopeT, typename AfterStructFn>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_flat_struct_scope(
    const char*& p, const char* safe_end, bool& saw_non_ascii,
    std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead,
    ObjScopeT& obj_scope, AfterStructFn&& after_struct) {
    using ScopeClean = std::remove_cvref_t<ObjScopeT>;
    if constexpr (ScopeClean::kIsStructScope) {
        using AggT = typename ScopeClean::struct_type;
        if constexpr (can_stamp_flat_struct<AggT>()) {
            if (p >= safe_end) return false;
            RuntimeStructShape<AggT, PlainSpec, StopLut> shape{};
            shape.stamp(first_lead, kv_sep, next_lead);
            if (!shape.valid || !match_wire_prefix(p, shape.fields[0])) return false;
            const char* q = p;
            AggT tmp{};
            if (!shape.try_decode(q, safe_end, obj_scope.forbid_views, saw_non_ascii, tmp)) return false;
            if (!after_struct(q)) return false;
            obj_scope.obj = std::move(tmp);
            obj_scope.seen_mask = ScopeClean::kAllMask;
            p = q;
            return true;
        }
    }
    return false;
}

// Format-agnostic optimistic struct-sequence drainer: stamps `first_lead`, `kv_sep`, and `next_lead`
// once per array scope, reuses existing `arr.seq` capacity in-place, and hands back the exact cursor
// `p` on the first non-matching record so the caller continues single-pass parsing with zero rollback!
template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename ArrScopeT, typename AfterRecordFn>
[[nodiscard]] FLEXSER_AINLINE bool try_drain_shaped_struct_seq(
    const char*& p, const char* safe_end, bool& saw_non_ascii,
    std::string_view first_lead, std::string_view kv_sep, std::string_view next_lead,
    ArrScopeT& arr, AfterRecordFn&& after_record) {
    if constexpr (requires { typename ArrScopeT::elem_type; arr.seq; } &&
                  ArrScopeT::kIsReflectableStructSeqScope) {
        using ElemT = typename ArrScopeT::elem_type;
        if constexpr (can_stamp_flat_struct<ElemT>()) {
            if (p >= safe_end) return false;
            RuntimeStructShape<ElemT, PlainSpec, StopLut> shape{};
            shape.stamp(first_lead, kv_sep, next_lead);
            if (!shape.valid || !match_wire_prefix(p, shape.fields[0])) return false;

            size_t idx_local = arr.idx;
            size_t seq_sz = arr.seq.size();
            ElemT* seq_data = arr.seq.data();
            while (p < safe_end && match_wire_prefix(p, shape.fields[0])) {
                const char* q = p;
                bool ok_i = false;
                if (idx_local < seq_sz) [[likely]] {
                    ok_i = shape.try_decode(q, safe_end, arr.forbid_views, saw_non_ascii, seq_data[idx_local]);
                } else {
                    ElemT tmp{};
                    if (shape.try_decode(q, safe_end, arr.forbid_views, saw_non_ascii, tmp)) [[likely]] {
                        arr.seq.push_back(std::move(tmp));
                        seq_sz = arr.seq.size();
                        seq_data = arr.seq.data();
                        ok_i = true;
                    }
                }
                if (!ok_i) [[unlikely]] {
                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                    break;
                }
                const ShapedSeqStep step = after_record(q);
                if (step == ShapedSeqStep::Stop) [[unlikely]] {
                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                    break;
                }
                ++idx_local;
                p = q;
                if (step == ShapedSeqStep::FinishedContainer) {
                    arr.idx = idx_local;
                    return true;
                }
            }
            arr.idx = idx_local;
        }
    }
    return false;
}

// Format-agnostic sectioned map drainer (`[prefix.key]\nf0 = v0\n...`):
// Reserves map capacity once, decodes clean flat-struct sections in registers,
// steps locally into `on_complex_section` on any non-clean section or non-flat
// mapped_type, and immediately resumes register draining on subsequent clean sections.
template <PlainScalarSpec PlainSpec = kQuotedScalarOnly, const auto& StopLut = kStrictLfStopLut,
          typename MapScopeT, typename CommitKeyFn, typename ComplexSectionFn>
[[nodiscard]] FLEXSER_AINLINE bool try_drain_keyed_struct_map(
    const char*& p, const char* safe_end, const char* end, bool& saw_non_ascii,
    std::string_view header_prefix, std::string_view kv_sep, bool map_started_empty,
    MapScopeT& map_scope, CommitKeyFn&& commit_key, ComplexSectionFn&& on_complex_section, Error& err) {
    if constexpr (requires { map_scope.map; }) {
        using MapT = std::remove_cvref_t<decltype(map_scope.map)>;
        using KeyT = typename MapT::key_type;
        using ValT = typename MapT::mapped_type;
        if (header_prefix.empty() || p >= end) return true;
        const size_t hlen = header_prefix.size();
        if constexpr (requires { map_scope.map.reserve(size_t{}); }) {
            if (map_scope.map.empty() && static_cast<size_t>(end - p) >= 256u) {
                constexpr size_t kEstBytes = can_stamp_flat_struct<ValT>() ? 56u : 96u;
                map_scope.map.reserve(std::min<size_t>(static_cast<size_t>(end - p) / kEstBytes + 4u, 65536u));
            }
        }
        if constexpr (can_stamp_flat_struct<ValT>()) {
            RuntimeStructShape<ValT, PlainSpec, StopLut> shape{};
            shape.stamp("", kv_sep, "\n");
            bool deferred_tree_sync = map_started_empty;
            while (p < end) {
                while (p < end && *p == '\n') ++p;
                while (shape.valid && p < safe_end && static_cast<size_t>(safe_end - p) > hlen &&
                       std::memcmp(p, header_prefix.data(), hlen) == 0) {
                    const char* const k0 = p + hlen;
                    const char* kend = k0;
                    while (kend < safe_end && simd::is_ident_char(*kend)) ++kend;
                    if (kend == k0 || kend[0] != ']' || kend[1] != '\n') break;
                    const auto klen = static_cast<size_t>(kend - k0);
                    if constexpr (std::same_as<KeyT, std::string_view>) {
                        if (map_scope.forbid_views) break;
                    }
                    const char* q = kend + 2u;
                    ValT tmp{};
                    if (!shape.try_decode(q, safe_end, map_scope.forbid_views, saw_non_ascii, tmp)) break;
                    if (*q != '\n') break;
                    const char* q_next = q + 1u;
                    while (q_next < end && *q_next == '\n') ++q_next;
                    if (q_next < end && *q_next != '[') break;
                    const std::string_view ksv(k0, klen);
                    if (!deferred_tree_sync) {
                        if (!commit_key(ksv, p, err)) return false;
                    }
                    bool inserted = false;
                    if constexpr (std::same_as<KeyT, std::string_view>) {
                        inserted = map_scope.map.try_emplace(ksv, std::move(tmp)).second;
                    } else {
                        inserted = map_scope.map.try_emplace(KeyT(k0, klen), std::move(tmp)).second;
                    }
                    if (!inserted) {
                        // Materialize prior keys so commit_key reports the exact duplicate error
                        for (const auto& kv : map_scope.map) {
                            Error ignore{};
                            (void)commit_key(std::string_view(kv.first), p, ignore);
                        }
                        return commit_key(ksv, p, err);
                    }
                    p = q_next;
                }
                if (p >= end) break;
                if (static_cast<size_t>(end - p) <= hlen || std::memcmp(p, header_prefix.data(), hlen) != 0) break;
                const char* const k0 = p + hlen;
                const char* kend = k0;
                while (kend < end && simd::is_ident_char(*kend)) ++kend;
                if (kend == k0 || kend >= end || *kend != ']') break;
                const int cr = on_complex_section(
                    std::string_view(k0, static_cast<size_t>(kend - k0)), p, kend + 1u,
                    deferred_tree_sync, map_scope, p, err);
                if (cr < 0) return false;
                if (cr == 0) break;
            }
            if (p < end && deferred_tree_sync) {
                for (const auto& kv : map_scope.map) {
                    Error ignore{};
                    (void)commit_key(std::string_view(kv.first), p, ignore);
                }
            }
            return true;
        } else {
            while (p < end) {
                while (p < end && *p == '\n') ++p;
                if (static_cast<size_t>(end - p) <= hlen || std::memcmp(p, header_prefix.data(), hlen) != 0) break;
                const char* const k0 = p + hlen;
                const char* kend = k0;
                while (kend < end && simd::is_ident_char(*kend)) ++kend;
                if (kend == k0 || kend >= end || *kend != ']') break;
                const int cr = on_complex_section(std::string_view(k0, static_cast<size_t>(kend - k0)), p, kend + 1u, false, map_scope, p, err);
                if (cr < 0) return false;
                if (cr == 0) break;
            }
            return true;
        }
    }
    return true;
}

} // namespace flexser::core
