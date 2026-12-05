// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/tlv_engine.hpp — Format-Agnostic Binary Tag-Length-Value & Netstring Primitives
// ============================================================================

#include "dialect.hpp"
#include "numbers.hpp"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::core::tlv {

template <size_t Bytes, typename PtrT>
[[nodiscard]] FLEXSER_AINLINE bool read_be_uint(PtrT& __restrict q, const PtrT end, uint64_t& out) noexcept {
    if (static_cast<size_t>(end - q) < Bytes) [[unlikely]] return false;
    if constexpr (Bytes == 1u) {
        out = static_cast<uint8_t>(*q++);
    } else if constexpr (Bytes == 2u) {
        uint16_t raw = 0; std::memcpy(&raw, q, 2u); q += 2;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(raw) : raw;
    } else if constexpr (Bytes == 4u) {
        uint32_t raw = 0; std::memcpy(&raw, q, 4u); q += 4;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(raw) : raw;
    } else {
        uint64_t raw = 0; std::memcpy(&raw, q, 8u); q += 8;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(raw) : raw;
    }
    return true;
}

template <size_t Bytes, typename PtrT>
[[nodiscard]] FLEXSER_AINLINE bool read_be_sint(PtrT& __restrict q, const PtrT end, int64_t& out) noexcept {
    uint64_t u = 0;
    if (!read_be_uint<Bytes>(q, end, u)) [[unlikely]] return false;
    if constexpr (Bytes == 1u) out = static_cast<int8_t>(u);
    else if constexpr (Bytes == 2u) out = static_cast<int16_t>(u);
    else if constexpr (Bytes == 4u) out = static_cast<int32_t>(u);
    else out = static_cast<int64_t>(u);
    return true;
}

template <typename F, typename PtrT>
[[nodiscard]] FLEXSER_AINLINE bool read_slice_reg(
    PtrT& __restrict q, const PtrT end, size_t len, bool forbid_views, F& fref) {
    if (static_cast<size_t>(end - q) < len) [[unlikely]] return false;
    const char* const cp = reinterpret_cast<const char*>(q);
    if constexpr (std::same_as<F, std::string_view>) {
        if (len > 0u && forbid_views) [[unlikely]] return false;
        fref = len == 0u ? std::string_view{} : std::string_view(cp, len);
    } else if constexpr (std::same_as<F, std::string>) {
        fref.assign(cp, len);
    } else if constexpr (reflect::is_byte_span_v<F>) {
        if (len > 0u && forbid_views) [[unlikely]] return false;
        fref = std::span<const std::byte>(reinterpret_cast<const std::byte*>(cp), len);
    } else {
        const auto* bp = reinterpret_cast<const std::byte*>(cp);
        fref.assign(bp, bp + len);
    }
    q += len;
    return true;
}

template <char EndDelim, typename F>
[[nodiscard]] FLEXSER_AINLINE bool read_swar_delimited_int_reg(
    const char*& __restrict q, const char* const safe_end, F& fref) noexcept {
    if (*q == '0') {
        if (q[1] != EndDelim) [[unlikely]] return false;
        fref = 0; q += 2; return true;
    }
    const bool neg = (*q == '-');
    if (neg) {
        if constexpr (std::is_unsigned_v<F>) return false;
        ++q;
    }
    if (static_cast<uint8_t>(*q - '1') >= 9u || q >= safe_end) [[unlikely]] return false;
    const uint64_t wi = flexser::detail::load_u64_le(q);
    const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
    if (noni == 0ULL) [[unlikely]] return false;
    const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
    if (q[r] != EndDelim) [[unlikely]] return false;
    const uint64_t uv = num::detail::swar_parse_1_to_8_digits_le(wi, r);
    if constexpr (std::is_unsigned_v<F>) {
        if (uv > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
        fref = static_cast<F>(uv);
    } else {
        const int64_t sv = neg ? -static_cast<int64_t>(uv) : static_cast<int64_t>(uv);
        if (sv < static_cast<int64_t>(std::numeric_limits<F>::min()) ||
            sv > static_cast<int64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
        fref = static_cast<F>(sv);
    }
    q += r + 1u;
    return true;
}

template <typename F>
[[nodiscard]] FLEXSER_AINLINE bool read_swar_len_colon_slice_reg(
    const char*& __restrict q, const char* const safe_end, const char* const end, bool forbid_views, F& fref) {
    size_t len = 0;
    if (*q == '0') {
        if (q[1] != ':') [[unlikely]] return false;
        q += 2;
    } else if (static_cast<uint8_t>(*q - '1') < 9u && q < safe_end) {
        const uint64_t wi = flexser::detail::load_u64_le(q);
        const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
        if (noni == 0ULL) [[unlikely]] return false;
        const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
        if (q[r] != ':') [[unlikely]] return false;
        len = static_cast<size_t>(num::detail::swar_parse_1_to_8_digits_le(wi, r));
        q += r + 1u;
    } else {
        return false;
    }
    return read_slice_reg(q, end, len, forbid_views, fref);
}

FLEXSER_AINLINE void write_be16_at(char*& __restrict p, uint8_t tag, uint16_t v) noexcept {
    *p++ = static_cast<char>(tag);
    const uint16_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(v) : v;
    std::memcpy(p, &be, 2u); p += 2;
}

FLEXSER_AINLINE void write_be32_at(char*& __restrict p, uint8_t tag, uint32_t v) noexcept {
    *p++ = static_cast<char>(tag);
    const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(v) : v;
    std::memcpy(p, &be, 4u); p += 4;
}

FLEXSER_AINLINE void write_be64_at(char*& __restrict p, uint8_t tag, uint64_t v) noexcept {
    *p++ = static_cast<char>(tag);
    const uint64_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(v) : v;
    std::memcpy(p, &be, 8u); p += 8;
}

FLEXSER_AINLINE void write_len_colon_bytes_unchecked(char*& __restrict p, const void* data, size_t n) noexcept {
    p = num::write_u64_radix100(p, n);
    *p++ = ':';
    if (n > 0u) { std::memcpy(p, data, n); p += n; }
}

} // namespace flexser::core::tlv
