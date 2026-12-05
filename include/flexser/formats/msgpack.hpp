// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/msgpack.hpp — Pure Binary MessagePack Dialect Over `core/dialect.hpp`
// ----------------------------------------------------------------------------
// Zero format-specific struct layout patches (`0` `FlatMsgPackLayout`):
//   - `MsgPackDialect` uses `dsl::ByteCursor` + `ScopedValueSink` (`try_parse_ordered_fields`
//     automatically compiles `\xa0|len + key` wire headers into 64-bit register compares).
//   - `MsgPackEmitter` uses `dialect::emit_reflected<MsgPackEmitter>` with `KeyLenMode::FixStrA0`
//     for single-reservation register-cursor binary serialization!
// ============================================================================

#include "../core/dialect.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::msgpack {

struct MsgPackDialect {
    static constexpr Format kFormat = Format::MsgPack;
    static constexpr bool allows_reopened_paths = false;
    static constexpr core::KeyFrameSpec kKeySpec{"", "", '\0', nullptr, core::KeyLenMode::FixStrA0};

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

    [[nodiscard]] static FLEXSER_AINLINE bool read_key_token(
        dialect::ByteCursor& cur, dialect::StringToken& key, Error& err) noexcept {
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;
        if ((tag & 0xe0u) == 0xa0u) [[likely]] return cur.slice_str(tag & 0x1fu, key, err);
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
            size_t parsed = 0;
            using ScopeT = std::remove_cvref_t<decltype(obj)>;
            if constexpr (ScopeT::kIsStructScope) {
                const auto st = obj.template try_parse_ordered_fields<kKeySpec>(
                    [&]<size_t K, size_t /*I*/, auto ent, auto /*plain*/>(Error&) __attribute__((always_inline))
                        -> dialect::OrderedFieldStep {
                        if (K >= count) return dialect::OrderedFieldStep::EarlyEnd;
                        if constexpr (ent.len > 0u) {
                            if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                ++parsed;
                                return dialect::OrderedFieldStep::Matched;
                            }
                        }
                        return dialect::OrderedFieldStep::FallbackMidPair;
                    },
                    [&](auto& fsink, Error& fe) __attribute__((always_inline)) -> bool {
                        return parse_value(cur, fsink, fe);
                    },
                    oe);
                if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                if (st == dialect::OrderedFieldStep::Error) return false;
                if (st == dialect::OrderedFieldStep::Matched && parsed == count) [[likely]] return true;
            }

            for (; parsed < count; ++parsed) {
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
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr core::KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, core::KeyLenMode::FixStrA0};

    static FLEXSER_AINLINE void emit_null(flexser::detail::ByteSink& sink) { sink.put_u8(0xc0u); }
    static FLEXSER_AINLINE void emit_bool(flexser::detail::ByteSink& sink, bool v) { sink.put_u8(v ? 0xc3u : 0xc2u); }

    static FLEXSER_AINLINE void emit_u64(flexser::detail::ByteSink& sink, uint64_t v) {
        if (v <= 0x7fu)              sink.put_u8(static_cast<uint8_t>(v));
        else if (v <= 0xffu)         { sink.ensure(2u); char* p = sink.raw_cursor(); p[0] = char(0xccu); p[1] = char(v); sink.set_raw_cursor(p + 2); }
        else if (v <= 0xffffu)       sink.put_tag_be16(0xcdu, static_cast<uint16_t>(v));
        else if (v <= 0xffffffffULL) sink.put_tag_be32(0xceu, static_cast<uint32_t>(v));
        else                         sink.put_tag_be64(0xcfu, v);
    }

    static FLEXSER_AINLINE void emit_i64(flexser::detail::ByteSink& sink, int64_t v) {
        if (v >= 0)           { emit_u64(sink, static_cast<uint64_t>(v)); return; }
        if (v >= -32)         sink.put_u8(static_cast<uint8_t>(static_cast<int8_t>(v)));
        else if (v >= -128)   { sink.ensure(2u); char* p = sink.raw_cursor(); p[0] = char(0xd0u); p[1] = char(static_cast<int8_t>(v)); sink.set_raw_cursor(p + 2); }
        else if (v >= -32768) sink.put_tag_be16(0xd1u, static_cast<uint16_t>(static_cast<int16_t>(v)));
        else if (v >= INT32_MIN) sink.put_tag_be32(0xd2u, static_cast<uint32_t>(static_cast<int32_t>(v)));
        else                  sink.put_tag_be64(0xd3u, static_cast<uint64_t>(v));
    }

