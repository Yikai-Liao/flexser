// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/simd_scan.hpp — Highway-Free Public SWAR + Compiled SIMD Declarations
// ----------------------------------------------------------------------------
// Exposes zero-overhead GPR SWAR bit-parallel helpers inline and routes wide
// 64B Highway vector scans to `libflexser` (`src/core/core_runtime.cpp`) so
// downstream translation units NEVER parse `<hwy/highway.h>`.
// ============================================================================

#include "macros.hpp"
#include "utf8_dfa.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace flexser::simd {

[[nodiscard]] constexpr uint64_t prefix_xor64_swar(uint64_t x) noexcept {
    x ^= x << 1;
    x ^= x << 2;
    x ^= x << 4;
    x ^= x << 8;
    x ^= x << 16;
    x ^= x << 32;
    return x;
}

[[nodiscard]] constexpr uint64_t prefix_xor_64_swar(uint64_t bits, uint64_t& carry) noexcept {
    const uint64_t x = prefix_xor64_swar(bits) ^ carry;
    carry = uint64_t{0} - (x >> 63);
    return x;
}

[[nodiscard]] FLEXSER_AINLINE constexpr uint64_t unescaped_mask64(
    uint64_t target_bits, uint64_t escape_bits, uint64_t& prev_escaped) noexcept {
    if ((escape_bits | prev_escaped) == 0) [[likely]] {
        return target_bits;
    }
    if (((escape_bits & (escape_bits << 1)) == 0) && !(prev_escaped && (escape_bits & 1ULL))) [[likely]] {
        const uint64_t escaped = (escape_bits << 1) | prev_escaped;
        prev_escaped = escape_bits >> 63;
        return target_bits & ~escaped;
    }
    constexpr uint64_t kOddBits = 0xAAAAAAAAAAAAAAAAULL;
    const uint64_t bs_clean = escape_bits & ~prev_escaped;
    const uint64_t follows_escape = bs_clean << 1;
    const uint64_t odd_starts = bs_clean & ~kOddBits & ~follows_escape;
    const uint64_t even_series = bs_clean + odd_starts;
    const uint64_t invert_mask = even_series << 1;
    const uint64_t escaped = ((kOddBits ^ invert_mask) & follows_escape) | prev_escaped;
    prev_escaped = (escape_bits >> 63) & ~(escaped >> 63);
    return target_bits & ~escaped;
}

template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] FLEXSER_AINLINE constexpr uint64_t special_or_hi_bits_u64(uint64_t w) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    const uint64_t lt = (CtrlLimit > 0) ? (w - (kOne * CtrlLimit)) : 0ULL;
    const uint64_t e0 = (w ^ (kOne * Stop0)) - kOne;
    const uint64_t e1 = (Stop1 != Stop0) ? ((w ^ (kOne * Stop1)) - kOne) : 0ULL;
    return w | lt | e0 | e1;
}

// UTF-8-transparent 64-bit GPR SWAR detector: sets bit `8*k + 7` for the FIRST byte in `w`
// equal to `QuoteChar`, `'\\'`, or `< 0x20`, and returns `0` for ALL printable ASCII and
// ALL UTF-8 bytes (`0x80..0xFF`) without false positives or NEON->GPR transfer stalls!
template <uint8_t QuoteChar = uint8_t('"')>
[[nodiscard]] FLEXSER_AINLINE constexpr uint64_t quote_bs_ctrl_mask_u64(uint64_t w) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t k20  = 0x2020202020202020ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    const uint64_t xq = w ^ (kOne * QuoteChar);
    const uint64_t xb = w ^ (kOne * uint8_t('\\'));
    const uint64_t mq = (xq - kOne) & ~xq;
    const uint64_t mb = (xb - kOne) & ~xb;
    const uint64_t mc = (w - k20) & ~w;
    return (mq | mb | mc) & kHi;
}

template <uint8_t QuoteChar = uint8_t('"')>
[[nodiscard]] FLEXSER_AINLINE constexpr uint64_t quote_bs_ctrl_hi_mask_u64(uint64_t w) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t k20  = 0x2020202020202020ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    const uint64_t xq = w ^ (kOne * QuoteChar);
    const uint64_t xb = w ^ (kOne * uint8_t('\\'));
    const uint64_t mq = (xq - kOne) & ~xq;
    const uint64_t mb = (xb - kOne) & ~xb;
    return (mq | mb | (w - k20) | w) & kHi;
}

