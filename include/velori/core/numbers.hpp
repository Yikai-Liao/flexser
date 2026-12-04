// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/numbers.hpp — Single-Authority Numeric Validation, SWAR & Eisel-Lemire
// ----------------------------------------------------------------------------
// Consolidates ALL numeric lexing, validation, parsing, and formatting:
//   1. Strict RFC 8259 JSON number classifier & Config underscore-number lexer
//   2. Lemire 8-digit SWAR integer fold (`parse_u64`, `parse_i64`) + `in_range`
//   3. Self-contained `consteval`-table Eisel-Lemire 128-bit fast float parser
//   4. 200-byte Radix-100 integer formatter & type-preserving fast float writer
// ============================================================================

#include "macros.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::num {

[[nodiscard]] constexpr std::string_view trim_ascii(std::string_view s) noexcept {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && static_cast<uint8_t>(s[b]) <= 0x20u) ++b;
    while (e > b && static_cast<uint8_t>(s[e - 1]) <= 0x20u) --e;
    return s.substr(b, e - b);
}

enum class NumLexKind : uint8_t { Invalid = 0, Int = 1, Float = 2 };

namespace detail {

struct JsonDecimal {
    uint64_t coefficient = 0;
    uint32_t fraction = 0;
    bool exponent = false;
};

// Strict RFC 8259 Section 6 JSON number grammar:
//   Rejects leading zeros (`007`), leading `+`, dates (`2026-12-03`), IPv4 (`127.0.0.1`).
[[nodiscard]] VELORI_AINLINE NumLexKind scan_json_number(
    const char* p, size_t len, JsonDecimal* decimal = nullptr) noexcept {
    if (len == 0) return NumLexKind::Invalid;
    size_t i = 0;
    if (p[0] == '-') {
        if (len == 1) return NumLexKind::Invalid;
        i = 1;
    }
    if (p[i] == '0') {
        ++i;
        if (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) return NumLexKind::Invalid;
    } else if (static_cast<uint8_t>(p[i] - '1') <= 8u) {
        do {
            if (decimal) decimal->coefficient = decimal->coefficient * 10u + static_cast<uint8_t>(p[i] - '0');
            ++i;
        } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
    } else {
        return NumLexKind::Invalid;
    }
    if (i == len) return NumLexKind::Int;

    bool is_flt = false;
    if (p[i] == '.') {
        is_flt = true;
        ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return NumLexKind::Invalid;
        const size_t first = i;
        do {
            if (decimal) decimal->coefficient = decimal->coefficient * 10u + static_cast<uint8_t>(p[i] - '0');
            ++i;
        } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
        if (decimal) decimal->fraction = static_cast<uint32_t>(i - first);
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        if (decimal) decimal->exponent = true;
        is_flt = true;
        ++i;
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return NumLexKind::Invalid;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) ++i;
    }
    return (i == len) ? (is_flt ? NumLexKind::Float : NumLexKind::Int) : NumLexKind::Invalid;
}

// Validate JSON's spelling while accumulating short decimal operands. The
// standard conversion handles exponents, long representations and other modes.
template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_number(std::string_view token, T& out) noexcept {
    constexpr bool integral = std::is_integral_v<T>;
    constexpr bool ieee = (std::same_as<T, float> || std::same_as<T, double>)
        && std::numeric_limits<T>::is_iec559 && FLT_EVAL_METHOD == 0;
    auto compatible = [](NumLexKind kind) {
        return kind != NumLexKind::Invalid && (!integral || kind == NumLexKind::Int);
    };
    const auto* data = token.data();
    const auto size = token.size();
    if constexpr (std::is_unsigned_v<T>) {
        if (!token.empty() && token.front() == '-') return false;
    }
    if ((integral || ieee) && size <= static_cast<size_t>(std::min(19, std::numeric_limits<T>::digits10))) {
        JsonDecimal dec;
        if (!compatible(scan_json_number(data, size, &dec))) return false;
        const bool negative = token.front() == '-';
        if constexpr (integral) {
            const auto magnitude = static_cast<T>(dec.coefficient);
            out = negative ? static_cast<T>(-magnitude) : magnitude;
            return true;
        } else if constexpr (ieee) {
            if (!dec.exponent && std::fegetround() == FE_TONEAREST) {
                static constexpr auto powers = [] {
                    std::array<T, std::numeric_limits<T>::digits10> values{};
                    values[0] = 1;
                    for (size_t i = 1; i < values.size(); ++i) values[i] = values[i - 1] * 10;
                    return values;
                }();
                // Both operands are exact in T, so the division rounds once.
                const T magnitude = static_cast<T>(dec.coefficient) / powers[dec.fraction];
                out = negative ? -magnitude : magnitude;
                return true;
            }
        }
    } else if (!compatible(scan_json_number(data, size))) {
        return false;
    }
    T parsed{};
    const auto end = token.data() + token.size();
    const auto [last, ec] = std::from_chars(token.data(), end, parsed);
    if (ec != std::errc{} || last != end) return false;
    out = parsed;
    return true;
}

} // namespace detail

