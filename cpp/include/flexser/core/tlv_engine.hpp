// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/tlv_engine.hpp — Deep Tag-Length-Value & Delimited Stream Combinators
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. SWAR length-prefixed slice and delimited integer register decoders
//          plus big-endian integer/float primitives.
//       2. DelimitedTlvDialect<Spec> / DelimitedTlvEmitter<Spec> and
//          BinaryTagDialect<Spec> / BinaryTagEmitter<Spec> encapsulate all
//          optimistic struct-sequence & ordered-field register speculation
//          (dialect::fast, try_parse_ordered_fields, unchecked batch write)
//          so downstream TLV bindings declare only wire tags and delimiters.
//   - Caller obligations: Instantiate with a pure wire Spec struct (kFormat,
//     tag/delimiter constants, and optional extension hook).
//   - Failure semantics: Register speculation returns false without partial
//     cursor advancement on rare tags/tails; cursor paths report exact Error
//     byte offsets on truncated payloads, unsorted keys, or view violations.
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
        for (; i < count; ++i) {
            if (!arr.next_element([&](auto& elem, Error& ee) { return Dialect::parse_value(cur, elem, ee); }, ae))
                return false;
        }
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
        size_t parsed = 0;
        using ScopeT = std::remove_cvref_t<decltype(obj)>;
        if constexpr (ScopeT::kIsStructScope) {
            const auto st = obj.template try_parse_ordered_fields<Dialect::kKeySpec>(
                [&]<size_t K, size_t, auto ent, auto>(Error&) -> dialect::OrderedFieldStep {
                    if (K >= count) return dialect::OrderedFieldStep::EarlyEnd;
                    if constexpr (ent.len > 0u) {
                        if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                            ++parsed;
                            return dialect::OrderedFieldStep::Matched;
                        }
                    }
                    return dialect::OrderedFieldStep::FallbackMidPair;
                },
                [&](auto& fsink, Error& fe) { return Dialect::parse_value(cur, fsink, fe); }, oe);
            if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
            if (st == dialect::OrderedFieldStep::Error) return false;
            if (st == dialect::OrderedFieldStep::Matched && parsed == count) [[likely]] return true;
        }
        for (; parsed < count; ++parsed) {
            dialect::StringToken key{};
            if (!read_key(cur, key, oe)) return false;
            if (!obj.on_key(key, [&](auto& fs, Error& fe) { return Dialect::parse_value(cur, fs, fe); },
                            [&](Error& se) { return Dialect::skip_value(cur, se); }, oe)) return false;
        }
        return true;
    }, err);
    cur.leave_depth();
    return ok;
}

