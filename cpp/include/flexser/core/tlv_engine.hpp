// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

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
    if constexpr (Bytes == 1u) out = static_cast<uint8_t>(*q++);
    else if constexpr (Bytes == 2u) { uint16_t r = 0; std::memcpy(&r, q, 2u); q += 2; out = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(r) : r; }
    else if constexpr (Bytes == 4u) { uint32_t r = 0; std::memcpy(&r, q, 4u); q += 4; out = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(r) : r; }
    else { uint64_t r = 0; std::memcpy(&r, q, 8u); q += 8; out = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(r) : r; }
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

template <typename Spec, typename PtrT>
[[nodiscard]] FLEXSER_AINLINE bool read_tagged_uint(
    uint8_t tag, PtrT& __restrict q, const PtrT end, uint64_t& v) noexcept {
    return (tag == Spec::kUint8Tag)  ? read_be_uint<1u>(q, end, v) :
           (tag == Spec::kUint16Tag) ? read_be_uint<2u>(q, end, v) :
           (tag == Spec::kUint32Tag) ? read_be_uint<4u>(q, end, v) :
           (tag == Spec::kUint64Tag) ? read_be_uint<8u>(q, end, v) : false;
}

template <typename Spec, typename PtrT>
[[nodiscard]] FLEXSER_AINLINE bool read_tagged_sint(
    uint8_t tag, PtrT& __restrict q, const PtrT end, int64_t& v) noexcept {
    return (tag == Spec::kInt8Tag)  ? read_be_sint<1u>(q, end, v) :
           (tag == Spec::kInt16Tag) ? read_be_sint<2u>(q, end, v) :
           (tag == Spec::kInt32Tag) ? read_be_sint<4u>(q, end, v) :
           (tag == Spec::kInt64Tag) ? read_be_sint<8u>(q, end, v) : false;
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

template <typename UIntT>
FLEXSER_AINLINE void write_be_at(char*& __restrict p, uint8_t tag, UIntT v) noexcept {
    *p++ = static_cast<char>(tag);
    if constexpr (std::endian::native == std::endian::little) {
        if constexpr (sizeof(UIntT) == 2u) v = flexser::detail::bswap16(v);
        else if constexpr (sizeof(UIntT) == 4u) v = flexser::detail::bswap32(v);
        else v = flexser::detail::bswap64(v);
    }
    std::memcpy(p, &v, sizeof(UIntT));
    p += sizeof(UIntT);
}

template <typename Dialect, typename Sink>
[[nodiscard]] bool parse_counted_array(
    dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, Error& err) {
    if (!cur.enter_depth(err)) return false;
    const bool ok = sink.enter_array(count, off, [&](auto& arr, Error& ae) -> bool {
        size_t i = 0;
        using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
        if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>()) {
            if (cur.remaining_depth() >= 2u) [[likely]] {
                const uint8_t* p = cur.raw_ptr();
                if (arr.idx == 0u && arr.seq.size() < count && count <= 65536u &&
                    static_cast<size_t>(cur.end_ptr() - p) >= count) arr.seq.resize(count);
                (void)dialect::fast::decode_struct_seq<Dialect>(
                    p, cur.safe_end_ptr(), cur.end_ptr(), false, arr, count, i,
                    [](const uint8_t*) noexcept { return true; },
                    [](const uint8_t*&) noexcept { return dialect::fast::SeqSpecStep::Continue; });
                cur.set_raw_ptr(p);
            }
        }
        for (; i < count; ++i)
            if (!arr.next_element([&](auto& elem, Error& ee) { return Dialect::parse_value(cur, elem, ee); }, ae)) return false;
        return true;
    }, err);
    cur.leave_depth();
    return ok;
}

