// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/macros.hpp — Portable Compiler, Endianness & Trust-Boundary Primitives
// ============================================================================

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(_MSC_VER)
#define FLEXSER_AINLINE __forceinline
#define FLEXSER_NOINLINE_COLD __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define FLEXSER_AINLINE inline __attribute__((always_inline))
#define FLEXSER_NOINLINE_COLD __attribute__((noinline, cold))
#else
#define FLEXSER_AINLINE inline
#define FLEXSER_NOINLINE_COLD
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#define FLEXSER_HAS_EXCEPTIONS 1
#else
#define FLEXSER_HAS_EXCEPTIONS 0
#endif

namespace flexser {

inline constexpr size_t kMaxDocumentBytes = static_cast<size_t>(UINT32_MAX - 64u);

namespace detail {

[[nodiscard]] constexpr uint16_t bswap16(uint16_t v) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap16(v);
#else
    return static_cast<uint16_t>((v << 8) | (v >> 8));
#endif
}

[[nodiscard]] constexpr uint32_t bswap32(uint32_t v) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap32(v);
#else
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
#endif
}

[[nodiscard]] constexpr uint64_t bswap64(uint64_t v) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap64(v);
#else
    return (static_cast<uint64_t>(bswap32(static_cast<uint32_t>(v))) << 32) |
           bswap32(static_cast<uint32_t>(v >> 32));
#endif
}

[[nodiscard]] FLEXSER_AINLINE uint32_t load_u32_le(const void* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(uint32_t));
    return (std::endian::native == std::endian::big) ? bswap32(v) : v;
}

[[nodiscard]] FLEXSER_AINLINE uint64_t load_u64_le(const void* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(uint64_t));
    return (std::endian::native == std::endian::big) ? bswap64(v) : v;
}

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

[[nodiscard]] FLEXSER_AINLINE uint64_t pack_first8_bounded(
    const char* p, size_t n, const char* buf_end) noexcept {
    if (n >= 8u) return load_u64_le(p);
    if (static_cast<size_t>(buf_end - p) >= 8u) {
        const uint64_t mask = (n == 0u) ? 0ULL : ((uint64_t{1} << (n * 8u)) - 1u);
        return load_u64_le(p) & mask;
    }
    return pack_first8(p, n);
}

[[nodiscard]] FLEXSER_AINLINE bool bytes_eq(std::string_view a, std::string_view b) noexcept {
    const size_t n = a.size();
    if (n != b.size()) return false;
    if (n == 0) return true;
    const char* pa = a.data();
    const char* pb = b.data();
    if (n >= 8u) {
        if (load_u64_le(pa) != load_u64_le(pb)) return false;
        return n <= 16u ? (load_u64_le(pa + n - 8u) == load_u64_le(pb + n - 8u))
                        : (std::memcmp(pa + 8u, pb + 8u, n - 8u) == 0);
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