    static FLEXSER_AINLINE void emit_f64(flexser::detail::ByteSink& sink, double v) {
        sink.put_tag_be64(0xcbu, std::bit_cast<uint64_t>(v));
    }

    static FLEXSER_AINLINE void emit_string(flexser::detail::ByteSink& sink, std::string_view sv) {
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

    static FLEXSER_AINLINE void emit_bytes(flexser::detail::ByteSink& sink, std::span<const std::byte> b) {
        const size_t n = b.size();
        if (n <= 0xffu)        { sink.put_u8(0xc4u); sink.put_u8(static_cast<uint8_t>(n)); }
        else if (n <= 0xffffu) sink.put_tag_be16(0xc5u, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xc6u, static_cast<uint32_t>(n));
        sink.put_bytes(b);
    }

    static FLEXSER_AINLINE void begin_array(flexser::detail::ByteSink& sink, size_t n) {
        if (n <= 15u)          sink.put_u8(static_cast<uint8_t>(0x90u | n));
        else if (n <= 0xffffu) sink.put_tag_be16(0xdcu, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xddu, static_cast<uint32_t>(n));
    }
    static FLEXSER_AINLINE void before_element(flexser::detail::ByteSink&, size_t) {}
    static FLEXSER_AINLINE void end_array(flexser::detail::ByteSink&) {}

    static FLEXSER_AINLINE void begin_object(flexser::detail::ByteSink& sink, size_t n) {
        if (n <= 15u)          sink.put_u8(static_cast<uint8_t>(0x80u | n));
        else if (n <= 0xffffu) sink.put_tag_be16(0xdeu, static_cast<uint16_t>(n));
        else                   sink.put_tag_be32(0xdfu, static_cast<uint32_t>(n));
    }
    static FLEXSER_AINLINE void emit_key(flexser::detail::ByteSink& sink, std::string_view k, size_t) {
        emit_string(sink, k);
    }
    static FLEXSER_AINLINE void end_object(flexser::detail::ByteSink&) {}

    // Fast single-reservation hooks for `dialect::emit_reflected<MsgPackEmitter>`
    template <typename F>
    static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) return 1u;
        else if constexpr (std::is_integral_v<Clean> || std::is_floating_point_v<Clean>) return 9u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return 5u + v.size();
        else return 5u + std::string_view(v).size();
    }

    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t n) noexcept {
        if (n <= 15u) [[likely]] {
            *p++ = static_cast<char>(0x80u | n);
        } else {
            *p++ = static_cast<char>(0xdeu);
            const uint16_t be = (std::endian::native == std::endian::little)
                                    ? flexser::detail::bswap16(static_cast<uint16_t>(n))
                                    : static_cast<uint16_t>(n);
            std::memcpy(p, &be, 2u);
            p += 2;
        }
    }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*&) noexcept {}
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*&) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(
        flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) {
            *p++ = static_cast<char>(v ? 0xc3u : 0xc2u);
        } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
            const auto uv = static_cast<uint64_t>(v);
            if (uv <= 0x7fu) { *p++ = static_cast<char>(uv); }
            else if (uv <= 0xffu) { p[0] = char(0xccu); p[1] = char(uv); p += 2; }
            else if (uv <= 0xffffu) {
                *p++ = char(0xcdu);
                const uint16_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(uint16_t(uv)) : uint16_t(uv);
                std::memcpy(p, &be, 2u); p += 2;
            } else if (uv <= 0xffffffffULL) {
                *p++ = char(0xceu);
                const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(uint32_t(uv)) : uint32_t(uv);
                std::memcpy(p, &be, 4u); p += 4;
            } else {
                *p++ = char(0xcfu);
                const uint64_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(uv) : uv;
                std::memcpy(p, &be, 8u); p += 8;
            }
        } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
            const auto iv = static_cast<int64_t>(v);
            if (iv >= 0) {
                flexser::detail::ByteSink* dummy = nullptr;
                write_fast_scalar_unchecked(*dummy, p, static_cast<uint64_t>(iv), 0u);
            } else if (iv >= -32) { *p++ = static_cast<char>(static_cast<int8_t>(iv)); }
            else if (iv >= -128) { p[0] = char(0xd0u); p[1] = char(static_cast<int8_t>(iv)); p += 2; }
            else if (iv >= -32768) {
                *p++ = char(0xd1u);
                const uint16_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(uint16_t(int16_t(iv))) : uint16_t(int16_t(iv));
                std::memcpy(p, &be, 2u); p += 2;
            } else if (iv >= INT32_MIN) {
                *p++ = char(0xd2u);
                const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(uint32_t(int32_t(iv))) : uint32_t(int32_t(iv));
                std::memcpy(p, &be, 4u); p += 4;
            } else {
                *p++ = char(0xd3u);
                const uint64_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(uint64_t(iv)) : uint64_t(iv);
                std::memcpy(p, &be, 8u); p += 8;
            }
        } else if constexpr (std::same_as<Clean, float>) {
            *p++ = char(0xcau);
            const uint32_t bits = std::bit_cast<uint32_t>(v);
            const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(bits) : bits;
            std::memcpy(p, &be, 4u); p += 4;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            *p++ = char(0xcbu);
            const uint64_t bits = std::bit_cast<uint64_t>(static_cast<double>(v));
            const uint64_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(bits) : bits;
            std::memcpy(p, &be, 8u); p += 8;
        } else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            const size_t n = v.size();
            if (n <= 0xffu) { p[0] = char(0xc4u); p[1] = char(n); p += 2; }
            else if (n <= 0xffffu) {
                *p++ = char(0xc5u);
                const uint16_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(uint16_t(n)) : uint16_t(n);
                std::memcpy(p, &be, 2u); p += 2;
            } else {
                *p++ = char(0xc6u);
                const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(uint32_t(n)) : uint32_t(n);
                std::memcpy(p, &be, 4u); p += 4;
            }
            if (n > 0u) { std::memcpy(p, v.data(), n); p += n; }
        } else {
            const std::string_view sv(v);
            const size_t n = sv.size();
            if (n <= 31u) [[likely]] { *p++ = static_cast<char>(0xa0u | static_cast<uint8_t>(n)); }
            else if (n <= 0xffu) { p[0] = char(0xd9u); p[1] = char(n); p += 2; }
            else if (n <= 0xffffu) {
                *p++ = char(0xdau);
                const uint16_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(uint16_t(n)) : uint16_t(n);
                std::memcpy(p, &be, 2u); p += 2;
            } else {
                *p++ = char(0xdbu);
                const uint32_t be = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(uint32_t(n)) : uint32_t(n);
                std::memcpy(p, &be, 4u); p += 4;
            }
            if (n > 0u) { std::memcpy(p, sv.data(), n); p += n; }
        }
    }
};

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
    return flexser::detail::parse_owned_with(std::forward<S>(input), [](Document& d, std::string_view sv) {
        return parse_into(d, sv);
    });
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<MsgPackDialect, T>(input, out, forbid_views);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::span<const std::byte> input, T& out, bool forbid_views = false) {
    return read_direct_into<T>(std::string_view(reinterpret_cast<const char*>(input.data()), input.size()), out, forbid_views);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<MsgPackDialect, T>(input, forbid_views);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::span<const std::byte> input, bool forbid_views = false) {
    return read_direct<T>(std::string_view(reinterpret_cast<const char*>(input.data()), input.size()), forbid_views);
}

template <typename T>
void to_bytes_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 512u);
    dialect::emit_reflected<MsgPackEmitter>(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_bytes(const T& val) {
    flexser::detail::ByteSink sink(512u);
    dialect::emit_reflected<MsgPackEmitter>(sink, val);
    return sink.to_string();
}

[[nodiscard]] inline std::string write_bytes(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    dialect::emit_dom_node<MsgPackEmitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::msgpack
