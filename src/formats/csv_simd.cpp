// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "../core/simd_hwy_internal.hpp"
#include <flexser/formats/csv.hpp>

namespace flexser::csv::detail {

size_t find_csv_special_simd(const char* buf, size_t len, char delimiter) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    constexpr uint64_t kHi  = 0x8080808080808080ULL;
    const uint64_t bd = kOne * static_cast<uint8_t>(delimiter);
    const uint64_t bn = kOne * uint8_t('\n');
    const uint64_t br = kOne * uint8_t('\r');
    const uint64_t bq = kOne * uint8_t('"');

    size_t off = 0;
    while (off + 8u <= len && off < 32u) {
        uint64_t w = 0;
        std::memcpy(&w, buf + off, 8u);
        const uint64_t xd = w ^ bd, xn = w ^ bn, xr = w ^ br, xq = w ^ bq;
        const uint64_t m = (((xd - kOne) & ~xd) | ((xn - kOne) & ~xn) |
                            ((xr - kOne) & ~xr) | ((xq - kOne) & ~xq)) & kHi;
        if (m != 0ULL) [[likely]] {
            return off + static_cast<size_t>(std::countr_zero(m) >> 3);
        }
        off += 8u;
    }
    if (len <= 32u) {
        for (; off < len; ++off) {
            const char c = buf[off];
            if (c == delimiter || c == '\n' || c == '\r' || c == '"') return off;
        }
        return len;
    }
    return 32u + simd::find_byte4(buf + 32u, len - 32u, delimiter, '\n', '\r', '"');
}

} // namespace flexser::csv::detail
