// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/simd_scan.hpp — Highway-Free Public SWAR + Compiled SIMD Declarations
// ----------------------------------------------------------------------------
// Exposes zero-overhead GPR SWAR bit-parallel helpers inline and routes wide
// 64B Highway vector scans to `libvelori` (`src/core/core_runtime.cpp`) so
// downstream translation units NEVER parse `<hwy/highway.h>`.
// ============================================================================

#include "macros.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace velori::simd {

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

[[nodiscard]] VELORI_AINLINE constexpr uint64_t unescaped_mask64(
    uint64_t target_bits, uint64_t escape_bits, uint64_t& prev_escaped) noexcept {
    if ((escape_bits | prev_escaped) == 0) [[likely]] {
        return target_bits;
    }
    if (((escape_bits & (escape_bits << 1)) == 0) && !(prev_escaped && (escape_bits & 1ULL))) [[likely]] {
        const uint64_t escaped = (escape_bits << 1) | prev_escaped;
        prev_escaped = escape_bits >> 63;
        return target_bits & ~escaped;
    }
    uint64_t escaped = 0;
    uint64_t carry = prev_escaped;
    for (int i = 0; i < 64; ++i) {
        const uint64_t bit = uint64_t{1} << i;
        escaped |= (carry << i);
        carry = ((escape_bits & bit) != 0) ? (carry ^ 1ULL) : 0ULL;
    }
    prev_escaped = carry;
    return target_bits & ~escaped;
}

template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE constexpr uint64_t special_or_hi_bits_u64(uint64_t w) noexcept {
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
[[nodiscard]] VELORI_AINLINE constexpr uint64_t quote_bs_ctrl_mask_u64(uint64_t w) noexcept {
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

template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE constexpr uint32_t special_or_hi_bits_u32(uint32_t w) noexcept {
    constexpr uint32_t kOne = 0x01010101u;
    const uint32_t lt = (CtrlLimit > 0) ? (w - (kOne * CtrlLimit)) : 0u;
    const uint32_t e0 = (w ^ (kOne * Stop0)) - kOne;
    const uint32_t e1 = (Stop1 != Stop0) ? ((w ^ (kOne * Stop1)) - kOne) : 0u;
    return w | lt | e0 | e1;
}

template <bool Copy, uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE size_t scan_short_tail(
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

[[nodiscard]] const char* target_name() noexcept;
[[nodiscard]] size_t find_byte(const char* buf, size_t len, char target) noexcept;
[[nodiscard]] size_t find_byte2(const char* buf, size_t len, char c0, char c1) noexcept;
[[nodiscard]] size_t find_byte4(const char* buf, size_t len, char c0, char c1, char c2, char c3) noexcept;
[[nodiscard]] size_t ident_prefix(std::string_view text) noexcept;
[[nodiscard]] size_t scan_json_escaped_len_wide(const char* buf, size_t len) noexcept;
[[nodiscard]] size_t scan_json_escaped_copy_wide(const char* buf, size_t len, char* out) noexcept;
[[nodiscard]] ConfigTextScan scan_config_text(std::string_view sv, bool allow_brackets) noexcept;

// Inline 32-byte SWAR delimiter finder (`0` `<hwy/highway.h>` inclusion, ~2 cycles on `<32B` lines!)
[[nodiscard]] VELORI_AINLINE size_t find_byte_fast(const char* buf, size_t len, char target) noexcept {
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
[[nodiscard]] VELORI_AINLINE size_t copy_json_escaped_fast(const char* buf, size_t len, char* out) noexcept {
    if (len < 16u) [[likely]] {
        return scan_short_tail<true, 0x20u, uint8_t('"'), uint8_t('\\')>(buf, len, out);
    }
    return scan_json_escaped_copy_wide(buf, len, out);
}

[[nodiscard]] constexpr bool is_ident_char(char c) noexcept {
    return (static_cast<uint8_t>((c | 0x20) - 'a') <= 25u)
        | (static_cast<uint8_t>(c - '0') <= 9u) | (c == '_') | (c == '-');
}

[[nodiscard]] VELORI_AINLINE bool is_ident_fast(std::string_view sv) noexcept {
    if (sv.empty()) return false;
    if (sv.size() <= 24u) [[likely]] {
        for (char c : sv) {
            if (!is_ident_char(c)) return false;
        }
        return true;
    }
    return ident_prefix(sv) == sv.size();
}

[[nodiscard]] VELORI_AINLINE bool fast_eq(std::string_view a, std::string_view b) noexcept {
    return velori::detail::fast_eq(a, b);
}

} // namespace velori::simd
