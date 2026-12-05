// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/msgpack.hpp — Zero-Copy Binary MessagePack Dialect Over `core/dialect.hpp`
// ----------------------------------------------------------------------------
// Complete MessagePack specification implementation featuring:
//   - Zero-copy `std::string_view` & `std::span<const std::byte>` slicing (`InputBorrowed`)
//   - `O(1)` byte-length subtree skip on unknown struct keys (`cur.advance(len)`)
//   - Compile-time `FlatMsgPackLayout<T>` 8B-word key matcher + single-reservation
//     register-cursor binary struct writer (`to_msgpack_into` / `from_msgpack_into`)
//   - Full `validate`, `Document` DOM, `from_msgpack<T>`, `to_msgpack` & transcoding!
// ============================================================================

#include "../core/dialect.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace velori::msgpack {

namespace detail {

template <typename F>
consteval bool is_flat_msgpack_field() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<const F&>()))>;
    return std::same_as<Clean, bool> ||
           std::is_integral_v<Clean> ||
           std::is_floating_point_v<Clean> ||
           std::same_as<Clean, std::string_view> ||
           std::same_as<Clean, std::string>;
}

struct PackedMsgPackKey {
    std::array<char, 32> wire{};
    uint8_t wire_len = 0;      // `1 + key_len` (`<= 32` for `fixstr`)
    uint64_t word0_pat = 0;    // Little-endian `[0xa0|len, k0, k1, ...]`
    uint64_t word0_mask = 0;   // Valid when `wire_len <= 8`
};

template <typename T>
struct FlatMsgPackLayout {
    static constexpr bool kEligible = false;
};

template <reflect::ReflectableAggregate StructT>
struct FlatMsgPackLayout<StructT> {
    static constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using Tup = typename KeyMap::TupleT;

    static constexpr bool kEligible = []() consteval {
        if constexpr (N == 0 || N > 15) return false; // Fits `fixmap` (`0x80 | N`)
        for (size_t i = 0; i < N; ++i) {
            if (KeyMap::kNames[i].empty() || KeyMap::kNames[i].size() > 31u) return false;
        }
        return []<size_t... Is>(std::index_sequence<Is...>) consteval {
            return (is_flat_msgpack_field<std::tuple_element_t<Is, Tup>>() && ...);
        }(std::make_index_sequence<N>{});
    }();

    static constexpr std::array<PackedMsgPackKey, N ? N : 1> kKeys = []() consteval {
        std::array<PackedMsgPackKey, N ? N : 1> out{};
        if constexpr (kEligible) {
            for (size_t i = 0; i < N; ++i) {
                const auto nm = KeyMap::kNames[i];
                PackedMsgPackKey pk{};
                pk.wire[0] = static_cast<char>(0xa0u | static_cast<uint8_t>(nm.size()));
                for (size_t j = 0; j < nm.size(); ++j) pk.wire[1u + j] = nm[j];
                pk.wire_len = static_cast<uint8_t>(1u + nm.size());
                if (pk.wire_len <= 8u) {
                    uint64_t w = 0;
                    for (size_t b = 0; b < pk.wire_len; ++b) {
                        w |= static_cast<uint64_t>(static_cast<uint8_t>(pk.wire[b])) << (b * 8u);
                    }
                    pk.word0_pat = w;
                    pk.word0_mask = (pk.wire_len == 8u) ? ~uint64_t{0} : ((uint64_t{1} << (pk.wire_len * 8u)) - 1ULL);
                }
                out[i] = pk;
            }
        }
        return out;
    }();

    static constexpr size_t kFixedKeyBytes = []() consteval {
        size_t sum = 1u; // `0x80 | N`
        if constexpr (kEligible) {
            for (size_t i = 0; i < N; ++i) sum += kKeys[i].wire_len;
        }
        return sum;
    }();
};

template <typename F>
VELORI_AINLINE size_t max_msgpack_field_bytes(const F& raw_f) noexcept {
    const auto& v = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::same_as<Clean, bool>) return 1u;
    else if constexpr (std::is_integral_v<Clean> || std::is_floating_point_v<Clean>) return 9u;
    else return 5u + std::string_view(v).size();
}