template <typename Dialect, typename Sink, typename KeyReaderFn>
[[nodiscard]] bool parse_counted_map(
    dialect::ByteCursor& cur, size_t count, size_t off, Sink& sink, KeyReaderFn&& read_key, Error& err) {
    if (!cur.enter_depth(err)) return false;
    const bool ok = sink.enter_object(count, off, [&](auto& obj, Error& oe) -> bool {
        using ScopeT = std::remove_cvref_t<decltype(obj)>;
        if constexpr (dialect::fast::can_decode_struct_scope<ScopeT>()) {
            const uint8_t* q = cur.raw_ptr();
            if (count == ScopeT::N && cur.remaining_depth() >= 2u &&
                dialect::fast::try_decode_struct_fields_reg<Dialect>(
                    q, cur.safe_end_ptr(), cur.end_ptr(), false, obj.forbid_views, obj.obj)) [[likely]] {
                obj.seen_mask = ScopeT::kAllMask;
                cur.set_raw_ptr(q);
                return true;
            }
        }
        for (size_t parsed = 0; parsed < count; ++parsed) {
            dialect::StringToken key{};
            if (!read_key(cur, key, oe) ||
                !obj.on_key(key, [&](auto& fs, Error& fe) { return Dialect::parse_value(cur, fs, fe); },
                            [&](Error& se) { return Dialect::skip_value(cur, se); }, oe)) return false;
        }
        return true;
    }, err);
    cur.leave_depth();
    return ok;
}

inline constexpr std::array<bool, 256> kColonStopLut = []() consteval {
    std::array<bool, 256> t{};
    t[static_cast<uint8_t>(':')] = true;
    return t;
}();

template <char EndChar>
inline constexpr std::array<bool, 256> kSingleCharStopLut = []() consteval {
    std::array<bool, 256> t{};
    t[static_cast<uint8_t>(EndChar)] = true;
    return t;
}();

