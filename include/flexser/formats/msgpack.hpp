// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/msgpack.hpp — Declarative Binary MessagePack Dialect & Emitter
// ============================================================================

#include "../core/facade.hpp"
#include "../core/tlv_engine.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace flexser::msgpack {

struct MsgPackDialect {
    static constexpr Format kFormat = Format::MsgPack;
    static constexpr bool allows_reopened_paths = false;
    static constexpr core::KeyFrameSpec kKeySpec{"", "", '\0', nullptr, core::KeyLenMode::FixStrA0};
    static constexpr core::KeyFrameSpec kFirstKeySpec = kKeySpec;
    static constexpr core::KeyFrameSpec kNextKeySpec = kKeySpec;

    template <size_t N>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const uint8_t*& __restrict q, const uint8_t* safe_end, const uint8_t* end) noexcept {
        if constexpr (N <= 15u) {
            if (q >= safe_end || *q != static_cast<uint8_t>(0x80u | N)) [[unlikely]] return false;
            ++q; return true;
        } else {
            uint64_t cnt = 0;
            if (q >= end || *q != 0xdeu) [[unlikely]] return false;
            ++q;
            return core::tlv::read_be_uint<2u>(q, end, cnt) && cnt == N;
        }
    }
    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(const uint8_t*&, const uint8_t*) noexcept { return true; }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_scalar_reg(
        const uint8_t*& __restrict q, const uint8_t*, const uint8_t* end, bool, bool forbid_views, F& fref) {
        if (q >= end) [[unlikely]] return false;
        const uint8_t tag = *q++;
        if constexpr (std::same_as<F, bool>) {
            if (tag != 0xc2u && tag != 0xc3u) [[unlikely]] return false;
            fref = (tag == 0xc3u); return true;
        } else if constexpr (std::is_integral_v<F> && std::is_unsigned_v<F>) {
            uint64_t v = tag;
            if (tag > 0x7fu) {
                const bool ok = (tag == 0xccu) ? core::tlv::read_be_uint<1u>(q, end, v) :
                                (tag == 0xcdu) ? core::tlv::read_be_uint<2u>(q, end, v) :
                                (tag == 0xceu) ? core::tlv::read_be_uint<4u>(q, end, v) :
                                (tag == 0xcfu) ? core::tlv::read_be_uint<8u>(q, end, v) : false;
                if (!ok) [[unlikely]] return false;
            }
            if (v > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(v); return true;
        } else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>) {
            int64_t sv = 0;
            if (tag <= 0x7fu) sv = tag;
            else if (tag >= 0xe0u) sv = static_cast<int8_t>(tag);
            else if (tag >= 0xccu && tag <= 0xcfu) {
                uint64_t uv = 0;
                const bool ok = (tag == 0xccu) ? core::tlv::read_be_uint<1u>(q, end, uv) :
                                (tag == 0xcdu) ? core::tlv::read_be_uint<2u>(q, end, uv) :
                                (tag == 0xceu) ? core::tlv::read_be_uint<4u>(q, end, uv) :
                                                 core::tlv::read_be_uint<8u>(q, end, uv);
                if (!ok || uv > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) [[unlikely]] return false;
                sv = static_cast<int64_t>(uv);
            } else {
                const bool ok = (tag == 0xd0u) ? core::tlv::read_be_sint<1u>(q, end, sv) :
                                (tag == 0xd1u) ? core::tlv::read_be_sint<2u>(q, end, sv) :
                                (tag == 0xd2u) ? core::tlv::read_be_sint<4u>(q, end, sv) :
                                (tag == 0xd3u) ? core::tlv::read_be_sint<8u>(q, end, sv) : false;
                if (!ok) [[unlikely]] return false;
            }
            if (sv < static_cast<int64_t>(std::numeric_limits<F>::min()) ||
                sv > static_cast<int64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(sv); return true;
        } else if constexpr (std::is_floating_point_v<F>) {
            uint64_t bits = 0;
            if (tag == 0xcbu && core::tlv::read_be_uint<8u>(q, end, bits)) [[likely]] {
                const double dv = std::bit_cast<double>(bits);
                if constexpr (std::same_as<F, float>) { if (std::isfinite(dv) && !std::isfinite(static_cast<float>(dv))) return false; }
                fref = static_cast<F>(dv); return true;
            }
            if (tag == 0xcau && core::tlv::read_be_uint<4u>(q, end, bits)) {
                fref = static_cast<F>(std::bit_cast<float>(static_cast<uint32_t>(bits))); return true;
            }
            if (tag <= 0x7fu) { fref = static_cast<F>(tag); return true; }
            return false;
        } else if constexpr (std::same_as<F, std::string_view> || std::same_as<F, std::string>) {
            uint64_t n = 0;
            if ((tag & 0xe0u) == 0xa0u) [[likely]] n = tag & 0x1fu;
            else if (!((tag == 0xd9u && core::tlv::read_be_uint<1u>(q, end, n)) ||
                       (tag == 0xdau && core::tlv::read_be_uint<2u>(q, end, n)) ||
                       (tag == 0xdbu && core::tlv::read_be_uint<4u>(q, end, n)))) return false;
            return core::tlv::read_slice_reg(q, end, static_cast<size_t>(n), forbid_views, fref);
        } else if constexpr (reflect::is_byte_span_v<F> || reflect::is_byte_vector_v<F>) {
            uint64_t n = 0;
            if (!((tag == 0xc4u && core::tlv::read_be_uint<1u>(q, end, n)) ||
                  (tag == 0xc5u && core::tlv::read_be_uint<2u>(q, end, n)) ||
                  (tag == 0xc6u && core::tlv::read_be_uint<4u>(q, end, n)))) return false;
            return core::tlv::read_slice_reg(q, end, static_cast<size_t>(n), forbid_views, fref);
        } else {
            return false;
        }
    }

    [[nodiscard]] static bool skip_value(dialect::ByteCursor& cur, Error& err) noexcept {
        dialect::ValidateSink vs{}; return parse_value(cur, vs, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::ByteCursor& cur, Sink& sink, Error& err) {
        const size_t val_off = cur.offset();
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;
        if (tag <= 0x7fu) return sink.on_u64(tag, val_off, err);
        if (tag >= 0xe0u) return sink.on_i64(static_cast<int8_t>(tag), val_off, err);
        if ((tag & 0xe0u) == 0xa0u) { dialect::StringToken s{}; return cur.slice_str(tag & 0x1fu, s, err) && sink.on_string(s, err); }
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
            case 0xcau: { float fv = 0;   return cur.read_f32_be(fv, err) && sink.on_f64(fv, val_off, err); }
            case 0xcbu: { double dv = 0;  return cur.read_f64_be(dv, err) && sink.on_f64(dv, val_off, err); }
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
                uint8_t et = 0; dialect::BytesToken b{};
                return cur.read_u8(et, err) && cur.slice_bytes(size_t{1} << (tag - 0xd4u), b, err) && sink.on_bytes(b, err);
            }
            case 0xc7u: { uint8_t n = 0, et = 0;  dialect::BytesToken b{}; return cur.read_u8(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc8u: { uint16_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be16(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case 0xc9u: { uint32_t n = 0; uint8_t et = 0; dialect::BytesToken b{}; return cur.read_be32(n, err) && cur.read_u8(et, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            default: err = Error{ErrorCode::InvalidSyntax, val_off, "reserved 0xc1 byte in MessagePack"}; return false;
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::ByteCursor cur(input);
        return parse_value(cur, sink, err) &&
               (cur.eof() || cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after MessagePack root"));
    }

private:
    template <typename Sink>
    [[nodiscard]] static bool parse_array_n(dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, Error& err) {
        if (!cur.enter_depth(err)) return false;
        const bool ok = sink.enter_array(count, off, [&](auto& arr, Error& ae) -> bool {
            size_t i = 0;
            using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
            if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>()) {
                if (cur.remaining_depth() >= 2u) [[likely]] {
                    const uint8_t* p = cur.raw_ptr();
                    if (arr.idx == 0u && arr.seq.size() < count && count <= 65536u &&
                        static_cast<size_t>(cur.end_ptr() - p) >= count) arr.seq.resize(count);
                    (void)dialect::fast::decode_struct_seq<MsgPackDialect>(
                        p, cur.safe_end_ptr(), cur.end_ptr(), false, arr, count, i,
                        [](const uint8_t*) noexcept { return true; },
                        [](const uint8_t*&) noexcept { return dialect::fast::SeqSpecStep::Continue; });
                    cur.set_raw_ptr(p);
                }
            }
            for (; i < count; ++i) {
                if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, ae)) return false;
            }
            return true;
        }, err);
        cur.leave_depth(); return ok;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_map_n(dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, Error& err) {
        if (!cur.enter_depth(err)) return false;
        const bool ok = sink.enter_object(count, off, [&](auto& obj, Error& oe) -> bool {
            size_t parsed = 0;
            using ScopeT = std::remove_cvref_t<decltype(obj)>;
            if constexpr (ScopeT::kIsStructScope) {
                const auto st = obj.template try_parse_ordered_fields<kKeySpec>(
                    [&]<size_t K, size_t, auto ent, auto>(Error&) -> dialect::OrderedFieldStep {
                        if (K >= count) return dialect::OrderedFieldStep::EarlyEnd;
                        if constexpr (ent.len > 0u) {
                            if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] { ++parsed; return dialect::OrderedFieldStep::Matched; }
                        }
                        return dialect::OrderedFieldStep::FallbackMidPair;
                    },
                    [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); }, oe);
                if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                if (st == dialect::OrderedFieldStep::Error) return false;
                if (st == dialect::OrderedFieldStep::Matched && parsed == count) [[likely]] return true;
            }
            for (; parsed < count; ++parsed) {
                uint8_t ktag = 0; dialect::StringToken key{};
                if (!cur.read_u8(ktag, oe)) return false;
                const bool kok = ((ktag & 0xe0u) == 0xa0u) ? cur.slice_str(ktag & 0x1fu, key, oe) :
                                 (ktag == 0xd9u) ? ([&]{ uint8_t n=0; return cur.read_u8(n, oe) && cur.slice_str(n, key, oe); }()) :
                                 (ktag == 0xdau) ? ([&]{ uint16_t n=0; return cur.read_be16(n, oe) && cur.slice_str(n, key, oe); }()) :
                                 (ktag == 0xdbu) ? ([&]{ uint32_t n=0; return cur.read_be32(n, oe) && cur.slice_str(n, key, oe); }()) :
                                 (oe = Error{ErrorCode::TypeMismatch, cur.offset() - 1u, "expected string map key"}, false);
                if (!kok || !obj.on_key(key, [&](auto& fs, Error& fe) { return parse_value(cur, fs, fe); },
                                        [&](Error& se) { return skip_value(cur, se); }, oe)) return false;
            }
            return true;
        }, err);
        cur.leave_depth(); return ok;
    }
};

struct MsgPackEmitter {
    static constexpr bool kNeedsExactContainerCount = true;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = false;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr core::KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, core::KeyLenMode::FixStrA0};

    static FLEXSER_AINLINE void write_u64_at(char*& __restrict p, uint64_t v) noexcept {
        if (v <= 0x7fu) *p++ = char(v);
        else if (v <= 0xffu) { *p++ = char(0xccu); *p++ = char(v); }
        else if (v <= 0xffffu) core::tlv::write_be16_at(p, 0xcdu, uint16_t(v));
        else if (v <= 0xffffffffULL) core::tlv::write_be32_at(p, 0xceu, uint32_t(v));
        else core::tlv::write_be64_at(p, 0xcfu, v);
    }
    static FLEXSER_AINLINE void write_i64_at(char*& __restrict p, int64_t v) noexcept {
        if (v >= 0) { write_u64_at(p, uint64_t(v)); return; }
        if (v >= -32) *p++ = char(int8_t(v));
        else if (v >= -128) { *p++ = char(0xd0u); *p++ = char(int8_t(v)); }
        else if (v >= -32768) core::tlv::write_be16_at(p, 0xd1u, uint16_t(int16_t(v)));
        else if (v >= INT32_MIN) core::tlv::write_be32_at(p, 0xd2u, uint32_t(int32_t(v)));
        else core::tlv::write_be64_at(p, 0xd3u, uint64_t(v));
    }
    static FLEXSER_AINLINE void write_str_hdr_at(char*& __restrict p, size_t n, uint8_t t8, uint8_t t16, uint8_t t32, bool fix) noexcept {
        if (fix && n <= 31u) [[likely]] *p++ = char(0xa0u | uint8_t(n));
        else if (n <= 0xffu) { *p++ = char(t8); *p++ = char(n); }
        else if (n <= 0xffffu) core::tlv::write_be16_at(p, t16, uint16_t(n));
        else core::tlv::write_be32_at(p, t32, uint32_t(n));
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_u8(0xc0u); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_u8(v ? 0xc3u : 0xc2u); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.ensure(9u); char* p = s.raw_cursor(); write_u64_at(p, v); s.set_raw_cursor(p); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.ensure(9u); char* p = s.raw_cursor(); write_i64_at(p, v); s.set_raw_cursor(p); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_tag_be64(0xcbu, std::bit_cast<uint64_t>(v)); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) {
        s.ensure(5u + sv.size()); char* p = s.raw_cursor();
        write_str_hdr_at(p, sv.size(), 0xd9u, 0xdau, 0xdbu, true);
        if (!sv.empty()) { std::memcpy(p, sv.data(), sv.size()); p += sv.size(); }
        s.set_raw_cursor(p);
    }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        s.ensure(5u + b.size()); char* p = s.raw_cursor();
        write_str_hdr_at(p, b.size(), 0xc4u, 0xc5u, 0xc6u, false);
        if (!b.empty()) { std::memcpy(p, b.data(), b.size()); p += b.size(); }
        s.set_raw_cursor(p);
    }
    static void begin_array(flexser::detail::ByteSink& s, size_t n) {
        if (n <= 15u) s.put_u8(uint8_t(0x90u | n));
        else if (n <= 0xffffu) s.put_tag_be16(0xdcu, uint16_t(n));
        else s.put_tag_be32(0xddu, uint32_t(n));
    }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink&) {}
    static void begin_object(flexser::detail::ByteSink& s, size_t n) {
        if (n <= 15u) s.put_u8(uint8_t(0x80u | n));
        else if (n <= 0xffffu) s.put_tag_be16(0xdeu, uint16_t(n));
        else s.put_tag_be32(0xdfu, uint32_t(n));
    }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t) { emit_string(s, k); }
    static void end_object(flexser::detail::ByteSink&) {}

    template <typename F>
    static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::is_arithmetic_v<Clean>) return 10u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return v.size() + 6u;
        else return std::string_view(v).size() + 6u;
    }
    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t n) noexcept {
        if (n <= 15u) [[likely]] *p++ = char(0x80u | uint8_t(n));
        else core::tlv::write_be16_at(p, 0xdeu, uint16_t(n));
    }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*&) noexcept {}
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*&) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) *p++ = char(v ? 0xc3u : 0xc2u);
        else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) write_i64_at(p, v);
        else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) write_u64_at(p, v);
        else if constexpr (std::is_floating_point_v<Clean>) core::tlv::write_be64_at(p, 0xcbu, std::bit_cast<uint64_t>(double(v)));
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            write_str_hdr_at(p, v.size(), 0xc4u, 0xc5u, 0xc6u, false);
            if (!v.empty()) { std::memcpy(p, v.data(), v.size()); p += v.size(); }
        } else {
            const std::string_view sv(v);
            write_str_hdr_at(p, sv.size(), 0xd9u, 0xdau, 0xdbu, true);
            if (!sv.empty()) { std::memcpy(p, sv.data(), sv.size()); p += sv.size(); }
        }
    }
};

FLEXSER_DEFINE_DIALECT_API_NO_OPTS(MsgPackDialect)

[[nodiscard]] inline Result<void> validate(std::span<const std::byte> in) {
    return validate(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()));
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::span<const std::byte> in, T& out, bool fv = false) {
    return read_direct_into<T>(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()), out, fv);
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::span<const std::byte> in, bool fv = false) {
    return read_direct<T>(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()), fv);
}
template <typename T>
inline void to_bytes_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 512u); dialect::emit_reflected<MsgPackEmitter>(sink, val); sink.finish_into_target();
}
template <typename T>
[[nodiscard]] inline std::string to_bytes(const T& val) {
    flexser::detail::ByteSink sink(512u); dialect::emit_reflected<MsgPackEmitter>(sink, val); return sink.to_string();
}
[[nodiscard]] inline std::string write_bytes(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u); dialect::emit_dom_node<MsgPackEmitter>(sink, doc.root()); return sink.to_string();
}

} // namespace flexser::msgpack