template <typename F>
VELORI_AINLINE void write_msgpack_field_raw(char*& __restrict p, const F& raw_f) noexcept {
    const auto& v = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::same_as<Clean, bool>) {
        *p++ = static_cast<char>(v ? 0xc3u : 0xc2u);
    } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
        const auto uv = static_cast<uint64_t>(v);
        if (uv <= 0x7fu) {
            *p++ = static_cast<char>(uv);
        } else if (uv <= 0xffu) {
            p[0] = static_cast<char>(0xccu); p[1] = static_cast<char>(uv); p += 2;
        } else if (uv <= 0xffffu) {
            *p++ = static_cast<char>(0xcdu);
            const uint16_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap16(static_cast<uint16_t>(uv)) : static_cast<uint16_t>(uv);
            std::memcpy(p, &be, 2u); p += 2;
        } else if (uv <= 0xffffffffULL) {
            *p++ = static_cast<char>(0xceu);
            const uint32_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap32(static_cast<uint32_t>(uv)) : static_cast<uint32_t>(uv);
            std::memcpy(p, &be, 4u); p += 4;
        } else {
            *p++ = static_cast<char>(0xcfu);
            const uint64_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap64(uv) : uv;
            std::memcpy(p, &be, 8u); p += 8;
        }
    } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
        const auto iv = static_cast<int64_t>(v);
        if (iv >= 0) {
            write_msgpack_field_raw(p, static_cast<uint64_t>(iv));
        } else if (iv >= -32) {
            *p++ = static_cast<char>(static_cast<int8_t>(iv));
        } else if (iv >= -128) {
            p[0] = static_cast<char>(0xd0u); p[1] = static_cast<char>(static_cast<int8_t>(iv)); p += 2;
        } else if (iv >= -32768) {
            *p++ = static_cast<char>(0xd1u);
            const uint16_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap16(static_cast<uint16_t>(static_cast<int16_t>(iv))) : static_cast<uint16_t>(static_cast<int16_t>(iv));
            std::memcpy(p, &be, 2u); p += 2;
        } else if (iv >= INT32_MIN) {
            *p++ = static_cast<char>(0xd2u);
            const uint32_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap32(static_cast<uint32_t>(static_cast<int32_t>(iv))) : static_cast<uint32_t>(static_cast<int32_t>(iv));
            std::memcpy(p, &be, 4u); p += 4;
        } else {
            *p++ = static_cast<char>(0xd3u);
            const uint64_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap64(static_cast<uint64_t>(iv)) : static_cast<uint64_t>(iv);
            std::memcpy(p, &be, 8u); p += 8;
        }
    } else if constexpr (std::same_as<Clean, float>) {
        *p++ = static_cast<char>(0xcau);
        const uint32_t bits = std::bit_cast<uint32_t>(v);
        const uint32_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap32(bits) : bits;
        std::memcpy(p, &be, 4u); p += 4;
    } else if constexpr (std::is_floating_point_v<Clean>) {
        *p++ = static_cast<char>(0xcbu);
        const uint64_t bits = std::bit_cast<uint64_t>(static_cast<double>(v));
        const uint64_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap64(bits) : bits;
        std::memcpy(p, &be, 8u); p += 8;
    } else {
        const std::string_view sv(v);
        const size_t n = sv.size();
        if (n <= 31u) [[likely]] {
            *p++ = static_cast<char>(0xa0u | static_cast<uint8_t>(n));
        } else if (n <= 0xffu) {
            p[0] = static_cast<char>(0xd9u); p[1] = static_cast<char>(n); p += 2;
        } else if (n <= 0xffffu) {
            *p++ = static_cast<char>(0xdau);
            const uint16_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap16(static_cast<uint16_t>(n)) : static_cast<uint16_t>(n);
            std::memcpy(p, &be, 2u); p += 2;
        } else {
            *p++ = static_cast<char>(0xdbu);
            const uint32_t be = (std::endian::native == std::endian::little) ? velori::detail::bswap32(static_cast<uint32_t>(n)) : static_cast<uint32_t>(n);
            std::memcpy(p, &be, 4u); p += 4;
        }
        if (n > 0u) { std::memcpy(p, sv.data(), n); p += n; }
    }
}