[[nodiscard]] VELORI_AINLINE NumLexKind classify_rfc8259_number(const char* p, size_t len) noexcept {
    return detail::scan_json_number(p, len);
}

namespace detail {

[[nodiscard]] constexpr bool consume_digits_with_underscores(
    const char* p, size_t len, size_t& pos) noexcept {
    if (pos >= len || static_cast<uint8_t>(p[pos] - '0') > 9u) return false;
    ++pos;
    while (pos < len) {
        const char c = p[pos];
        if (static_cast<uint8_t>(c - '0') <= 9u) {
            ++pos;
        } else if (c == '_') {
            if (pos + 1u >= len || static_cast<uint8_t>(p[pos + 1u] - '0') > 9u) return false;
            pos += 2u;
        } else {
            break;
        }
    }
    return true;
}

// Wojciech Mula / Daniel Lemire 3-multiply little-endian 8-digit SWAR fold.
[[nodiscard]] VELORI_AINLINE uint64_t fold_8_digits_le(uint64_t w) noexcept {
    uint64_t v = w - 0x3030303030303030ULL;
    v = ((v * 2561ULL) >> 8) & 0x00FF00FF00FF00FFULL;
    v = ((v * 6553601ULL) >> 16) & 0x0000FFFF0000FFFFULL;
    return (v * 42949672960001ULL) >> 32;
}

[[nodiscard]] VELORI_AINLINE bool all_8_ascii_digits(uint64_t w) noexcept {
    const uint64_t sub = w - 0x3030303030303030ULL;
    const uint64_t add = w + 0x4646464646464646ULL;
    return ((sub | add) & 0x8080808080808080ULL) == 0;
}

struct U128 { uint64_t hi; uint64_t lo; };

[[nodiscard]] constexpr U128 mul_u64_u64(uint64_t a, uint64_t b) noexcept {
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 p = static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b);
    return U128{static_cast<uint64_t>(p >> 64), static_cast<uint64_t>(p)};
#else
    const uint64_t a_lo = static_cast<uint32_t>(a), a_hi = a >> 32;
    const uint64_t b_lo = static_cast<uint32_t>(b), b_hi = b >> 32;
    const uint64_t p0 = a_lo * b_lo;
    const uint64_t p1 = a_lo * b_hi;
    const uint64_t p2 = a_hi * b_lo;
    const uint64_t p3 = a_hi * b_hi;
    const uint64_t mid = (p0 >> 32) + static_cast<uint32_t>(p1) + static_cast<uint32_t>(p2);
    const uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    const uint64_t lo = (mid << 32) | static_cast<uint32_t>(p0);
    return U128{hi, lo};
#endif
}

struct Pow5Entry {
    uint64_t hi;
    int32_t exp2;
};

inline constexpr int kMinDecExp = -342;
inline constexpr int kMaxDecExp = 308;
inline constexpr size_t kPow5Count = static_cast<size_t>(kMaxDecExp - kMinDecExp + 1);