template <typename Spec>
struct DelimitedTlvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool allows_reopened_paths = false;
    static constexpr bool kSortedStructKeys = Spec::kSortedKeys;
    static constexpr KeyFrameSpec kFirstKeySpec{"", "", '\0', nullptr, KeyLenMode::DecimalColon};
    static constexpr KeyFrameSpec kNextKeySpec = kFirstKeySpec;
    static constexpr size_t kSafeFieldMargin = 64u;

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const char*& __restrict q, const char* const, const char* const end) noexcept {
        if (q >= end || *q != Spec::kDictLead) [[unlikely]] return false;
        ++q;
        return true;
    }

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(
        const char*& __restrict q, const char* const end) noexcept {
        if (q >= end || *q != Spec::kEndDelim) [[unlikely]] return false;
        ++q;
        return true;
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_scalar_reg(
        const char*& __restrict q, const char* const safe_end, const char* const end,
        bool, bool forbid_views, F& fref) {
        if (q >= safe_end) [[unlikely]] return false;
        if constexpr (std::same_as<F, bool>) {
            if (q[0] != Spec::kIntLead || (q[1] != '0' && q[1] != '1') || q[2] != Spec::kEndDelim) [[unlikely]]
                return false;
            fref = (q[1] == '1');
            q += 3u;
            return true;
        } else if constexpr (std::is_integral_v<F>) {
            if (*q != Spec::kIntLead) [[unlikely]] return false;
            ++q;
            if (!num::detail::scan_swar_int<kSingleCharStopLut<Spec::kEndDelim>>(q, fref)) [[unlikely]] return false;
            ++q;
            return true;
        } else if constexpr (std::is_floating_point_v<F>) {
            size_t n = 0;
            if (!num::detail::scan_swar_int<kColonStopLut>(q, n)) [[unlikely]] return false;
            ++q;
            if (static_cast<size_t>(end - q) < n || !num::detail::read_strict_number(std::string_view(q, n), fref)) [[unlikely]]
                return false;
            q += n;
            return true;
        } else if constexpr (std::same_as<F, std::string_view> || std::same_as<F, std::string> ||
                             reflect::is_byte_span_v<F> || reflect::is_byte_vector_v<F>) {
            size_t n = 0;
            if (!num::detail::scan_swar_int<kColonStopLut>(q, n)) [[unlikely]] return false;
            ++q;
            return read_slice_reg(q, end, n, forbid_views, fref);
        } else {
            return false;
        }
    }

    [[nodiscard]] static bool skip_value(dialect::TextCursor& cur, Error& err) noexcept {
        dialect::ValidateSink sink{};
        return parse_value(cur, sink, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in delimited TLV");
        const size_t val_off = cur.offset();
        const char ch = cur.peek();
        if (ch == Spec::kIntLead) {
            cur.advance(1u);
            int64_t v = 0;
            if (!cur.scan_canonical_int_until<Spec::kEndDelim>(v, err)) return false;
            if constexpr (std::same_as<typename Sink::target_type, bool>) {
                if (v == 0 || v == 1) return sink.on_bool(v != 0, val_off, err);
            }
            return sink.on_i64(v, val_off, err);
        }
        if (ch == Spec::kListLead) {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const bool ok = sink.enter_array(0u, val_off, [&](auto& arr, Error& e) -> bool {
                if (cur.consume_if(Spec::kEndDelim)) return true;
                using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
                if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>()) {
                    if (cur.remaining_depth() >= 2u) [[likely]] {
                        const char* p = cur.ptr();
                        size_t dummy_i = 0u;
                        const bool done = dialect::fast::decode_struct_seq<DelimitedTlvDialect<Spec>>(
                            p, cur.safe_end_ptr(), cur.end_ptr(), false,
                            arr, std::numeric_limits<size_t>::max(), dummy_i,
                            [](const char* xp) noexcept { return *xp == Spec::kDictLead; },
                            [](const char*& xp) noexcept -> dialect::fast::SeqSpecStep {
                                if (*xp == Spec::kEndDelim) { ++xp; return dialect::fast::SeqSpecStep::Done; }
                                return dialect::fast::SeqSpecStep::Continue;
                            });
                        cur.set_ptr(p);
                        if (done) [[likely]] return true;
                    }
                }
                while (!cur.consume_if(Spec::kEndDelim)) {
                    if (cur.eof()) return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed list");
                    if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, e)) return false;
                }
                return true;
            }, err);
            cur.leave_depth();
            return ok;
        }
        if (ch == Spec::kDictLead) {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const bool ok = sink.enter_object(0u, val_off, [&](auto& obj, Error& e) -> bool {
                using ScopeT = std::remove_cvref_t<decltype(obj)>;
                if constexpr (dialect::fast::can_decode_struct_scope<ScopeT>()) {
                    const char* q = cur.ptr();
                    const char* const safe_end = cur.safe_end_ptr();
                    const char* const f_safe = (q < safe_end && static_cast<size_t>(safe_end - q) >= kSafeFieldMargin)
                        ? (safe_end - kSafeFieldMargin)
                        : q;
                    if (q < f_safe && cur.remaining_depth() >= 2u &&
                        dialect::fast::try_decode_struct_fields_reg<DelimitedTlvDialect<Spec>>(
                            q, f_safe, cur.end_ptr(), false, obj.forbid_views, obj.obj) &&
                        try_close_struct_reg<ScopeT::N>(q, cur.end_ptr())) [[likely]] {
                        obj.seen_mask = ScopeT::kAllMask;
                        cur.set_ptr(q);
                        return true;
                    }
                }
                std::string_view prev_key{};
                bool has_prev = false;
                while (!cur.consume_if(Spec::kEndDelim)) {
                    if (cur.eof()) return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed dict");
                    dialect::StringToken key{};
                    if (!cur.scan_netstring(key, e)) return false;
                    if (Spec::kSortedKeys && has_prev && !(prev_key < key.bytes)) {
                        e = Error{ErrorCode::InvalidSyntax, key.offset, "dictionary keys must be strictly sorted"};
                        return false;
                    }
                    prev_key = key.bytes;
                    has_prev = true;
                    if (!obj.on_key(key, [&](auto& fs, Error& fe) { return parse_value(cur, fs, fe); },
                                    [&](Error& se) { return skip_value(cur, se); }, e)) return false;
                }
                return true;
            }, err);
            cur.leave_depth();
            return ok;
        }
        dialect::StringToken tok{};
        if (!cur.scan_netstring(tok, err)) return false;
        if constexpr (std::is_floating_point_v<typename Sink::target_type>) {
            return sink.on_number(dialect::NumberToken{tok.bytes, tok.offset, NodeKind::Float}, err);
        }
        return sink.on_string(tok, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::TextCursor cur(input);
        return parse_value(cur, sink, err) &&
               (cur.eof() || cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after root"));
    }
};