template <typename Spec>
struct DelimitedTlvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool allows_reopened_paths = false;
    static constexpr bool kSortedStructKeys = Spec::kSortedKeys;
    static constexpr KeyFrameSpec kKeySpec{"", "", '\0', nullptr, KeyLenMode::DecimalColon};
    static constexpr KeyFrameSpec kFirstKeySpec = kKeySpec;
    static constexpr KeyFrameSpec kNextKeySpec = kKeySpec;

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const char*& __restrict q, const char* safe_end, const char*) noexcept {
        if (q >= safe_end || *q != Spec::kDictLead) [[unlikely]] return false;
        ++q; return true;
    }
    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(
        const char*& __restrict q, const char* end) noexcept {
        if (q >= end || *q != Spec::kEndDelim) [[unlikely]] return false;
        ++q; return true;
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_scalar_reg(
        const char*& __restrict q, const char* safe_end, const char* end, bool, bool forbid_views, F& fref) {
        if (q >= safe_end) [[unlikely]] return false;
        if constexpr (std::same_as<F, bool>) {
            if (q[0] != Spec::kIntLead || (q[1] != '0' && q[1] != '1') || q[2] != Spec::kEndDelim) [[unlikely]]
                return false;
            fref = (q[1] == '1'); q += 3; return true;
        } else if constexpr (std::is_integral_v<F>) {
            if (*q != Spec::kIntLead) [[unlikely]] return false;
            return read_swar_delimited_int_reg<Spec::kEndDelim>(++q, safe_end, fref);
        } else if constexpr (std::same_as<F, std::string_view> || std::same_as<F, std::string> ||
                             reflect::is_byte_span_v<F> || reflect::is_byte_vector_v<F>) {
            return read_swar_len_colon_slice_reg(q, safe_end, end, forbid_views, fref);
        } else {
            return false;
        }
    }

    [[nodiscard]] static bool skip_value(dialect::TextCursor& cur, Error& err) noexcept {
        dialect::ValidateSink sink{}; return parse_value(cur, sink, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in delimited TLV");
        const size_t val_off = cur.offset();
        const char ch = cur.peek();
        if (ch == Spec::kIntLead) {
            cur.advance(1u); int64_t v = 0;
            return cur.scan_canonical_int_until<Spec::kEndDelim>(v, err) && sink.on_i64(v, val_off, err);
        }
        if (ch == Spec::kListLead) {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const bool ok = sink.enter_array(0u, val_off, [&](auto& arr, Error& e) -> bool {
                using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
                if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>()) {
                    if (cur.remaining_depth() >= 2u) [[likely]] {
                        const char* p = cur.ptr(); size_t di = 0u;
                        const bool done = dialect::fast::decode_struct_seq<DelimitedTlvDialect>(
                            p, cur.safe_end_ptr(), cur.end_ptr(), false, arr, std::numeric_limits<size_t>::max(), di,
                            [](const char* xp) noexcept { return *xp == Spec::kDictLead; },
                            [](const char*& xp) noexcept {
                                if (*xp == Spec::kEndDelim) { ++xp; return dialect::fast::SeqSpecStep::Done; }
                                return dialect::fast::SeqSpecStep::Continue;
                            });
                        cur.set_ptr(p);
                        if (done) [[likely]] return true;
                    }
                }
                while (!cur.consume_if(Spec::kEndDelim)) {
                    if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed list");
                    if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, e))
                        return false;
                }
                return true;
            }, err);
            cur.leave_depth(); return ok;
        }

        if (ch == Spec::kDictLead) {
            if (!cur.enter_depth(err)) return false;
            cur.advance(1u);
            const bool ok = sink.enter_object(0u, val_off, [&](auto& obj, Error& e) -> bool {
                std::string_view prev_key{}; bool has_prev = false;
                using ScopeT = std::remove_cvref_t<decltype(obj)>;
                if constexpr (ScopeT::kIsStructScope) {
                    const auto st = obj.template try_parse_ordered_fields<kKeySpec, kKeySpec, Spec::kSortedKeys>(
                        [&]<size_t, size_t I, auto ent, auto>(Error& ke) -> dialect::OrderedFieldStep {
                            if (cur.consume_if(Spec::kEndDelim)) return dialect::OrderedFieldStep::EarlyEnd;
                            if (cur.eof()) { ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed dict"}; return dialect::OrderedFieldStep::Error; }
                            if constexpr (ent.len > 0u) {
                                if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                    prev_key = ScopeT::KeyMap::kNames[I]; has_prev = true; return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            return dialect::OrderedFieldStep::FallbackMidPair;
                        },
                        [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); }, e);
                    if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                    if (st == dialect::OrderedFieldStep::Error) return false;
                    if (st == dialect::OrderedFieldStep::Matched && cur.consume_if(Spec::kEndDelim)) [[likely]] return true;
                }
                while (!cur.consume_if(Spec::kEndDelim)) {
                    if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed dict");
                    dialect::StringToken key{};
                    if (!cur.scan_netstring(key, e)) return false;
                    if (Spec::kSortedKeys && has_prev && !(prev_key < key.bytes)) [[unlikely]] {
                        e = Error{ErrorCode::InvalidSyntax, key.offset, "dictionary keys must be strictly sorted"};
                        return false;
                    }
                    prev_key = key.bytes; has_prev = true;
                    if (!obj.on_key(key, [&](auto& fs, Error& fe) { return parse_value(cur, fs, fe); },
                                    [&](Error& se) { return skip_value(cur, se); }, e)) return false;
                }
                return true;
            }, err);
            cur.leave_depth(); return ok;
        }
        dialect::StringToken tok{};
        return cur.scan_netstring(tok, err) && sink.on_string(tok, err);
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

    static void emit_null(flexser::detail::ByteSink& s) { s.put_2chars('0', ':'); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) {
        const char buf[3] = {Spec::kIntLead, v ? '1' : '0', Spec::kEndDelim};
        s.put_raw(buf, 3u);
    }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_char(Spec::kIntLead); s.put_i64(v); s.put_char(Spec::kEndDelim); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_char(Spec::kIntLead); s.put_u64(v); s.put_char(Spec::kEndDelim); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) {
        char buf[40];
        char* end = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
        emit_string(s, std::string_view(buf, static_cast<size_t>(end - buf)));
    }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { s.put_u64(sv.size()); s.put_char(':'); s.put_sv(sv); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) { s.put_u64(b.size()); s.put_char(':'); s.put_bytes(b); }
    static void begin_array(flexser::detail::ByteSink& s, size_t) { s.put_char(Spec::kListLead); }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink& s) { s.put_char(Spec::kEndDelim); }
    static void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_char(Spec::kDictLead); }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t) { emit_string(s, k); }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char(Spec::kEndDelim); }

    template <typename F>
    static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::is_arithmetic_v<Clean>) return 48u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return v.size() + 24u;
        else return std::string_view(v).size() + 24u;
    }
    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept { *p++ = Spec::kDictLead; }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept { *p++ = Spec::kEndDelim; }
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*& __restrict) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) {
            p[0] = Spec::kIntLead; p[1] = v ? '1' : '0'; p[2] = Spec::kEndDelim; p += 3;
        } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
            *p++ = Spec::kIntLead; p = num::write_i64_radix100(p, v); *p++ = Spec::kEndDelim;
        } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
            *p++ = Spec::kIntLead; p = num::write_u64_radix100(p, v); *p++ = Spec::kEndDelim;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            char buf[40];
            char* fend = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
            write_len_colon_bytes_unchecked(p, buf, static_cast<size_t>(fend - buf));
        } else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            write_len_colon_bytes_unchecked(p, v.data(), v.size());
        } else {
            const std::string_view sv(v);
            write_len_colon_bytes_unchecked(p, sv.data(), sv.size());
        }
    }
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
            fref = (tag == Spec::kTrueTag); return true;
        } else if constexpr (std::is_integral_v<F> && std::is_unsigned_v<F>) {
            uint64_t v = tag;
            if (tag > Spec::kPosFixIntMax) {
                const bool ok = (tag == Spec::kUint8Tag)  ? read_be_uint<1u>(q, end, v) :
                                (tag == Spec::kUint16Tag) ? read_be_uint<2u>(q, end, v) :
                                (tag == Spec::kUint32Tag) ? read_be_uint<4u>(q, end, v) :
                                (tag == Spec::kUint64Tag) ? read_be_uint<8u>(q, end, v) : false;
                if (!ok) [[unlikely]] return false;
            }
            if (v > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(v); return true;
        } else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>) {
            int64_t sv = 0;
            if (tag <= Spec::kPosFixIntMax) sv = tag;
            else if (tag >= Spec::kNegFixIntMin) sv = static_cast<int8_t>(tag);
            else if (tag >= Spec::kUint8Tag && tag <= Spec::kUint64Tag) {
                uint64_t uv = 0;
                const bool ok = (tag == Spec::kUint8Tag)  ? read_be_uint<1u>(q, end, uv) :
                                (tag == Spec::kUint16Tag) ? read_be_uint<2u>(q, end, uv) :
                                (tag == Spec::kUint32Tag) ? read_be_uint<4u>(q, end, uv) :
                                                            read_be_uint<8u>(q, end, uv);
                if (!ok || uv > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) [[unlikely]] return false;
                sv = static_cast<int64_t>(uv);
            } else {
                const bool ok = (tag == Spec::kInt8Tag)  ? read_be_sint<1u>(q, end, sv) :
                                (tag == Spec::kInt16Tag) ? read_be_sint<2u>(q, end, sv) :
                                (tag == Spec::kInt32Tag) ? read_be_sint<4u>(q, end, sv) :
                                (tag == Spec::kInt64Tag) ? read_be_sint<8u>(q, end, sv) : false;
                if (!ok) [[unlikely]] return false;
            }
            if (sv < static_cast<int64_t>(std::numeric_limits<F>::min()) ||
                sv > static_cast<int64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(sv); return true;
        }
        else if constexpr (std::is_floating_point_v<F>) {
            uint64_t bits = 0;
            if (tag == Spec::kFloat64Tag && read_be_uint<8u>(q, end, bits)) [[likely]] {
                const double dv = std::bit_cast<double>(bits);
                if constexpr (std::same_as<F, float>) { if (std::isfinite(dv) && !std::isfinite(static_cast<float>(dv))) return false; }
                fref = static_cast<F>(dv); return true;
            }
            if (tag == Spec::kFloat32Tag && read_be_uint<4u>(q, end, bits)) {
                fref = static_cast<F>(std::bit_cast<float>(static_cast<uint32_t>(bits))); return true;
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
        } else {
            return false;
        }
    }

    [[nodiscard]] static bool read_map_key(dialect::ByteCursor& cur, dialect::StringToken& key, Error& oe) noexcept {
        uint8_t ktag = 0;
        if (!cur.read_u8(ktag, oe)) return false;
        if ((ktag & Spec::kFixStrMask) == Spec::kFixStrBase) return cur.slice_str(ktag & ~Spec::kFixStrMask, key, oe);
        if (ktag == Spec::kStr8Tag)  { uint8_t n = 0;  return cur.read_u8(n, oe)   && cur.slice_str(n, key, oe); }
        if (ktag == Spec::kStr16Tag) { uint16_t n = 0; return cur.read_be16(n, oe) && cur.slice_str(n, key, oe); }
        if (ktag == Spec::kStr32Tag) { uint32_t n = 0; return cur.read_be32(n, oe) && cur.slice_str(n, key, oe); }
        oe = Error{ErrorCode::TypeMismatch, cur.offset() - 1u, "expected string map key"};
        return false;
    }

    [[nodiscard]] static bool skip_value(dialect::ByteCursor& cur, Error& err) noexcept {
        dialect::ValidateSink vs{}; return parse_value(cur, vs, err);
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
        switch (tag) {
            case Spec::kNilTag:     return sink.on_null(val_off, err);
            case Spec::kFalseTag:   return sink.on_bool(false, val_off, err);
            case Spec::kTrueTag:    return sink.on_bool(true, val_off, err);
            case Spec::kUint8Tag:   { uint8_t v = 0;  return cur.read_u8(v, err)   && sink.on_u64(v, val_off, err); }
            case Spec::kUint16Tag:  { uint16_t v = 0; return cur.read_be16(v, err) && sink.on_u64(v, val_off, err); }
            case Spec::kUint32Tag:  { uint32_t v = 0; return cur.read_be32(v, err) && sink.on_u64(v, val_off, err); }
            case Spec::kUint64Tag:  { uint64_t v = 0; return cur.read_be64(v, err) && sink.on_u64(v, val_off, err); }
            case Spec::kInt8Tag:    { uint8_t v = 0;  return cur.read_u8(v, err)   && sink.on_i64(static_cast<int8_t>(v), val_off, err); }
            case Spec::kInt16Tag:   { uint16_t v = 0; return cur.read_be16(v, err) && sink.on_i64(static_cast<int16_t>(v), val_off, err); }
            case Spec::kInt32Tag:   { uint32_t v = 0; return cur.read_be32(v, err) && sink.on_i64(static_cast<int32_t>(v), val_off, err); }
            case Spec::kInt64Tag:   { uint64_t v = 0; return cur.read_be64(v, err) && sink.on_i64(static_cast<int64_t>(v), val_off, err); }
            case Spec::kFloat32Tag: { float fv = 0;   return cur.read_f32_be(fv, err) && sink.on_f64(fv, val_off, err); }
            case Spec::kFloat64Tag: { double dv = 0;  return cur.read_f64_be(dv, err) && sink.on_f64(dv, val_off, err); }
            case Spec::kStr8Tag:    { uint8_t n = 0;  dialect::StringToken s{}; return cur.read_u8(n, err)   && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case Spec::kStr16Tag:   { uint16_t n = 0; dialect::StringToken s{}; return cur.read_be16(n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case Spec::kStr32Tag:   { uint32_t n = 0; dialect::StringToken s{}; return cur.read_be32(n, err) && cur.slice_str(n, s, err) && sink.on_string(s, err); }
            case Spec::kBin8Tag:    { uint8_t n = 0;  dialect::BytesToken b{}; return cur.read_u8(n, err)   && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case Spec::kBin16Tag:   { uint16_t n = 0; dialect::BytesToken b{}; return cur.read_be16(n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case Spec::kBin32Tag:   { uint32_t n = 0; dialect::BytesToken b{}; return cur.read_be32(n, err) && cur.slice_bytes(n, b, err) && sink.on_bytes(b, err); }
            case Spec::kArr16Tag:   { uint16_t n = 0; return cur.read_be16(n, err) && parse_counted_array<BinaryTagDialect>(cur, n, val_off, sink, err); }
            case Spec::kArr32Tag:   { uint32_t n = 0; return cur.read_be32(n, err) && parse_counted_array<BinaryTagDialect>(cur, n, val_off, sink, err); }
            case Spec::kMap16Tag:   { uint16_t n = 0; return cur.read_be16(n, err) && parse_counted_map<BinaryTagDialect>(cur, n, val_off, sink, read_map_key, err); }
            case Spec::kMap32Tag:   { uint32_t n = 0; return cur.read_be32(n, err) && parse_counted_map<BinaryTagDialect>(cur, n, val_off, sink, read_map_key, err); }
            default:
                return Spec::parse_extension(tag, val_off, cur, sink, err);
        }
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
        else if (v <= 0xffffu) write_be16_at(p, Spec::kUint16Tag, uint16_t(v));
        else if (v <= 0xffffffffULL) write_be32_at(p, Spec::kUint32Tag, uint32_t(v));
        else write_be64_at(p, Spec::kUint64Tag, v);
    }
    static FLEXSER_AINLINE void write_i64_at(char*& __restrict p, int64_t v) noexcept {
        if (v >= 0) { write_u64_at(p, uint64_t(v)); return; }
        if (v >= static_cast<int8_t>(Spec::kNegFixIntMin)) *p++ = char(int8_t(v));
        else if (v >= -128) { *p++ = char(Spec::kInt8Tag); *p++ = char(int8_t(v)); }
        else if (v >= -32768) write_be16_at(p, Spec::kInt16Tag, uint16_t(int16_t(v)));
        else if (v >= INT32_MIN) write_be32_at(p, Spec::kInt32Tag, uint32_t(int32_t(v)));
        else write_be64_at(p, Spec::kInt64Tag, uint64_t(v));
    }
    static FLEXSER_AINLINE void write_str_hdr_at(char*& __restrict p, size_t n, uint8_t t8, uint8_t t16, uint8_t t32, bool fix) noexcept {
        constexpr size_t kFixMax = static_cast<uint8_t>(~Spec::kFixStrMask);
        if (fix && n <= kFixMax) [[likely]] *p++ = char(Spec::kFixStrBase | uint8_t(n));
        else if (n <= 0xffu) { *p++ = char(t8); *p++ = char(n); }
        else if (n <= 0xffffu) write_be16_at(p, t16, uint16_t(n));
        else write_be32_at(p, t32, uint32_t(n));
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_u8(Spec::kNilTag); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_u8(v ? Spec::kTrueTag : Spec::kFalseTag); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.ensure(9u); char* p = s.raw_cursor(); write_u64_at(p, v); s.set_raw_cursor(p); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.ensure(9u); char* p = s.raw_cursor(); write_i64_at(p, v); s.set_raw_cursor(p); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_tag_be64(Spec::kFloat64Tag, std::bit_cast<uint64_t>(v)); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) {
        s.ensure(5u + sv.size()); char* p = s.raw_cursor();
        write_str_hdr_at(p, sv.size(), Spec::kStr8Tag, Spec::kStr16Tag, Spec::kStr32Tag, true);
        if (!sv.empty()) { std::memcpy(p, sv.data(), sv.size()); p += sv.size(); }
        s.set_raw_cursor(p);
    }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        s.ensure(5u + b.size()); char* p = s.raw_cursor();
        write_str_hdr_at(p, b.size(), Spec::kBin8Tag, Spec::kBin16Tag, Spec::kBin32Tag, false);
        if (!b.empty()) { std::memcpy(p, b.data(), b.size()); p += b.size(); }
        s.set_raw_cursor(p);
    }
    static void begin_array(flexser::detail::ByteSink& s, size_t n) {
        if (n <= Spec::kFixArrMax) s.put_u8(uint8_t(Spec::kFixArrBase | n));
        else if (n <= 0xffffu) s.put_tag_be16(Spec::kArr16Tag, uint16_t(n));
        else s.put_tag_be32(Spec::kArr32Tag, uint32_t(n));
    }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink&) {}
    static void begin_object(flexser::detail::ByteSink& s, size_t n) {
        if (n <= Spec::kFixMapMax) s.put_u8(uint8_t(Spec::kFixMapBase | n));
        else if (n <= 0xffffu) s.put_tag_be16(Spec::kMap16Tag, uint16_t(n));
        else s.put_tag_be32(Spec::kMap32Tag, uint32_t(n));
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
        else write_be16_at(p, Spec::kMap16Tag, uint16_t(n));
    }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*&) noexcept {}
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*&) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) *p++ = char(v ? Spec::kTrueTag : Spec::kFalseTag);
        else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) write_i64_at(p, v);
        else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) write_u64_at(p, v);
        else if constexpr (std::is_floating_point_v<Clean>) write_be64_at(p, Spec::kFloat64Tag, std::bit_cast<uint64_t>(double(v)));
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