inline constexpr std::array<Pow5Entry, kPow5Count> kPow5Table = []() consteval {
    std::array<Pow5Entry, kPow5Count> tbl{};
    tbl[static_cast<size_t>(0 - kMinDecExp)] = Pow5Entry{uint64_t{1} << 63, 0};

    {
        uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
        int32_t e2 = 0;
        for (int q = 1; q <= kMaxDecExp; ++q) {
            const U128 m0 = mul_u64_u64(w0, 5);
            const U128 m1 = mul_u64_u64(w1, 5);
            const U128 m2 = mul_u64_u64(w2, 5);
            const uint64_t r0 = m0.lo;
            const uint64_t r1 = m1.lo + m0.hi;
            const uint64_t c1 = (r1 < m0.hi) ? 1ULL : 0ULL;
            const uint64_t r2 = m2.lo + m1.hi + c1;
            const uint64_t c2 = (r2 < m2.lo || (c1 && r2 == m2.lo)) ? 1ULL : 0ULL;
            const uint64_t r3 = m2.hi + c2;
            const int shift = 64 - std::countl_zero(r3);
            e2 += shift;
            w2 = (r3 << (64 - shift)) | (r2 >> shift);
            w1 = (r2 << (64 - shift)) | (r1 >> shift);
            w0 = (r1 << (64 - shift)) | (r0 >> shift);
            const uint64_t rounded = w2 + (w1 >> 63);
            tbl[static_cast<size_t>(q - kMinDecExp)] =
                (rounded == 0) ? Pow5Entry{uint64_t{1} << 63, e2 + 1} : Pow5Entry{rounded, e2};
        }
    }
    {
        uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
        int32_t e2 = 0;
        for (int q = -1; q >= kMinDecExp; --q) {
            uint32_t limbs[6] = {
                static_cast<uint32_t>(w2 >> 32), static_cast<uint32_t>(w2),
                static_cast<uint32_t>(w1 >> 32), static_cast<uint32_t>(w1),
                static_cast<uint32_t>(w0 >> 32), static_cast<uint32_t>(w0)
            };
            uint64_t rem = static_cast<uint64_t>(limbs[0]) >> 30;
            uint32_t q_limbs[6]{};
            for (int k = 0; k < 6; ++k) {
                const uint32_t next_bits = (k + 1 < 6) ? (limbs[k + 1] >> 30) : 0u;
                const uint64_t cur64 = (rem << 32) | ((limbs[k] << 2) | next_bits);
                q_limbs[k] = static_cast<uint32_t>(cur64 / 5ULL);
                rem = cur64 % 5ULL;
            }
            e2 -= 2;
            w2 = (static_cast<uint64_t>(q_limbs[0]) << 32) | q_limbs[1];
            w1 = (static_cast<uint64_t>(q_limbs[2]) << 32) | q_limbs[3];
            w0 = (static_cast<uint64_t>(q_limbs[4]) << 32) | q_limbs[5];
            if ((w2 >> 63) == 0) {
                e2 -= 1;
                w2 = (w2 << 1) | (w1 >> 63);
                w1 = (w1 << 1) | (w0 >> 63);
                w0 = (w0 << 1) | (((rem * 2ULL) >= 5ULL) ? 1ULL : 0ULL);
            }
            const uint64_t rounded = w2 + (w1 >> 63);
            tbl[static_cast<size_t>(q - kMinDecExp)] =
                (rounded == 0) ? Pow5Entry{uint64_t{1} << 63, e2 + 1} : Pow5Entry{rounded, e2};
        }
    }
    return tbl;
}();

[[nodiscard]] inline bool fallback_parse_f64(const char* p, size_t len, double& out) noexcept {
#if defined(__APPLE__) && defined(_LIBCPP_VERSION) && (_LIBCPP_VERSION < 170000)
    char stack_buf[128];
    if (len >= sizeof(stack_buf)) return false;
    std::memcpy(stack_buf, p, len);
    stack_buf[len] = '\0';
    char* endp = nullptr;
    out = std::strtod(stack_buf, &endp);
    return endp == stack_buf + len;
#else
    auto [ptr, ec] = std::from_chars(p, p + len, out);
    return ec == std::errc{} && ptr == p + len;
#endif
}