template <typename Spec>
struct DelimitedTlvEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = Spec::kSortedKeys;
    static constexpr bool kOmitNullOptionalFields = Spec::kOmitNullOptionalFields;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, KeyLenMode::DecimalColon};

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& f) noexcept {
        if constexpr (std::same_as<F, bool>) return 4u;
        else if constexpr (std::is_integral_v<F>) return 24u;
        else if constexpr (std::is_floating_point_v<F>) return 44u;
        else if constexpr (std::is_convertible_v<F, std::string_view>) return 24u + std::string_view(f).size();
        else return 24u + f.size();
    }

    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept { *p++ = Spec::kDictLead; }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept { *p++ = Spec::kEndDelim; }
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*&) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(
        flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) noexcept {
        if constexpr (std::same_as<F, bool>) {
            p[0] = Spec::kIntLead; p[1] = v ? '1' : '0'; p[2] = Spec::kEndDelim; p += 3;
        } else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>) {
            *p++ = Spec::kIntLead; p = num::write_i64_radix100(p, static_cast<int64_t>(v)); *p++ = Spec::kEndDelim;
        } else if constexpr (std::is_integral_v<F> && std::is_unsigned_v<F>) {
            *p++ = Spec::kIntLead; p = num::write_u64_radix100(p, static_cast<uint64_t>(v)); *p++ = Spec::kEndDelim;
        } else if constexpr (std::is_floating_point_v<F>) {
            char buf[40];
            char* e = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
            const auto n = static_cast<size_t>(e - buf);
            p = num::write_u64_radix100(p, n); *p++ = ':'; std::memcpy(p, buf, n); p += n;
        } else {
            const char* data = nullptr; size_t n = 0;
            if constexpr (std::is_convertible_v<F, std::string_view>) { const std::string_view sv(v); data = sv.data(); n = sv.size(); }
            else { data = reinterpret_cast<const char*>(v.data()); n = v.size(); }
            p = num::write_u64_radix100(p, n); *p++ = ':';
            if (n > 0u) { std::memcpy(p, data, n); p += n; }
        }
    }

    template <typename V>
    static FLEXSER_AINLINE void emit_fast_one(flexser::detail::ByteSink& s, const V& v) {
        s.ensure(fast_field_max_bytes(v));
        char* p = s.raw_cursor();
        write_fast_scalar_unchecked(s, p, v, 0u);
        s.set_raw_cursor(p);
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_2chars('0', ':'); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { emit_fast_one(s, v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { emit_fast_one(s, v); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { emit_fast_one(s, v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { emit_fast_one(s, v); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { emit_fast_one(s, sv); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) { emit_fast_one(s, b); }
    static void begin_array(flexser::detail::ByteSink& s, size_t) { s.put_char(Spec::kListLead); }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink& s) { s.put_char(Spec::kEndDelim); }
    static void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_char(Spec::kDictLead); }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t) { emit_fast_one(s, k); }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char(Spec::kEndDelim); }
};

template <typename Spec>
struct BinaryTagDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool allows_reopened_paths = false;
    static constexpr KeyFrameSpec kKeySpec{"", "", '\0', nullptr, Spec::kKeyLenMode};
    static constexpr KeyFrameSpec kFirstKeySpec = kKeySpec;
    static constexpr KeyFrameSpec kNextKeySpec = kKeySpec;

    template <size_t N>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const uint8_t*& __restrict q, const uint8_t* safe_end, const uint8_t* end) noexcept {
        if constexpr (N <= Spec::kFixMapMax) {
            if (q >= safe_end || *q != static_cast<uint8_t>(Spec::kFixMapBase | N)) [[unlikely]] return false;
            ++q; return true;
        } else {
            uint64_t cnt = 0;
            return q < end && *q == Spec::kMap16Tag && read_be_uint<2u>(++q, end, cnt) && cnt == N;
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
            if (tag != Spec::kFalseTag && tag != Spec::kTrueTag) [[unlikely]] return false;
            fref = (tag == Spec::kTrueTag);
            return true;
        } else if constexpr (std::is_integral_v<F> && std::is_unsigned_v<F>) {
            uint64_t v = tag;
            if (tag > Spec::kPosFixIntMax && !read_tagged_uint<Spec>(tag, q, end, v)) [[unlikely]] return false;
            if (v > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(v);
            return true;
        } else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>) {
            int64_t sv = 0;
            if (tag <= Spec::kPosFixIntMax) sv = tag;
            else if (tag >= Spec::kNegFixIntMin) sv = static_cast<int8_t>(tag);
            else if (tag >= Spec::kUint8Tag && tag <= Spec::kUint64Tag) {
                uint64_t uv = 0;
                if (!read_tagged_uint<Spec>(tag, q, end, uv) ||
                    uv > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) [[unlikely]] return false;
                sv = static_cast<int64_t>(uv);
            } else if (!read_tagged_sint<Spec>(tag, q, end, sv)) [[unlikely]] return false;
            if (!std::in_range<F>(sv)) [[unlikely]] return false;
            fref = static_cast<F>(sv);
            return true;
        } else if constexpr (std::is_floating_point_v<F>) {
            uint64_t bits = 0;
            if (tag == Spec::kFloat64Tag && read_be_uint<8u>(q, end, bits)) [[likely]] {
                const double dv = std::bit_cast<double>(bits);
                if constexpr (std::same_as<F, float>) { if (std::isfinite(dv) && !std::isfinite(static_cast<float>(dv))) return false; }
                fref = static_cast<F>(dv);
                return true;
            }
            if (tag == Spec::kFloat32Tag && read_be_uint<4u>(q, end, bits)) {
                fref = static_cast<F>(std::bit_cast<float>(static_cast<uint32_t>(bits)));
                return true;
            }
            if (tag <= Spec::kPosFixIntMax) { fref = static_cast<F>(tag); return true; }
            return false;
        } else if constexpr (std::same_as<F, std::string_view> || std::same_as<F, std::string>) {
            uint64_t n = 0;
            if ((tag & Spec::kFixStrMask) == Spec::kFixStrBase) [[likely]] n = tag & ~Spec::kFixStrMask;
            else if (!((tag == Spec::kStr8Tag  && read_be_uint<1u>(q, end, n)) ||
                       (tag == Spec::kStr16Tag && read_be_uint<2u>(q, end, n)) ||
                       (tag == Spec::kStr32Tag && read_be_uint<4u>(q, end, n)))) return false;
            return read_slice_reg(q, end, static_cast<size_t>(n), forbid_views, fref);
        } else if constexpr (reflect::is_byte_span_v<F> || reflect::is_byte_vector_v<F>) {
            uint64_t n = 0;
            if (!((tag == Spec::kBin8Tag  && read_be_uint<1u>(q, end, n)) ||
                  (tag == Spec::kBin16Tag && read_be_uint<2u>(q, end, n)) ||
                  (tag == Spec::kBin32Tag && read_be_uint<4u>(q, end, n)))) return false;
            return read_slice_reg(q, end, static_cast<size_t>(n), forbid_views, fref);
        } else return false;
    }

    [[nodiscard]] static bool read_len_n(dialect::ByteCursor& cur, uint8_t tag, uint8_t t8, uint8_t t16, uint8_t t32, size_t& out_n, Error& err) noexcept {
        if (tag == t8)  { uint8_t n = 0;  if (!cur.read_u8(n, err)) return false;   out_n = n; return true; }
        if (tag == t16) { uint16_t n = 0; if (!cur.read_be16(n, err)) return false; out_n = n; return true; }
        if (tag == t32) { uint32_t n = 0; if (!cur.read_be32(n, err)) return false; out_n = n; return true; }
        return false;
    }

    [[nodiscard]] static bool read_map_key(dialect::ByteCursor& cur, dialect::StringToken& key, Error& oe) noexcept {
        uint8_t ktag = 0;
        if (!cur.read_u8(ktag, oe)) return false;
        if ((ktag & Spec::kFixStrMask) == Spec::kFixStrBase) return cur.slice_str(ktag & ~Spec::kFixStrMask, key, oe);
        size_t n = 0;
        if (read_len_n(cur, ktag, Spec::kStr8Tag, Spec::kStr16Tag, Spec::kStr32Tag, n, oe)) return cur.slice_str(n, key, oe);
        oe = Error{ErrorCode::TypeMismatch, cur.offset() - 1u, "expected string map key"};
        return false;
    }

    [[nodiscard]] static bool skip_value(dialect::ByteCursor& cur, Error& err) noexcept {
        dialect::ValidateSink vs{};
        return parse_value(cur, vs, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::ByteCursor& cur, Sink& sink, Error& err) {
        const size_t val_off = cur.offset();
        uint8_t tag = 0;
        if (!cur.read_u8(tag, err)) return false;
        if (tag <= Spec::kPosFixIntMax) return sink.on_u64(tag, val_off, err);
        if (tag >= Spec::kNegFixIntMin) return sink.on_i64(static_cast<int8_t>(tag), val_off, err);
        if ((tag & Spec::kFixStrMask) == Spec::kFixStrBase) {
            dialect::StringToken s{};
            return cur.slice_str(tag & ~Spec::kFixStrMask, s, err) && sink.on_string(s, err);
        }
        if ((tag & Spec::kFixArrMask) == Spec::kFixArrBase)
            return parse_counted_array<BinaryTagDialect>(cur, tag & ~Spec::kFixArrMask, val_off, sink, err);
        if ((tag & Spec::kFixMapMask) == Spec::kFixMapBase)
            return parse_counted_map<BinaryTagDialect>(cur, tag & ~Spec::kFixMapMask, val_off, sink, read_map_key, err);
        if (tag == Spec::kNilTag)   return sink.on_null(val_off, err);
        if (tag == Spec::kFalseTag || tag == Spec::kTrueTag) return sink.on_bool(tag == Spec::kTrueTag, val_off, err);
        if (tag == Spec::kFloat32Tag) { float fv = 0;  return cur.read_f32_be(fv, err) && sink.on_f64(fv, val_off, err); }
        if (tag == Spec::kFloat64Tag) { double dv = 0; return cur.read_f64_be(dv, err) && sink.on_f64(dv, val_off, err); }
        if (tag >= Spec::kUint8Tag && tag <= Spec::kUint64Tag) {
            uint64_t v = 0; const uint8_t* p = cur.raw_ptr();
            if (!read_tagged_uint<Spec>(tag, p, cur.end_ptr(), v)) return cur.fail(err, ErrorCode::UnexpectedEof, "truncated uint");
            cur.set_raw_ptr(p);
            return sink.on_u64(v, val_off, err);
        }
        if (tag >= Spec::kInt8Tag && tag <= Spec::kInt64Tag) {
            int64_t v = 0; const uint8_t* p = cur.raw_ptr();
            if (!read_tagged_sint<Spec>(tag, p, cur.end_ptr(), v)) return cur.fail(err, ErrorCode::UnexpectedEof, "truncated int");
            cur.set_raw_ptr(p);
            return sink.on_i64(v, val_off, err);
        }
        size_t n = 0;
        if (tag == Spec::kStr8Tag || tag == Spec::kStr16Tag || tag == Spec::kStr32Tag) {
            dialect::StringToken s{};
            return read_len_n(cur, tag, Spec::kStr8Tag, Spec::kStr16Tag, Spec::kStr32Tag, n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err);
        }
        if (tag == Spec::kBin8Tag || tag == Spec::kBin16Tag || tag == Spec::kBin32Tag) {
            dialect::BytesToken b{};
            return read_len_n(cur, tag, Spec::kBin8Tag, Spec::kBin16Tag, Spec::kBin32Tag, n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err);
        }
        if (tag == Spec::kArr16Tag || tag == Spec::kArr32Tag)
            return read_len_n(cur, tag, 0xFFu, Spec::kArr16Tag, Spec::kArr32Tag, n, err) && parse_counted_array<BinaryTagDialect>(cur, n, val_off, sink, err);
        if (tag == Spec::kMap16Tag || tag == Spec::kMap32Tag)
            return read_len_n(cur, tag, 0xFFu, Spec::kMap16Tag, Spec::kMap32Tag, n, err) && parse_counted_map<BinaryTagDialect>(cur, n, val_off, sink, read_map_key, err);
        return Spec::parse_extension(tag, val_off, cur, sink, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::ByteCursor cur(input);
        return parse_value(cur, sink, err) &&
               (cur.eof() || cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after binary root"));
    }
};

template <typename Spec>
struct BinaryTagEmitter {
    static constexpr bool kNeedsExactContainerCount = true;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = false;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, Spec::kKeyLenMode};

    static FLEXSER_AINLINE void write_u64_at(char*& __restrict p, uint64_t v) noexcept {
        if (v <= Spec::kPosFixIntMax) *p++ = char(v);
        else if (v <= 0xffu) { *p++ = char(Spec::kUint8Tag); *p++ = char(v); }
        else if (v <= 0xffffu) write_be_at(p, Spec::kUint16Tag, uint16_t(v));
        else if (v <= 0xffffffffULL) write_be_at(p, Spec::kUint32Tag, uint32_t(v));
        else write_be_at(p, Spec::kUint64Tag, v);
    }
    static FLEXSER_AINLINE void write_i64_at(char*& __restrict p, int64_t v) noexcept {
        if (v >= 0) { write_u64_at(p, uint64_t(v)); return; }
        if (v >= static_cast<int8_t>(Spec::kNegFixIntMin)) *p++ = char(int8_t(v));
        else if (v >= -128) { *p++ = char(Spec::kInt8Tag); *p++ = char(int8_t(v)); }
        else if (v >= -32768) write_be_at(p, Spec::kInt16Tag, uint16_t(int16_t(v)));
        else if (v >= INT32_MIN) write_be_at(p, Spec::kInt32Tag, uint32_t(int32_t(v)));
        else write_be_at(p, Spec::kInt64Tag, uint64_t(v));
    }
    static FLEXSER_AINLINE void write_str_hdr_at(char*& __restrict p, size_t n, uint8_t t8, uint8_t t16, uint8_t t32, bool fix) noexcept {
        constexpr size_t kFixMax = static_cast<uint8_t>(~Spec::kFixStrMask);
        if (fix && n <= kFixMax) [[likely]] *p++ = char(Spec::kFixStrBase | uint8_t(n));
        else if (n <= 0xffu) { *p++ = char(t8); *p++ = char(n); }
        else if (n <= 0xffffu) write_be_at(p, t16, uint16_t(n));
        else write_be_at(p, t32, uint32_t(n));
    }

    template <typename V>
    static FLEXSER_AINLINE void emit_fast_one(flexser::detail::ByteSink& s, const V& v) {
        s.ensure(fast_field_max_bytes(v));
        char* p = s.raw_cursor();
        write_fast_scalar_unchecked(s, p, v, 0u);
        s.set_raw_cursor(p);
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_u8(Spec::kNilTag); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_u8(v ? Spec::kTrueTag : Spec::kFalseTag); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { emit_fast_one(s, v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { emit_fast_one(s, v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_tag_be(Spec::kFloat64Tag, std::bit_cast<uint64_t>(v)); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { emit_fast_one(s, sv); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) { emit_fast_one(s, b); }
    static void begin_array(flexser::detail::ByteSink& s, size_t n) {
        if (n <= Spec::kFixArrMax) s.put_u8(uint8_t(Spec::kFixArrBase | n));
        else if (n <= 0xffffu) s.put_tag_be(Spec::kArr16Tag, uint16_t(n));
        else s.put_tag_be(Spec::kArr32Tag, uint32_t(n));
    }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink&) {}
    static void begin_object(flexser::detail::ByteSink& s, size_t n) {
        if (n <= Spec::kFixMapMax) s.put_u8(uint8_t(Spec::kFixMapBase | n));
        else if (n <= 0xffffu) s.put_tag_be(Spec::kMap16Tag, uint16_t(n));
        else s.put_tag_be(Spec::kMap32Tag, uint32_t(n));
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
        if (n <= Spec::kFixMapMax) [[likely]] *p++ = char(Spec::kFixMapBase | uint8_t(n));
        else write_be_at(p, Spec::kMap16Tag, uint16_t(n));
    }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*&) noexcept {}
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*&) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) *p++ = char(v ? Spec::kTrueTag : Spec::kFalseTag);
        else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) write_i64_at(p, v);
        else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) write_u64_at(p, v);
        else if constexpr (std::is_floating_point_v<Clean>) write_be_at(p, Spec::kFloat64Tag, std::bit_cast<uint64_t>(double(v)));
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            write_str_hdr_at(p, v.size(), Spec::kBin8Tag, Spec::kBin16Tag, Spec::kBin32Tag, false);
            if (!v.empty()) { std::memcpy(p, v.data(), v.size()); p += v.size(); }
        } else {
            const std::string_view sv(v);
            write_str_hdr_at(p, sv.size(), Spec::kStr8Tag, Spec::kStr16Tag, Spec::kStr32Tag, true);
            if (!sv.empty()) { std::memcpy(p, sv.data(), sv.size()); p += sv.size(); }
        }
    }
};

} // namespace flexser::core::tlv