template <typename RawFieldT>
[[nodiscard]] VELORI_AINLINE bool read_flat_msgpack_val(
    const uint8_t*& __restrict p, const uint8_t* const end, RawFieldT& raw_f, bool forbid_views) noexcept {
    if (p >= end) [[unlikely]] return false;
    auto& out = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(out)>;
    const uint8_t tag = *p++;

    if constexpr (std::same_as<Clean, bool>) {
        if (tag == 0xc3u) { out = true; return true; }
        if (tag == 0xc2u) { out = false; return true; }
        return false;
    } else if constexpr (std::is_integral_v<Clean>) {
        if (tag <= 0x7fu) { out = static_cast<Clean>(tag); return true; }
        if constexpr (std::is_signed_v<Clean>) {
            if (tag >= 0xe0u) { out = static_cast<Clean>(static_cast<int8_t>(tag)); return true; }
        }
        if (tag == 0xccu) {
            if (p >= end) return false;
            const uint8_t v = *p++;
            if (!std::in_range<Clean>(v)) return false;
            out = static_cast<Clean>(v);
            return true;
        }
        if (tag == 0xcdu) {
            if (end - p < 2) return false;
            uint16_t raw = 0; std::memcpy(&raw, p, 2u); p += 2;
            const uint16_t v = (std::endian::native == std::endian::little) ? velori::detail::bswap16(raw) : raw;
            if (!std::in_range<Clean>(v)) return false;
            out = static_cast<Clean>(v);
            return true;
        }
        if (tag == 0xceu) {
            if (end - p < 4) return false;
            uint32_t raw = 0; std::memcpy(&raw, p, 4u); p += 4;
            const uint32_t v = (std::endian::native == std::endian::little) ? velori::detail::bswap32(raw) : raw;
            if (!std::in_range<Clean>(v)) return false;
            out = static_cast<Clean>(v);
            return true;
        }
        if (tag == 0xcfu) {
            if (end - p < 8) return false;
            uint64_t raw = 0; std::memcpy(&raw, p, 8u); p += 8;
            const uint64_t v = (std::endian::native == std::endian::little) ? velori::detail::bswap64(raw) : raw;
            if (!std::in_range<Clean>(v)) return false;
            out = static_cast<Clean>(v);
            return true;
        }
        if (tag >= 0xd0u && tag <= 0xd3u) {
            int64_t sv = 0;
            if (tag == 0xd0u) { if (p >= end) return false; sv = static_cast<int8_t>(*p++); }
            else if (tag == 0xd1u) { if (end - p < 2) return false; uint16_t r=0; std::memcpy(&r, p, 2u); p += 2; sv = static_cast<int16_t>((std::endian::native == std::endian::little) ? velori::detail::bswap16(r) : r); }
            else if (tag == 0xd2u) { if (end - p < 4) return false; uint32_t r=0; std::memcpy(&r, p, 4u); p += 4; sv = static_cast<int32_t>((std::endian::native == std::endian::little) ? velori::detail::bswap32(r) : r); }
            else { if (end - p < 8) return false; uint64_t r=0; std::memcpy(&r, p, 8u); p += 8; sv = static_cast<int64_t>((std::endian::native == std::endian::little) ? velori::detail::bswap64(r) : r); }
            if (!std::in_range<Clean>(sv)) return false;
            out = static_cast<Clean>(sv);
            return true;
        }
        return false;
    } else if constexpr (std::is_floating_point_v<Clean>) {
        if (tag == 0xcbu) [[likely]] {
            if (end - p < 8) return false;
            uint64_t r = 0; std::memcpy(&r, p, 8u); p += 8;
            const uint64_t bits = (std::endian::native == std::endian::little) ? velori::detail::bswap64(r) : r;
            out = static_cast<Clean>(std::bit_cast<double>(bits));
            return true;
        }
        if (tag == 0xcau) {
            if (end - p < 4) return false;
            uint32_t r = 0; std::memcpy(&r, p, 4u); p += 4;
            const uint32_t bits = (std::endian::native == std::endian::little) ? velori::detail::bswap32(r) : r;
            out = static_cast<Clean>(std::bit_cast<float>(bits));
            return true;
        }
        return false;
    } else {
        size_t slen = 0;
        if ((tag & 0xe0u) == 0xa0u) [[likely]] {
            slen = tag & 0x1fu;
        } else if (tag == 0xd9u) {
            if (p >= end) return false;
            slen = *p++;
        } else if (tag == 0xdau) {
            if (end - p < 2) return false;
            uint16_t r = 0; std::memcpy(&r, p, 2u); p += 2;
            slen = (std::endian::native == std::endian::little) ? velori::detail::bswap16(r) : r;
        } else {
            return false;
        }
        if (static_cast<size_t>(end - p) < slen) [[unlikely]] return false;
        if constexpr (std::same_as<Clean, std::string_view>) {
            if (forbid_views && slen != 0u) [[unlikely]] return false;
            out = std::string_view(reinterpret_cast<const char*>(p), slen);
        } else {
            out.assign(reinterpret_cast<const char*>(p), slen);
        }
        p += slen;
        return true;
    }
}