[[nodiscard]] inline bool parse_special_float(std::string_view rem, bool neg, double& out) noexcept {
    if (rem == "inf" || rem == ".inf" || rem == ".Inf" || rem == ".INF") {
        out = neg ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
        return true;
    }
    if (rem == "nan" || rem == ".nan" || rem == ".NaN" || rem == ".NAN") {
        out = std::numeric_limits<double>::quiet_NaN();
        return true;
    }
    return false;
}

// Eisel-Lemire 128-bit fixed-point conversion (`mant != 0`, `1 <= digits <= 19`).
// Returns `false` ONLY on the `<0.3%` ambiguous boundary cases requiring `fallback_parse_f64`.
[[nodiscard]] VELORI_AINLINE bool eisel_lemire_convert(
    uint64_t mant, int digits, int32_t exp10, bool neg, double& out) noexcept {
    static constexpr double kExactPow10[23] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    if (digits <= 15 && exp10 >= 0 && exp10 <= 22) {
        const double dval = static_cast<double>(mant) * kExactPow10[exp10];
        out = neg ? -dval : dval;
        return true;
    }
    if (exp10 < kMinDecExp || exp10 > kMaxDecExp) [[unlikely]] return false;

    const int lz = std::countl_zero(mant);
    const auto& p5 = kPow5Table[static_cast<size_t>(exp10 - kMinDecExp)];
    const U128 prod = mul_u64_u64(mant << lz, p5.hi);

    const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
    const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
    int32_t biased_exp = (exp10 + p5.exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;

    if (biased_exp <= 0 || biased_exp >= 2046) [[unlikely]] return false;
    const uint64_t low11 = z_hi & 0x7FFULL;
    if ((z_hi & 0x3FFULL) >= 0x3FEULL || (low11 >= 0x3FFULL && low11 <= 0x401ULL)) [[unlikely]] {
        return false;
    }

    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        if (++biased_exp >= 2047) [[unlikely]] return false;
    }
    const uint64_t ieee_bits =
        (neg ? (uint64_t{1} << 63) : 0ULL) |
        (static_cast<uint64_t>(biased_exp) << 52) |
        (mant53 & ((uint64_t{1} << 52) - 1u));
    out = std::bit_cast<double>(ieee_bits);
    return true;
}

[[nodiscard]] inline std::optional<uint64_t> parse_u64_long_or_prefixed(std::string_view sv) noexcept {
    int base = 10;
    if (sv.size() > 2u && sv[0] == '0') {
        const char bch = static_cast<char>(sv[1] | 0x20);
        if (bch == 'x')      { base = 16; sv.remove_prefix(2); }
        else if (bch == 'b') { base = 2;  sv.remove_prefix(2); }
        else if (bch == 'o') { base = 8;  sv.remove_prefix(2); }
    }
    char clean[96];
    if (sv.empty() || sv.size() >= sizeof(clean)) return std::nullopt;
    size_t clen = 0;
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '_') {
            if (i == 0 || i + 1u == sv.size() || sv[i - 1u] == '_' || sv[i + 1u] == '_') return std::nullopt;
            continue;
        }
        clean[clen++] = sv[i];
    }
    uint64_t out = 0;
    auto [ptr, ec] = std::from_chars(clean, clean + clen, out, base);
    return (ec == std::errc{} && ptr == clean + clen) ? std::optional<uint64_t>(out) : std::nullopt;
}

} // namespace detail

// Config-format numeric classifier (TOML / YAML / INI).
[[nodiscard]] VELORI_AINLINE NumLexKind classify_config_number(std::string_view sv) noexcept {
    if (sv.empty()) return NumLexKind::Invalid;
    const char* p = sv.data();
    const size_t len = sv.size();
    size_t i = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
    if (i == len || !detail::consume_digits_with_underscores(p, len, i)) return NumLexKind::Invalid;
    if (i == len) return NumLexKind::Int;

    bool is_flt = false;
    if (p[i] == '.') {
        is_flt = true;
        if (!detail::consume_digits_with_underscores(p, len, ++i)) return NumLexKind::Invalid;
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        is_flt = true;
        ++i;
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (!detail::consume_digits_with_underscores(p, len, i)) return NumLexKind::Invalid;
    }
    return (i == len) ? (is_flt ? NumLexKind::Float : NumLexKind::Int) : NumLexKind::Invalid;
}

