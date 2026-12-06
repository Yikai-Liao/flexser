// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/macros.hpp — Portable Compiler, Endianness & Trust-Boundary Primitives
// ----------------------------------------------------------------------------
// Single authority for compiler inlining hints, branch prediction hints,
// little-endian word loads (via C++20 `std::endian`), and UTF-8 BOM stripping.
// Deliberately excludes `<hwy/highway.h>` so pure DOM/Serde headers never leak
// SIMD target macros into consumer translation units.
// ============================================================================

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(_MSC_VER)
#define FLEXSER_AINLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define FLEXSER_AINLINE inline __attribute__((always_inline))
#else
#define FLEXSER_AINLINE inline
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#define FLEXSER_HAS_EXCEPTIONS 1
#else
#define FLEXSER_HAS_EXCEPTIONS 0
#endif

namespace flexser {

// Maximum single-document byte length addressable by 32-bit `TapeNode` offsets
// (reserves 64 bytes of headroom for sentinel / SIMD tail safety).
inline constexpr size_t kMaxDocumentBytes = static_cast<size_t>(UINT32_MAX - 64u);

namespace detail {

[[nodiscard]] FLEXSER_AINLINE uint32_t load_u32_le(const void* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(uint32_t));
    if constexpr (std::endian::native == std::endian::big) {
        if constexpr (sizeof(v) == 4) {
            v = ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
                ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
        } else {
            v = ((v & 0x00000000000000FFULL) << 56) | ((v & 0x000000000000FF00ULL) << 40) |
                ((v & 0x0000000000FF0000ULL) << 24) | ((v & 0x00000000FF000000ULL) << 8)  |
                ((v & 0x000000FF00000000ULL) >> 8)  | ((v & 0x0000FF0000000000ULL) >> 24) |
                ((v & 0x00FF000000000000ULL) >> 40) | ((v & 0xFF00000000000000ULL) >> 56);
        }
    }
    return v;
}

[[nodiscard]] FLEXSER_AINLINE uint64_t load_u64_le(const void* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(uint64_t));
    if constexpr (std::endian::native == std::endian::big) {
        if constexpr (sizeof(v) == 4) {
            v = ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
                ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
        } else {
            v = ((v & 0x00000000000000FFULL) << 56) | ((v & 0x000000000000FF00ULL) << 40) |
                ((v & 0x0000000000FF0000ULL) << 24) | ((v & 0x00000000FF000000ULL) << 8)  |
                ((v & 0x000000FF00000000ULL) >> 8)  | ((v & 0x0000FF0000000000ULL) >> 24) |
                ((v & 0x00FF000000000000ULL) >> 40) | ((v & 0xFF00000000000000ULL) >> 56);
        }
    }
    return v;
}

// Packs up to the first 8 bytes of `[p, p + n)` into a little-endian `uint64_t`.
[[nodiscard]] FLEXSER_AINLINE uint64_t pack_first8(const char* p, size_t n) noexcept {
    if (n >= 8u) return load_u64_le(p);
    if (n >= 4u) {
        const size_t tail = n - 4u;
        return load_u32_le(p) | (static_cast<uint64_t>(load_u32_le(p + tail)) << (tail * 8u));
    }
    uint64_t w = 0;
    for (size_t i = 0; i < n; ++i) {
        w |= static_cast<uint64_t>(static_cast<uint8_t>(p[i])) << (i * 8u);
    }
    return w;
}

// Fast path when `buf_end - p >= 8` is guaranteed, falling back safely near EOF.
[[nodiscard]] FLEXSER_AINLINE uint64_t pack_first8_fast(
    const char* p, size_t n, const char* buf_end) noexcept {
    if (n >= 8u) {
        return load_u64_le(p);
    }
    if (static_cast<size_t>(buf_end - p) >= 8u) {
        const uint64_t raw = load_u64_le(p);
        const uint64_t mask = (n == 0u) ? 0ULL : ((uint64_t{1} << (n * 8u)) - 1u);
        return raw & mask;
    }
    return pack_first8(p, n);
}

// Fast word-granularity string equality check.
[[nodiscard]] FLEXSER_AINLINE bool fast_eq(std::string_view a, std::string_view b) noexcept {
    const size_t n = a.size();
    if (n != b.size()) return false;
    if (n == 0) return true;
    const char* pa = a.data();
    const char* pb = b.data();
    if (n >= 8u) {
        if (load_u64_le(pa) != load_u64_le(pb)) return false;
        if (n <= 16u) {
            return load_u64_le(pa + n - 8u) == load_u64_le(pb + n - 8u);
        }
        return std::memcmp(pa + 8u, pb + 8u, n - 8u) == 0;
    }
    if (n >= 4u) {
        return load_u32_le(pa) == load_u32_le(pb) &&
               load_u32_le(pa + n - 4u) == load_u32_le(pb + n - 4u);
    }
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return false;
    }
    return true;
}

// Single authority for stripping an optional leading UTF-8 BOM (`EF BB BF`).
// Returns the byte offset skipped (`3` if BOM present, `0` otherwise).
[[nodiscard]] constexpr size_t strip_utf8_bom(std::string_view& sv) noexcept {
    if (sv.size() >= 3u &&
        static_cast<uint8_t>(sv[0]) == 0xEFu &&
        static_cast<uint8_t>(sv[1]) == 0xBBu &&
        static_cast<uint8_t>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
        return 3u;
    }
    return 0u;
}

} // namespace detail
} // namespace flexser

#if defined(__GNUC__) || defined(__clang__)
#define FLEXSER_NOINLINE_COLD __attribute__((noinline, cold))
#elif defined(_MSC_VER)
#define FLEXSER_NOINLINE_COLD __declspec(noinline)
#else
#define FLEXSER_NOINLINE_COLD
#endif