template <typename StructT>
[[nodiscard]] VELORI_AINLINE bool try_decode_flat_msgpack_struct(
    const uint8_t*& __restrict p, const uint8_t* const end, StructT& out, bool forbid_views) noexcept {
    using Layout = FlatMsgPackLayout<StructT>;
    if constexpr (!Layout::kEligible) {
        (void)p; (void)end; (void)out; (void)forbid_views;
        return false;
    } else {
        constexpr size_t N = Layout::N;
        if (static_cast<size_t>(end - p) < Layout::kFixedKeyBytes + N) [[unlikely]] return false;
        if (*p != static_cast<uint8_t>(0x80u | N)) [[unlikely]] return false;
        const uint8_t* cur = p + 1;

        StructT tmp{};
        auto refs = reflect::detail::tie_fields<N>(tmp);
        const bool ok = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            auto step = [&]<size_t I>() __attribute__((always_inline)) -> bool {
                constexpr auto pk = Layout::kKeys[I];
                if constexpr (pk.wire_len <= 8u && std::endian::native == std::endian::little) {
                    if (static_cast<size_t>(end - cur) >= 8u) [[likely]] {
                        uint64_t w = 0;
                        std::memcpy(&w, cur, 8u);
                        if (((w ^ pk.word0_pat) & pk.word0_mask) != 0ULL) return false;
                        cur += pk.wire_len;
                        return read_flat_msgpack_val(cur, end, std::get<I>(refs), forbid_views);
                    }
                }
                if (static_cast<size_t>(end - cur) < pk.wire_len ||
                    std::memcmp(cur, pk.wire.data(), pk.wire_len) != 0) {
                    return false;
                }
                cur += pk.wire_len;
                return read_flat_msgpack_val(cur, end, std::get<I>(refs), forbid_views);
            };
            return (step.template operator()<Is>() && ...);
        }(std::make_index_sequence<N>{});

        if (!ok) [[unlikely]] return false;
        out = std::move(tmp);
        p = cur;
        return true;
    }
}

template <typename T>
void write_msgpack_fast(velori::detail::ByteSink& sink, const T& raw_val);

} // namespace detail

struct MsgPackDialect {
    static constexpr Format kFormat = Format::MsgPack;
    static constexpr bool allows_reopened_paths = false;

    [[nodiscard]] static bool skip_value(dialect::ByteCursor& cur, Error& err) noexcept {
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;
        if (tag <= 0x7fu || tag >= 0xe0u || tag == 0xc0u || tag == 0xc2u || tag == 0xc3u) return true;
        if ((tag & 0xe0u) == 0xa0u) return cur.advance(tag & 0x1fu, err);
        if ((tag & 0xf0u) == 0x90u) return skip_n(cur, tag & 0x0fu, err);
        if ((tag & 0xf0u) == 0x80u) return skip_n(cur, static_cast<size_t>(tag & 0x0fu) * 2u, err);

        switch (tag) {
            case 0xccu: case 0xd0u: return cur.advance(1u, err);
            case 0xcdu: case 0xd1u: return cur.advance(2u, err);
            case 0xceu: case 0xd2u: case 0xcau: return cur.advance(4u, err);
            case 0xcfu: case 0xd3u: case 0xcbu: return cur.advance(8u, err);
            case 0xd4u: return cur.advance(2u, err);
            case 0xd5u: return cur.advance(3u, err);
            case 0xd6u: return cur.advance(5u, err);
            case 0xd7u: return cur.advance(9u, err);
            case 0xd8u: return cur.advance(17u, err);
            case 0xc4u: case 0xd9u: { uint8_t n = 0;  return cur.read_u8(n, err) && cur.advance(n, err); }
            case 0xc5u: case 0xdau: { uint16_t n = 0; return cur.read_be16(n, err) && cur.advance(n, err); }
            case 0xc6u: case 0xdbu: { uint32_t n = 0; return cur.read_be32(n, err) && cur.advance(n, err); }
            case 0xc7u: { uint8_t n = 0;  return cur.read_u8(n, err) && cur.advance(static_cast<size_t>(n) + 1u, err); }
            case 0xc8u: { uint16_t n = 0; return cur.read_be16(n, err) && cur.advance(static_cast<size_t>(n) + 1u, err); }
            case 0xc9u: { uint32_t n = 0; return cur.read_be32(n, err) && cur.advance(static_cast<size_t>(n) + 1u, err); }
            case 0xdcu: { uint16_t n = 0; return cur.read_be16(n, err) && skip_n(cur, n, err); }
            case 0xddu: { uint32_t n = 0; return cur.read_be32(n, err) && skip_n(cur, n, err); }
            case 0xdeu: { uint16_t n = 0; return cur.read_be16(n, err) && skip_n(cur, static_cast<size_t>(n) * 2u, err); }
            case 0xdfu: { uint32_t n = 0; return cur.read_be32(n, err) && skip_n(cur, static_cast<size_t>(n) * 2u, err); }
            default:
                err = Error{ErrorCode::InvalidSyntax, cur.offset() - 1u, "reserved 0xc1 byte in MessagePack"};
                return false;
        }
    }