// Fast padded SWAR u64 parser when `p + 16 <= buf_end` is guaranteed.
[[nodiscard]] VELORI_AINLINE bool parse_u64_swar_padded(
    const char* p, size_t len, uint64_t& out) noexcept {
    if (len == 0) [[unlikely]] return false;
    if constexpr (std::endian::native == std::endian::little) {
        if (len <= 8u) [[likely]] {
            uint64_t w = 0;
            std::memcpy(&w, p, 8);
            const uint32_t shift = static_cast<uint32_t>((8u - len) * 8u);
            const uint64_t pad = (shift == 0u) ? 0ULL : (0x3030303030303030ULL >> (len * 8u));
            const uint64_t aligned = (w << shift) | pad;
            if (!detail::all_8_ascii_digits(aligned)) [[unlikely]] return false;
            out = detail::fold_8_digits_le(aligned);
            return true;
        }
        if (len <= 16u) {
            uint64_t w0 = 0, w1 = 0;
            std::memcpy(&w0, p, 8);
            if (!detail::all_8_ascii_digits(w0)) [[unlikely]] return false;
            const uint64_t hi_v = detail::fold_8_digits_le(w0);
            const size_t rem = len - 8u;
            std::memcpy(&w1, p + 8, 8);
            const uint32_t shift = static_cast<uint32_t>((8u - rem) * 8u);
            const uint64_t pad = (shift == 0u) ? 0ULL : (0x3030303030303030ULL >> (rem * 8u));
            const uint64_t aligned1 = (w1 << shift) | pad;
            if (!detail::all_8_ascii_digits(aligned1)) [[unlikely]] return false;
            static constexpr uint64_t kPow10[9] = {
                1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL, 100000000ULL
            };
            out = hi_v * kPow10[rem] + detail::fold_8_digits_le(aligned1);
            return true;
        }
    }
    auto [ptr, ec] = std::from_chars(p, p + len, out, 10);
    return ec == std::errc{} && ptr == p + len;
}

[[nodiscard]] inline std::optional<uint64_t> parse_u64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
    if (sv.empty()) return std::nullopt;
    const char* p = sv.data();
    const size_t len = sv.size();

    if constexpr (std::endian::native == std::endian::little) {
        if (len == 8u) {
            uint64_t w = 0;
            std::memcpy(&w, p, 8);
            if (detail::all_8_ascii_digits(w)) return detail::fold_8_digits_le(w);
        }
    }
    if (len < 20u && !(len > 2u && p[0] == '0' && (p[1] | 0x20) >= 'b')) [[likely]] {
        uint64_t acc = 0;
        bool has_digit = false;
        for (size_t i = 0; i < len; ++i) {
            const uint8_t d = static_cast<uint8_t>(p[i] - '0');
            if (d <= 9u) {
                acc = acc * 10ULL + d;
                has_digit = true;
            } else if (p[i] == '_' && i > 0 && i + 1u < len &&
                       static_cast<uint8_t>(p[i - 1u] - '0') <= 9u &&
                       static_cast<uint8_t>(p[i + 1u] - '0') <= 9u) {
                continue;
            } else {
                return std::nullopt;
            }
        }
        return has_digit ? std::optional<uint64_t>(acc) : std::nullopt;
    }
    return detail::parse_u64_long_or_prefixed(sv);
}

