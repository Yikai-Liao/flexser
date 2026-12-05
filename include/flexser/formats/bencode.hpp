// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/bencode.hpp — Declarative BEP-0003 Bencode Dialect & Emitter
// ============================================================================

#include "../core/facade.hpp"
#include "../core/tlv_engine.hpp"

#include <limits>
#include <span>
#include <string_view>

namespace flexser::bencode {

struct BencodeDialect {
    static constexpr Format kFormat = Format::Bencode;
    static constexpr bool allows_reopened_paths = false;
    static constexpr bool kSortedStructKeys = true;
    static constexpr core::KeyFrameSpec kKeySpec{"", "", '\0', nullptr, core::KeyLenMode::DecimalColon};
    static constexpr core::KeyFrameSpec kFirstKeySpec = kKeySpec;
    static constexpr core::KeyFrameSpec kNextKeySpec = kKeySpec;

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const char*& __restrict q, const char* safe_end, const char*) noexcept {
        if (q >= safe_end || *q != 'd') [[unlikely]] return false;
        ++q; return true;
    }
    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(
        const char*& __restrict q, const char* end) noexcept {
        if (q >= end || *q != 'e') [[unlikely]] return false;
        ++q; return true;
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_scalar_reg(
        const char*& __restrict q, const char* safe_end, const char* end, bool, bool forbid_views, F& fref) {
        if (q >= safe_end) [[unlikely]] return false;
        if constexpr (std::same_as<F, bool>) {
            if (q[0] != 'i' || (q[1] != '0' && q[1] != '1') || q[2] != 'e') [[unlikely]] return false;
            fref = (q[1] == '1'); q += 3; return true;
        } else if constexpr (std::is_integral_v<F>) {
            if (*q != 'i') [[unlikely]] return false;
            return core::tlv::read_swar_delimited_int_reg<'e'>(++q, safe_end, fref);
        } else if constexpr (std::same_as<F, std::string_view> || std::same_as<F, std::string> ||
                             reflect::is_byte_span_v<F> || reflect::is_byte_vector_v<F>) {
            return core::tlv::read_swar_len_colon_slice_reg(q, safe_end, end, forbid_views, fref);
        } else {
            return false;
        }
    }

    [[nodiscard]] static bool skip_value(dialect::TextCursor& cur, Error& err) noexcept {
        dialect::ValidateSink sink{}; return parse_value(cur, sink, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in Bencode");
        const size_t val_off = cur.offset();
        switch (cur.peek()) {
            case 'i': {
                cur.advance(1u); int64_t v = 0;
                return cur.scan_canonical_int_until<'e'>(v, err) && sink.on_i64(v, val_off, err);
            }
            case 'l': {
                if (!cur.enter_depth(err)) return false;
                cur.advance(1u);
                const bool ok = sink.enter_array(0u, val_off, [&](auto& arr, Error& e) -> bool {
                    using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
                    if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>()) {
                        if (cur.remaining_depth() >= 2u) [[likely]] {
                            const char* p = cur.ptr(); size_t di = 0u;
                            const bool done = dialect::fast::decode_struct_seq<BencodeDialect>(
                                p, cur.safe_end_ptr(), cur.end_ptr(), false, arr, std::numeric_limits<size_t>::max(), di,
                                [](const char* xp) noexcept { return *xp == 'd'; },
                                [](const char*& xp) noexcept {
                                    if (*xp == 'e') { ++xp; return dialect::fast::SeqSpecStep::Done; }
                                    return dialect::fast::SeqSpecStep::Continue;
                                });
                            cur.set_ptr(p);
                            if (done) [[likely]] return true;
                        }
                    }
                    while (!cur.consume_if('e')) {
                        if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed Bencode list");
                        if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, e)) return false;
                    }
                    return true;
                }, err);
                cur.leave_depth(); return ok;
            }
            case 'd': {
                if (!cur.enter_depth(err)) return false;
                cur.advance(1u);
                const bool ok = sink.enter_object(0u, val_off, [&](auto& obj, Error& e) -> bool {
                    std::string_view prev_key{}; bool has_prev = false;
                    using ScopeT = std::remove_cvref_t<decltype(obj)>;
                    if constexpr (ScopeT::kIsStructScope) {
                        const auto st = obj.template try_parse_ordered_fields<kKeySpec, kKeySpec, true>(
                            [&]<size_t, size_t I, auto ent, auto>(Error& ke) -> dialect::OrderedFieldStep {
                                if (cur.consume_if('e')) return dialect::OrderedFieldStep::EarlyEnd;
                                if (cur.eof()) { ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed Bencode dict"}; return dialect::OrderedFieldStep::Error; }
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
                        if (st == dialect::OrderedFieldStep::Matched && cur.consume_if('e')) [[likely]] return true;
                    }
                    while (!cur.consume_if('e')) {
                        if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed Bencode dict");
                        dialect::StringToken key{};
                        if (!cur.scan_netstring(key, e)) return false;
                        if (has_prev && !(prev_key < key.bytes)) [[unlikely]] {
                            e = Error{ErrorCode::InvalidSyntax, key.offset, "Bencode keys must be strictly sorted"}; return false;
                        }
                        prev_key = key.bytes; has_prev = true;
                        if (!obj.on_key(key, [&](auto& fs, Error& fe) { return parse_value(cur, fs, fe); },
                                        [&](Error& se) { return skip_value(cur, se); }, e)) return false;
                    }
                    return true;
                }, err);
                cur.leave_depth(); return ok;
            }
            default: {
                dialect::StringToken tok{};
                return cur.scan_netstring(tok, err) && sink.on_string(tok, err);
            }
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::TextCursor cur(input);
        return parse_value(cur, sink, err) &&
               (cur.eof() || cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after Bencode root"));
    }
};

struct BencodeEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = true;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr core::KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, core::KeyLenMode::DecimalColon};

    static void emit_null(flexser::detail::ByteSink& s) { s.put_2chars('0', ':'); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_raw(v ? "i1e" : "i0e", 3u); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_char('i'); s.put_i64(v); s.put_char('e'); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_char('i'); s.put_u64(v); s.put_char('e'); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) {
        char buf[40];
        char* end = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
        emit_string(s, std::string_view(buf, static_cast<size_t>(end - buf)));
    }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { s.put_u64(sv.size()); s.put_char(':'); s.put_sv(sv); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) { s.put_u64(b.size()); s.put_char(':'); s.put_bytes(b); }
    static void begin_array(flexser::detail::ByteSink& s, size_t) { s.put_char('l'); }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink& s) { s.put_char('e'); }
    static void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_char('d'); }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t) { emit_string(s, k); }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char('e'); }

    template <typename F>
    static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::is_arithmetic_v<Clean>) return 48u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return v.size() + 24u;
        else return std::string_view(v).size() + 24u;
    }
    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept { *p++ = 'd'; }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept { *p++ = 'e'; }
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*& __restrict) noexcept {}

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(flexser::detail::ByteSink&, char*& __restrict p, const F& v, size_t) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) { std::memcpy(p, v ? "i1e" : "i0e", 3u); p += 3; }
        else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) { *p++ = 'i'; p = num::write_i64_radix100(p, v); *p++ = 'e'; }
        else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) { *p++ = 'i'; p = num::write_u64_radix100(p, v); *p++ = 'e'; }
        else if constexpr (std::is_floating_point_v<Clean>) {
            char buf[40];
            char* fend = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
            core::tlv::write_len_colon_bytes_unchecked(p, buf, static_cast<size_t>(fend - buf));
        } else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            core::tlv::write_len_colon_bytes_unchecked(p, v.data(), v.size());
        } else {
            const std::string_view sv(v);
            core::tlv::write_len_colon_bytes_unchecked(p, sv.data(), sv.size());
        }
    }
};

FLEXSER_DEFINE_DIALECT_API_NO_OPTS(BencodeDialect)
FLEXSER_DEFINE_EMITTER_API(BencodeEmitter)

} // namespace flexser::bencode