// Register-level inline RFC 3629 UTF-8 run validator: advances `p` over all contiguous
// valid multi-byte UTF-8 codepoints (`>= 0x80`). On invalid UTF-8, leaves `p` at the
// exact start of the ill-formed codepoint and returns `false` (`0` function calls!).
[[nodiscard]] FLEXSER_AINLINE bool step_utf8_run(const char*& __restrict p, const char* const end) noexcept {
    while (p < end) {
        const uint8_t b0 = static_cast<uint8_t>(*p);
        if (b0 < 0x80u) return true;
        if ((b0 & 0xF0u) == 0xE0u) [[likely]] {
            if (end - p < 3) [[unlikely]] return false;
            const uint8_t b1 = static_cast<uint8_t>(p[1]);
            const uint8_t b2 = static_cast<uint8_t>(p[2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) [[unlikely]] return false;
            if ((b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u)) [[unlikely]] return false;
            p += 3;
            // Fast 2nd CJK char pair check when 3+ bytes remain:
            while (end - p >= 3 && (static_cast<uint8_t>(p[0]) - 0xE1u) <= 0x0Eu &&
                   static_cast<uint8_t>(p[0]) != 0xEDu &&
                   (static_cast<uint8_t>(p[1]) & 0xC0u) == 0x80u &&
                   (static_cast<uint8_t>(p[2]) & 0xC0u) == 0x80u) {
                p += 3;
            }
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (end - p < 2 || (static_cast<uint8_t>(p[1]) & 0xC0u) != 0x80u) [[unlikely]] return false;
            p += 2;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (end - p < 4) [[unlikely]] return false;
            const uint8_t b1 = static_cast<uint8_t>(p[1]);
            const uint8_t b2 = static_cast<uint8_t>(p[2]);
            const uint8_t b3 = static_cast<uint8_t>(p[3]);
            if (((b1 & 0xC0u) != 0x80u) || ((b2 & 0xC0u) != 0x80u) || ((b3 & 0xC0u) != 0x80u)) [[unlikely]]
                return false;
            if ((b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 >= 0x90u)) [[unlikely]] return false;
            p += 4;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] FLEXSER_AINLINE bool is_valid_utf8_l1(const char* s, size_t len) noexcept {
    return utf8::is_valid_l1_fast(s, len);
}

template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] FLEXSER_AINLINE constexpr uint32_t special_or_hi_bits_u32(uint32_t w) noexcept {
    constexpr uint32_t kOne = 0x01010101u;
    const uint32_t lt = (CtrlLimit > 0) ? (w - (kOne * CtrlLimit)) : 0u;
    const uint32_t e0 = (w ^ (kOne * Stop0)) - kOne;
    const uint32_t e1 = (Stop1 != Stop0) ? ((w ^ (kOne * Stop1)) - kOne) : 0u;
    return w | lt | e0 | e1;
}

template <bool Copy, uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] FLEXSER_AINLINE size_t scan_short_tail(
    const char* src, size_t rem, char* dst) noexcept {
    if (rem >= 8u) {
        uint64_t head = 0, tail = 0;
        std::memcpy(&head, src, 8u);
        std::memcpy(&tail, src + rem - 8u, 8u);
        if (((special_or_hi_bits_u64<CtrlLimit, Stop0, Stop1>(head) |
              special_or_hi_bits_u64<CtrlLimit, Stop0, Stop1>(tail)) &
             0x8080808080808080ULL) == 0) [[likely]] {
            if constexpr (Copy) {
                std::memcpy(dst, src, 8u);
                std::memcpy(dst + rem - 8u, src + rem - 8u, 8u);
            }
            return rem;
        }
    } else if (rem >= 4u) {
        uint32_t head = 0, tail = 0;
        std::memcpy(&head, src, 4u);
        std::memcpy(&tail, src + rem - 4u, 4u);
        if (((special_or_hi_bits_u32<CtrlLimit, Stop0, Stop1>(head) |
              special_or_hi_bits_u32<CtrlLimit, Stop0, Stop1>(tail)) &
             0x80808080u) == 0) [[likely]] {
            if constexpr (Copy) {
                std::memcpy(dst, src, 4u);
                std::memcpy(dst + rem - 4u, src + rem - 4u, 4u);
            }
            return rem;
        }
    }
    size_t i = 0;
    for (; i < rem; ++i) {
        const auto byte = static_cast<uint8_t>(src[i]);
        if (byte < CtrlLimit || byte == Stop0 || byte == Stop1) break;
        if constexpr (Copy) dst[i] = static_cast<char>(byte);
    }
    return i;
}

// Compiled Highway SIMD kernels (`src/core/core_runtime.cpp`)
struct ConfigTextScan {
    bool clean_streaming = false;
    bool has_non_ascii = false;
    bool has_comments = false;
    bool has_quotes = false;
};

struct BlockLineScan64 {
    uint64_t lf = 0;
    uint64_t colon = 0;
    bool clean_block = false;
    bool has_graph_or_block = false;
    bool has_non_ascii = false;
    bool has_bad_ctrl = false;
};

[[nodiscard]] const char* target_name() noexcept;
[[nodiscard]] size_t find_byte(const char* buf, size_t len, char target) noexcept;
[[nodiscard]] size_t find_byte2(const char* buf, size_t len, char c0, char c1) noexcept;
[[nodiscard]] size_t find_byte4(const char* buf, size_t len, char c0, char c1, char c2, char c3) noexcept;
[[nodiscard]] size_t ident_prefix(std::string_view text) noexcept;
[[nodiscard]] size_t scan_escaped_copy_wide(const char* buf, size_t len, char* out) noexcept;
[[nodiscard]] ConfigTextScan scan_config_text(std::string_view sv, bool allow_brackets) noexcept;
[[nodiscard]] BlockLineScan64 scan_block_lines64(const char* first, size_t valid_len) noexcept;

// Inline 32-byte SWAR delimiter finder (`0` `<hwy/highway.h>` inclusion, ~2 cycles on `<32B` lines!)
[[nodiscard]] FLEXSER_AINLINE size_t find_byte_fast(const char* buf, size_t len, char target) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    const uint64_t bcast = kOne * static_cast<uint8_t>(target);
    size_t off = 0;
    while (off + 8u <= len && off < 32u) {
        uint64_t w = 0;
        std::memcpy(&w, buf + off, 8u);
        const uint64_t x = w ^ bcast;
        const uint64_t m = (x - kOne) & ~x & kHi;
        if (m != 0ULL) [[likely]] {
            return off + static_cast<size_t>(std::countr_zero(m) >> 3);
        }
        off += 8u;
    }
    if (len <= 32u) {
        for (; off < len; ++off) {
            if (buf[off] == target) return off;
        }
        return len;
    }
    return 32u + find_byte(buf + 32u, len - 32u, target);
}