[[nodiscard]] inline std::optional<int64_t> parse_i64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv.empty()) return std::nullopt;
    bool neg = false;
    if (sv.front() == '-' || sv.front() == '+') {
        neg = (sv.front() == '-');
        sv.remove_prefix(1);
        if (sv.empty() || sv.front() == '+' || sv.front() == '-') return std::nullopt;
    }
    const auto mag = parse_u64(sv);
    if (!mag) return std::nullopt;
    if (neg) {
        constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
        if (*mag > kMaxNeg) return std::nullopt;
        return (*mag == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(*mag);
    }
    if (*mag > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return std::nullopt;
    return static_cast<int64_t>(*mag);
}

// Self-contained Eisel-Lemire 128-bit Fast Float Parser (`parse_f64_raw` + `parse_f64`)
[[nodiscard]] inline bool parse_f64_raw(const char* p, size_t len, double& out) noexcept {
    if (len == 0) [[unlikely]] return false;
    const bool neg = (p[0] == '-');
    size_t i = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
    if (i == len) [[unlikely]] return false;

    uint64_t mant = 0;
    int digits = 0;
    int32_t exp10 = 0;
    bool saw_digit = false;

    while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
        saw_digit = true;
        const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
        if (mant != 0 || d != 0) {
            if (digits >= 19) return detail::fallback_parse_f64(p, len, out);
            mant = mant * 10ULL + d;
            ++digits;
        }
    }
    if (i < len && p[i] == '.') {
        ++i;
        const size_t frac_start = i;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
            --exp10;
            if (mant != 0 || d != 0) {
                if (digits >= 19) return detail::fallback_parse_f64(p, len, out);
                mant = mant * 10ULL + d;
                ++digits;
            }
        }
        if (!saw_digit && i == frac_start) [[unlikely]] return false;
        saw_digit = true;
    }
    if (!saw_digit) [[unlikely]] {
        const size_t sign_off = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
        return detail::parse_special_float(std::string_view(p + sign_off, len - sign_off), neg, out);
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        ++i;
        const bool exp_neg = (i < len && p[i] == '-');
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) [[unlikely]] return false;
        int32_t e_acc = 0;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            if (e_acc < 10000) e_acc = e_acc * 10 + (p[i] - '0');
            ++i;
        }
        exp10 += exp_neg ? -e_acc : e_acc;
    }
    if (i != len) [[unlikely]] return false;
    if (mant == 0) { out = neg ? -0.0 : 0.0; return true; }
    if (detail::eisel_lemire_convert(mant, digits, exp10, neg, out)) [[likely]] return true;
    return detail::fallback_parse_f64(p, len, out);
}

[[nodiscard]] inline std::optional<double> parse_f64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv.empty()) return std::nullopt;
    if (sv.find('_') != std::string_view::npos) [[unlikely]] {
        if (classify_config_number(sv) == NumLexKind::Invalid) return std::nullopt;
        char clean[128];
        if (sv.size() >= sizeof(clean)) return std::nullopt;
        size_t clen = 0;
        for (char c : sv) { if (c != '_') clean[clen++] = c; }
        double v = 0.0;
        return parse_f64_raw(clean, clen, v) ? std::optional<double>(v) : std::nullopt;
    }
    double v = 0.0;
    return parse_f64_raw(sv.data(), sv.size(), v) ? std::optional<double>(v) : std::nullopt;
}

[[nodiscard]] inline std::optional<bool> parse_bool(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv == "true" || sv == "True" || sv == "TRUE" || sv == "1" || sv == "yes" || sv == "on") return true;
    if (sv == "false" || sv == "False" || sv == "FALSE" || sv == "0" || sv == "no" || sv == "off") return false;
    return std::nullopt;
}

template <typename T>
[[nodiscard]] inline std::optional<T> parse_scalar(std::string_view sv) noexcept {
    if constexpr (std::is_same_v<T, bool>) {
        return parse_bool(sv);
    } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        const auto v = parse_i64(sv);
        return (v && std::in_range<T>(*v)) ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
    } else if constexpr (std::is_integral_v<T> && std::is_unsigned_v<T>) {
        const auto v = parse_u64(sv);
        return (v && std::in_range<T>(*v)) ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
    } else if constexpr (std::is_floating_point_v<T>) {
        const auto v = parse_f64(sv);
        return v ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
    } else if constexpr (std::is_same_v<T, std::string_view>) {
        return sv;
    } else if constexpr (std::is_same_v<T, std::string>) {
        return std::string(sv);
    } else {
        return std::nullopt;
    }
}

// ============================================================================
// Breakthrough 3 Write Primitives: 200-Byte Radix-100 LUT & Fast Float Writer
// ============================================================================