#define FLEXSER_DEFINE_BINARY_EMITTER_API(EmitterT)                                                   \
    [[nodiscard]] inline Result<void> validate(std::span<const std::byte> in) {                       \
        return validate(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()));       \
    }                                                                                                 \
    template <typename T>                                                                             \
    [[nodiscard]] Result<void> read_direct_into(std::span<const std::byte> in, T& out, bool fv = false) { \
        return read_direct_into<T>(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()), out, fv); \
    }                                                                                                 \
    template <typename T>                                                                             \
    [[nodiscard]] Result<T> read_direct(std::span<const std::byte> in, bool fv = false) {             \
        return read_direct<T>(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()), fv); \
    }                                                                                                 \
    template <typename T>                                                                             \
    inline void to_bytes_into(const T& val, std::string& out) {                                       \
        flexser::detail::ByteSink sink(out, 512u);                                                    \
        dialect::emit_reflected<EmitterT>(sink, val);                                                 \
        sink.finish_into_target();                                                                    \
    }                                                                                                 \
    template <typename T>                                                                             \
    [[nodiscard]] inline std::string to_bytes(const T& val) {                                         \
        flexser::detail::ByteSink sink(512u);                                                         \
        dialect::emit_reflected<EmitterT>(sink, val);                                                 \
        return sink.to_string();                                                                      \
    }                                                                                                 \
    [[nodiscard]] inline std::string write_bytes(const Document& doc) {                               \
        flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);                                 \
        dialect::emit_dom_node<EmitterT>(sink, doc.root());                                           \
        return sink.to_string();                                                                      \
    }