// Inline SWAR `<16B` fast path + compiled 64B Highway fallback (`0` `<hwy/highway.h>` inclusion!)
[[nodiscard]] FLEXSER_AINLINE size_t copy_escaped_fast(const char* buf, size_t len, char* out) noexcept {
    if (len < 16u) [[likely]] {
        return scan_short_tail<true, 0x20u, uint8_t('"'), uint8_t('\\')>(buf, len, out);
    }
    return scan_escaped_copy_wide(buf, len, out);
}

[[nodiscard]] constexpr bool is_ident_char(char c) noexcept {
    return (static_cast<uint8_t>((c | 0x20) - 'a') <= 25u)
        | (static_cast<uint8_t>(c - '0') <= 9u) | (c == '_') | (c == '-');
}

[[nodiscard]] FLEXSER_AINLINE bool is_ident_fast(std::string_view sv) noexcept {
    if (sv.empty()) return false;
    if (sv.size() <= 24u) [[likely]] {
        for (char c : sv) {
            if (!is_ident_char(c)) return false;
        }
        return true;
    }
    return ident_prefix(sv) == sv.size();
}

[[nodiscard]] FLEXSER_AINLINE bool fast_eq(std::string_view a, std::string_view b) noexcept {
    return flexser::detail::fast_eq(a, b);
}


[[nodiscard]] FLEXSER_AINLINE size_t find_byte4_fast(
    const char* buf, size_t len, char c0, char c1, char c2, char c3) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    const uint64_t b0 = kOne * static_cast<uint8_t>(c0);
    const uint64_t b1 = kOne * static_cast<uint8_t>(c1);
    const uint64_t b2 = kOne * static_cast<uint8_t>(c2);
    const uint64_t b3 = kOne * static_cast<uint8_t>(c3);
    size_t off = 0;
    while (off + 8u <= len && off < 32u) {
        uint64_t w = 0;
        std::memcpy(&w, buf + off, 8u);
        const uint64_t x0 = w ^ b0, x1 = w ^ b1, x2 = w ^ b2, x3 = w ^ b3;
        const uint64_t m = (((x0 - kOne) & ~x0) | ((x1 - kOne) & ~x1) |
                            ((x2 - kOne) & ~x2) | ((x3 - kOne) & ~x3)) & kHi;
        if (m != 0ULL) [[likely]] {
            return off + static_cast<size_t>(std::countr_zero(m) >> 3);
        }
        off += 8u;
    }
    if (len <= 32u) {
        for (; off < len; ++off) {
            const char c = buf[off];
            if (c == c0 || c == c1 || c == c2 || c == c3) return off;
        }
        return len;
    }
    return 32u + find_byte4(buf + 32u, len - 32u, c0, c1, c2, c3);
}

} // namespace flexser::simd