inline constexpr std::array<char, 200> kDigitPairs = []() consteval {
    std::array<char, 200> t{};
    for (int i = 0; i < 100; ++i) {
        t[static_cast<size_t>(i * 2)]     = static_cast<char>('0' + (i / 10));
        t[static_cast<size_t>(i * 2 + 1)] = static_cast<char>('0' + (i % 10));
    }
    return t;
}();

VELORI_AINLINE char* write_u64_radix100(char* out, uint64_t v) noexcept {
    if (v < 100ULL) {
        if (v < 10ULL) { *out++ = static_cast<char>('0' + v); return out; }
        std::memcpy(out, &kDigitPairs[static_cast<size_t>(v * 2)], 2);
        return out + 2;
    }
    if (v < 10000ULL) {
        const uint32_t hi = static_cast<uint32_t>(v / 100ULL);
        const uint32_t lo = static_cast<uint32_t>(v % 100ULL);
        if (hi < 10u) {
            *out++ = static_cast<char>('0' + hi);
        } else {
            std::memcpy(out, &kDigitPairs[static_cast<size_t>(hi * 2)], 2);
            out += 2;
        }
        std::memcpy(out, &kDigitPairs[static_cast<size_t>(lo * 2)], 2);
        return out + 2;
    }
    char tmp[24];
    char* p = tmp + 24;
    while (v >= 100ULL) {
        const uint64_t q = v / 100ULL;
        const uint32_t r = static_cast<uint32_t>(v - q * 100ULL);
        v = q;
        p -= 2;
        std::memcpy(p, &kDigitPairs[static_cast<size_t>(r * 2)], 2);
    }
    if (v < 10ULL) {
        *--p = static_cast<char>('0' + v);
    } else {
        p -= 2;
        std::memcpy(p, &kDigitPairs[static_cast<size_t>(v * 2)], 2);
    }
    const size_t n = static_cast<size_t>((tmp + 24) - p);
    std::memcpy(out, p, n);
    return out + n;
}

VELORI_AINLINE char* write_i64_radix100(char* out, int64_t v) noexcept {
    uint64_t uv = static_cast<uint64_t>(v);
    if (v < 0) {
        *out++ = '-';
        uv = uint64_t{0} - uv;
    }
    return write_u64_radix100(out, uv);
}

// Fast shortest-roundtrip float formatter preserving float syntax (`.0` on integral floats)
// so TOML/YAML/JSON roundtrips never silently degrade `double` into `Int`.
template <typename T>
VELORI_AINLINE char* format_f64_into(char* first, char* last, T v, bool toml_nonfinite = false,
                                      bool keep_float_kind = true) noexcept {
    if (!std::isfinite(v)) [[unlikely]] {
        if (toml_nonfinite) {
            if (std::isnan(v)) { std::memcpy(first, "nan", 3); return first + 3; }
            if (v < 0) { std::memcpy(first, "-inf", 4); return first + 4; }
            std::memcpy(first, "inf", 3);
            return first + 3;
        }
        std::memcpy(first, "null", 4);
        return first + 4;
    }
    auto [endp, ec] = std::to_chars(first, last - 2, v);
    if (ec != std::errc{}) return first;
    if (!keep_float_kind) return endp;
    // Ensure `.0` if scientific/decimal point absent (e.g. `1e16` has `'e'`, `9007199254740992` doesn't)
    bool has_dot_or_exp = false;
    for (char* q = first; q < endp; ++q) {
        if (*q == '.' || *q == 'e' || *q == 'E') { has_dot_or_exp = true; break; }
    }
    if (!has_dot_or_exp && endp + 2 <= last) {
        endp[0] = '.'; endp[1] = '0';
        endp += 2;
    }
    return endp;
}

inline void append_int(std::string& out, int64_t v) {
    char buf[24];
    char* e = write_i64_radix100(buf, v);
    out.append(buf, static_cast<size_t>(e - buf));
}

inline void append_uint(std::string& out, uint64_t v) {
    char buf[24];
    char* e = write_u64_radix100(buf, v);
    out.append(buf, static_cast<size_t>(e - buf));
}

inline void append_float(std::string& out, double v) {
    char buf[36];
    char* e = format_f64_into(buf, buf + sizeof(buf), v);
    out.append(buf, static_cast<size_t>(e - buf));
}

} // namespace velori::num