    [[nodiscard]] static VELORI_AINLINE bool read_key_token(
        dialect::ByteCursor& cur, dialect::StringToken& key, Error& err) noexcept {
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;
        if ((tag & 0xe0u) == 0xa0u) [[likely]] {
            return cur.slice_str(tag & 0x1fu, key, err);
        }
        if (tag == 0xd9u) { uint8_t n = 0;  return cur.read_u8(n, err) && cur.slice_str(n, key, err); }
        if (tag == 0xdau) { uint16_t n = 0; return cur.read_be16(n, err) && cur.slice_str(n, key, err); }
        if (tag == 0xdbu) { uint32_t n = 0; return cur.read_be32(n, err) && cur.slice_str(n, key, err); }
        err = Error{ErrorCode::TypeMismatch, cur.offset() - 1u, "expected MessagePack string map key"};
        return false;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::ByteCursor& cur, Sink& sink, Error& err) {
        const size_t val_off = cur.offset();
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;

        if (tag <= 0x7fu) return sink.on_u64(tag, val_off, err);
        if (tag >= 0xe0u) return sink.on_i64(static_cast<int8_t>(tag), val_off, err);
        if ((tag & 0xe0u) == 0xa0u) {
            dialect::StringToken s{};
            return cur.slice_str(tag & 0x1fu, s, err) && sink.on_string(s, err);
        }
        if ((tag & 0xf0u) == 0x90u) return parse_array_n(cur, tag & 0x0fu, val_off, sink, err);
        if ((tag & 0xf0u) == 0x80u) return parse_map_n(cur, tag & 0x0fu, val_off, sink, err);

        switch (tag) {
            case 0xc0u: return sink.on_null(val_off, err);
            case 0xc2u: return sink.on_bool(false, val_off, err);
            case 0xc3u: return sink.on_bool(true, val_off, err);
            case 0xccu: { uint8_t v = 0;  return cur.read_u8(v, err) && sink.on_u64(v, val_off, err); }
            case 0xcdu: { uint16_t v = 0; return cur.read_be16(v, err) && sink.on_u64(v, val_off, err); }
            case 0xceu: { uint32_t v = 0; return cur.read_be32(v, err) && sink.on_u64(v, val_off, err); }
            case 0xcfu: { uint64_t v = 0; return cur.read_be64(v, err) && sink.on_u64(v, val_off, err); }
            case 0xd0u: { uint8_t v = 0;  return cur.read_u8(v, err) && sink.on_i64(static_cast<int8_t>(v), val_off, err); }
            case 0xd1u: { uint16_t v = 0; return cur.read_be16(v, err) && sink.on_i64(static_cast<int16_t>(v), val_off, err); }
            case 0xd2u: { uint32_t v = 0; return cur.read_be32(v, err) && sink.on_i64(static_cast<int32_t>(v), val_off, err); }
            case 0xd3u: { uint64_t v = 0; return cur.read_be64(v, err) && sink.on_i64(static_cast<int64_t>(v), val_off, err); }
            case 0xcau: {
                uint32_t bits = 0;
                if (!cur.read_be32(bits, err)) return false;
                return sink.on_f64(static_cast<double>(std::bit_cast<float>(bits)), val_off, err);
            }
            case 0xcbu: {
                uint64_t bits = 0;
                if (!cur.read_be64(bits, err)) return false;
                return sink.on_f64(std::bit_cast<double>(bits), val_off, err);
            }
            case 0xd9u: { uint8_t n = 0;  dialect::StringToken s{}; return cur.read_u8(n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case 0xdau: { uint16_t n = 0; dialect::StringToken s{}; return cur.read_be16(n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case 0xdbu: { uint32_t n = 0; dialect::StringToken s{}; return cur.read_be32(n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case 0xc4u: { uint8_t n = 0;  dialect::BytesToken b{}; return cur.read_u8(n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc5u: { uint16_t n = 0; dialect::BytesToken b{}; return cur.read_be16(n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc6u: { uint32_t n = 0; dialect::BytesToken b{}; return cur.read_be32(n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xdcu: { uint16_t n = 0; return cur.read_be16(n, err) && parse_array_n(cur, n, val_off, sink, err); }
            case 0xddu: { uint32_t n = 0; return cur.read_be32(n, err) && parse_array_n(cur, n, val_off, sink, err); }
            case 0xdeu: { uint16_t n = 0; return cur.read_be16(n, err) && parse_map_n(cur, n, val_off, sink, err); }
            case 0xdfu: { uint32_t n = 0; return cur.read_be32(n, err) && parse_map_n(cur, n, val_off, sink, err); }
            case 0xd4u: case 0xd5u: case 0xd6u: case 0xd7u: case 0xd8u: {
                const size_t pay_len = size_t{1} << (tag - 0xd4u);
                uint8_t ext_type = 0;
                dialect::BytesToken b{};
                return cur.read_u8(ext_type, err) && cur.slice_bytes(pay_len, b, err) && sink.on_bytes(b, err);
            }
            case 0xc7u: { uint8_t n = 0, et = 0;  dialect::BytesToken b{}; return cur.read_u8(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc8u: { uint16_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be16(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc9u: { uint32_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be32(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            default:
                err = Error{ErrorCode::InvalidSyntax, val_off, "reserved 0xc1 byte in MessagePack"};
                return false;
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::ByteCursor cur(input);
        if (!parse_value(cur, sink, err)) return false;
        if (!cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after MessagePack root");
        }
        return true;
    }

private:
    [[nodiscard]] static bool skip_n(dialect::ByteCursor& cur, size_t count, Error& err) noexcept {
        if (!cur.enter_depth(err)) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!skip_value(cur, err)) { cur.leave_depth(); return false; }
        }
        cur.leave_depth();
        return true;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_array_n(
        dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, Error& err) {
        if (!cur.enter_depth(err)) return false;
        const bool ok = sink.enter_array(count, off, [&](auto& arr, Error& ae) -> bool {
            for (size_t i = 0; i < count; ++i) {
                if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, ae))
                    return false;
            }
            return true;
        }, err);
        cur.leave_depth();
        return ok;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_map_n(
        dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, Error& err) {
        if (!cur.enter_depth(err)) return false;
        const bool ok = sink.enter_object(count, off, [&](auto& obj, Error& oe) -> bool {
            for (size_t i = 0; i < count; ++i) {
                dialect::StringToken key{};
                if (!read_key_token(cur, key, oe)) return false;
                if (!obj.on_key(key,
                                [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                [&](Error& se) { return skip_value(cur, se); },
                                oe)) {
                    return false;
                }
            }
            return true;
        }, err);
        cur.leave_depth();
        return ok;
    }
};

struct MsgPackEmitter {
    static constexpr bool kNeedsExactContainerCount = true;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = false;

    static VELORI_AINLINE void emit_null(velori::detail::ByteSink& sink) { sink.put_u8(0xc0u); }
    static VELORI_AINLINE void emit_bool(velori::detail::ByteSink& sink, bool v) { sink.put_u8(v ? 0xc3u : 0xc2u); }

    static VELORI_AINLINE void emit_u64(velori::detail::ByteSink& sink, uint64_t v) {
        if (v <= 0x7fu)              sink.put_u8(static_cast<uint8_t>(v));
        else if (v <= 0xffu)         { sink.ensure(2u); char* p = sink.raw_cursor(); p[0] = char(0xccu); p[1] = char(v); sink.set_raw_cursor(p + 2); }
        else if (v <= 0xffffu)       sink.put_tag_be16(0xcdu, static_cast<uint16_t>(v));
        else if (v <= 0xffffffffULL) sink.put_tag_be32(0xceu, static_cast<uint32_t>(v));
        else                         sink.put_tag_be64(0xcfu, v);
    }

    static VELORI_AINLINE void emit_i64(velori::detail::ByteSink& sink, int64_t v) {
        if (v >= 0)          { emit_u64(sink, static_cast<uint64_t>(v)); return; }
        if (v >= -32)        sink.put_u8(static_cast<uint8_t>(static_cast<int8_t>(v)));
        else if (v >= -128)  { sink.ensure(2u); char* p = sink.raw_cursor(); p[0] = char(0xd0u); p[1] = char(static_cast<int8_t>(v)); sink.set_raw_cursor(p + 2); }
        else if (v >= -32768) sink.put_tag_be16(0xd1u, static_cast<uint16_t>(static_cast<int16_t>(v)));
        else if (v >= INT32_MIN) sink.put_tag_be32(0xd2u, static_cast<uint32_t>(static_cast<int32_t>(v)));
        else                 sink.put_tag_be64(0xd3u, static_cast<uint64_t>(v));
    }

    static VELORI_AINLINE void emit_f64(velori::detail::ByteSink& sink, double v) {
        sink.put_tag_be64(0xcbu, std::bit_cast<uint64_t>(v));
    }

    static VELORI_AINLINE void emit_string(velori::detail::ByteSink& sink, std::string_view sv) {
        const size_t n = sv.size();
        if (n <= 31u) [[likely]] {
            sink.ensure(1u + n);
            char* p = sink.raw_cursor();
            *p++ = static_cast<char>(0xa0u | static_cast<uint8_t>(n));
            if (n > 0u) std::memcpy(p, sv.data(), n);
            sink.set_raw_cursor(p + n);
            return;
        }
        if (n <= 0xffu)        { sink.put_u8(0xd9u); sink.put_u8(static_cast<uint8_t>(n)); }
        else if (n <= 0xffffu) sink.put_tag_be16(0xdau, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xdbu, static_cast<uint32_t>(n));
        sink.put_sv(sv);
    }

    static VELORI_AINLINE void emit_bytes(velori::detail::ByteSink& sink, std::span<const std::byte> b) {
        const size_t n = b.size();
        if (n <= 0xffu)        { sink.put_u8(0xc4u); sink.put_u8(static_cast<uint8_t>(n)); }
        else if (n <= 0xffffu) sink.put_tag_be16(0xc5u, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xc6u, static_cast<uint32_t>(n));
        sink.put_bytes(b);
    }

    static VELORI_AINLINE void begin_array(velori::detail::ByteSink& sink, size_t n) {
        if (n <= 15u)          sink.put_u8(static_cast<uint8_t>(0x90u | n));
        else if (n <= 0xffffu) sink.put_tag_be16(0xdcu, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xddu, static_cast<uint32_t>(n));
    }
    static VELORI_AINLINE void before_element(velori::detail::ByteSink&, size_t) {}
    static VELORI_AINLINE void end_array(velori::detail::ByteSink&) {}

    static VELORI_AINLINE void begin_object(velori::detail::ByteSink& sink, size_t n) {
        if (n <= 15u)          sink.put_u8(static_cast<uint8_t>(0x80u | n));
        else if (n <= 0xffffu) sink.put_tag_be16(0xdeu, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xdfu, static_cast<uint32_t>(n));
    }
    static VELORI_AINLINE void emit_key(velori::detail::ByteSink& sink, std::string_view k, size_t) {
        emit_string(sink, k);
    }
    static VELORI_AINLINE void end_object(velori::detail::ByteSink&) {}
};

namespace detail {

// Fast binary serializer dispatching `FlatMsgPackLayout<Clean>` into ONE `sink.ensure(bound)`
template <typename T>
void write_msgpack_fast(velori::detail::ByteSink& sink, const T& raw_val) {
    const auto& val = serde::detail::unwrap_all(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;

    if constexpr (reflect::ReflectableAggregate<Clean> && FlatMsgPackLayout<Clean>::kEligible) {
        using Layout = FlatMsgPackLayout<Clean>;
        constexpr size_t N = Layout::N;
        const auto refs = reflect::detail::tie_fields<N>(val);
        const size_t bound = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            return Layout::kFixedKeyBytes + (max_msgpack_field_bytes(std::get<Is>(refs)) + ...);
        }(std::make_index_sequence<N>{});
        sink.ensure(bound);
        char* __restrict p = sink.raw_cursor();
        *p++ = static_cast<char>(0x80u | N);
        [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            auto emit_one = [&]<size_t I>() __attribute__((always_inline)) {
                constexpr auto pk = Layout::kKeys[I];
                std::memcpy(p, pk.wire.data(), pk.wire_len);
                p += pk.wire_len;
                write_msgpack_field_raw(p, std::get<I>(refs));
            };
            (emit_one.template operator()<Is>(), ...);
        }(std::make_index_sequence<N>{});
        sink.set_raw_cursor(p);
    } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
        MsgPackEmitter::begin_array(sink, val.size());
        for (const auto& item : val) write_msgpack_fast(sink, item);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        MsgPackEmitter::begin_object(sink, N);
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
            MsgPackEmitter::emit_string(sink, fn);
            write_msgpack_fast(sink, f);
        });
    } else {
        dialect::emit_reflected<MsgPackEmitter>(sink, val);
    }
}

// Fast speculative flat-struct sequence / root decoder (`Payload { std::vector<Job> }` & `std::vector<Job>`)
template <typename SeqT>
[[nodiscard]] bool try_decode_flat_msgpack_seq(
    const uint8_t*& __restrict p, const uint8_t* const end, SeqT& out, bool forbid_views) {
    using ElemT = typename SeqT::value_type;
    if constexpr (!FlatMsgPackLayout<ElemT>::kEligible) {
        (void)p; (void)end; (void)out; (void)forbid_views;
        return false;
    } else {
        if (p >= end) return false;
        const uint8_t tag = *p;
        size_t count = 0;
        const uint8_t* cur = p + 1;
        if ((tag & 0xf0u) == 0x90u) {
            count = tag & 0x0fu;
        } else if (tag == 0xdcu) {
            if (end - cur < 2) return false;
            uint16_t r = 0; std::memcpy(&r, cur, 2u); cur += 2;
            count = (std::endian::native == std::endian::little) ? velori::detail::bswap16(r) : r;
        } else if (tag == 0xddu) {
            if (end - cur < 4) return false;
            uint32_t r = 0; std::memcpy(&r, cur, 4u); cur += 4;
            count = (std::endian::native == std::endian::little) ? velori::detail::bswap32(r) : r;
        } else {
            return false;
        }
        if (static_cast<size_t>(end - cur) < count * 2u) return false;
        out.clear();
        if constexpr (requires { out.reserve(size_t{}); }) out.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            ElemT item{};
            if (!try_decode_flat_msgpack_struct(cur, end, item, forbid_views)) return false;
            out.push_back(std::move(item));
        }
        p = cur;
        return true;
    }
}

template <typename T>
[[nodiscard]] bool try_read_msgpack_fast_root(std::string_view input, T& raw_out, bool forbid_views) {
    auto& out = serde::detail::unwrap_all(raw_out);
    using Clean = std::remove_cvref_t<decltype(out)>;
    const auto* p = reinterpret_cast<const uint8_t*>(input.data());
    const auto* const end = p + input.size();

    if constexpr (reflect::ReflectableAggregate<Clean> && FlatMsgPackLayout<Clean>::kEligible) {
        return try_decode_flat_msgpack_struct(p, end, out, forbid_views) && p == end;
    } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
        return try_decode_flat_msgpack_seq(p, end, out, forbid_views) && p == end;
    } else if constexpr (reflect::ReflectableAggregate<Clean> && reflect::field_count_v<Clean> == 1u) {
        // Common 1-field envelope (`struct Payload { std::vector<Job> jobs; }`)!
        using KeyMap = reflect::CompileTimeKeyMap<Clean>;
        constexpr auto kName = KeyMap::kNames[0];
        if constexpr (kName.size() <= 31u) {
            auto refs = reflect::detail::tie_fields<1u>(out);
            auto& f0 = serde::detail::unwrap_all(std::get<0>(refs));
            using F0 = std::remove_cvref_t<decltype(f0)>;
            if constexpr (reflect::SequenceContainerLike<F0> && !reflect::is_byte_vector_v<F0>) {
                if constexpr (FlatMsgPackLayout<typename F0::value_type>::kEligible) {
                    if (static_cast<size_t>(end - p) >= 2u + kName.size() &&
                        p[0] == 0x81u && p[1] == static_cast<uint8_t>(0xa0u | kName.size()) &&
                        std::memcmp(p + 2u, kName.data(), kName.size()) == 0) [[likely]] {
                        p += 2u + kName.size();
                        return try_decode_flat_msgpack_seq(p, end, f0, forbid_views) && p == end;
                    }
                }
            }
        }
        return false;
    } else {
        return false;
    }
}

} // namespace detail

[[nodiscard]] inline Result<void> validate(std::string_view input) {
    return dialect::validate<MsgPackDialect>(input);
}

[[nodiscard]] inline Result<void> validate(std::span<const std::byte> input) {
    return validate(std::string_view(reinterpret_cast<const char*>(input.data()), input.size()));
}

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input) {
    return dialect::parse_dom_into<MsgPackDialect>(doc, input);
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input) {
        return msgpack::parse_into(doc, input);
    }
};

[[nodiscard]] inline Result<Document> parse(std::string_view input) {
    Document doc;
    auto r = parse_into(doc, input);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [](Document& d, std::string_view sv) {
        return parse_into(d, sv);
    });
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    if (detail::try_read_msgpack_fast_root(input, out, forbid_views)) [[likely]] {
        return {};
    }
    return dialect::read_direct_into<MsgPackDialect, T>(input, out, forbid_views);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::span<const std::byte> input, T& out, bool forbid_views = false) {
    return read_direct_into<T>(std::string_view(reinterpret_cast<const char*>(input.data()), input.size()), out, forbid_views);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<T>(input, out, forbid_views);
    if (!r) return r.error();
    return out;
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::span<const std::byte> input, bool forbid_views = false) {
    return read_direct<T>(std::string_view(reinterpret_cast<const char*>(input.data()), input.size()), forbid_views);
}

template <typename T>
void to_bytes_into(const T& val, std::string& out) {
    velori::detail::ByteSink sink(out, 512u);
    detail::write_msgpack_fast(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_bytes(const T& val) {
    velori::detail::ByteSink sink(512u);
    detail::write_msgpack_fast(sink, val);
    return sink.to_string();
}

[[nodiscard]] inline std::string write_bytes(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    dialect::emit_dom_node<MsgPackEmitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace velori::msgpack
