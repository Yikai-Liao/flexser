// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/bencode.hpp — Canonical BEP-0003 Bencode Dialect Over `core/dialect.hpp`
// ----------------------------------------------------------------------------
// Pure deterministic grammar (`BencodeDialect` + `BencodeEmitter`) inheriting:
//   - Zero-allocation validator (`bencode::validate`)
//   - 16B `Document` DOM parser (`bencode::parse`, `bencode::parse_into`)
//   - Zero-Tape C++20 struct/container reflection with compile-time sorted
//     netstring key framing (`KeyLenMode::DecimalColon`)
//   - Lexicographically sorted BEP-0003 writer (`to_bencode`, `bencode::write_string`)
// ============================================================================

#include "../core/dialect.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::bencode {

struct BencodeDialect {
    static constexpr Format kFormat = Format::Bencode;
    static constexpr bool allows_reopened_paths = false;
    static constexpr core::KeyFrameSpec kKeySpec{"", "", '\0', nullptr, core::KeyLenMode::DecimalColon};

    [[nodiscard]] static bool skip_value(dialect::TextCursor& cur, Error& err) noexcept {
        dialect::ValidateSink sink{};
        return parse_value(cur, sink, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dialect::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in Bencode value");
        }
        const size_t val_off = cur.offset();
        switch (cur.peek()) {
            case 'i': {
                cur.advance(1u);
                int64_t v = 0;
                if (!cur.scan_canonical_int_until<'e'>(v, err)) return false;
                return sink.on_i64(v, val_off, err);
            }
            case 'l': {
                if (!cur.enter_depth(err)) return false;
                cur.advance(1u);
                const bool ok = sink.enter_array(0u, val_off, [&](auto& arr, Error& e) -> bool {
                    while (!cur.consume_if('e')) {
                        if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed Bencode list");
                        if (!arr.next_element([&](auto& elem, Error& ee) { return parse_value(cur, elem, ee); }, e))
                            return false;
                    }
                    return true;
                }, err);
                cur.leave_depth();
                return ok;
            }
            case 'd': {
                if (!cur.enter_depth(err)) return false;
                cur.advance(1u);
                const bool ok = sink.enter_object(0u, val_off, [&](auto& obj, Error& e) -> bool {
                    std::string_view prev_key{};
                    bool has_prev = false;
                    using ScopeT = std::remove_cvref_t<decltype(obj)>;
                    if constexpr (ScopeT::kIsStructScope) {
                        const auto st = obj.template try_parse_ordered_fields<kKeySpec, kKeySpec, /*SortedOrder=*/true>(
                            [&]<size_t /*K*/, size_t I, auto ent, auto /*plain*/>(Error& ke) __attribute__((always_inline))
                                -> dialect::OrderedFieldStep {
                                if (cur.consume_if('e')) return dialect::OrderedFieldStep::EarlyEnd;
                                if (cur.eof()) {
                                    ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed Bencode dict"};
                                    return dialect::OrderedFieldStep::Error;
                                }
                                if constexpr (ent.len > 0u) {
                                    if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                        prev_key = ScopeT::KeyMap::kNames[I];
                                        has_prev = true;
                                        return dialect::OrderedFieldStep::Matched;
                                    }
                                }
                                return dialect::OrderedFieldStep::FallbackMidPair;
                            },
                            [&](auto& fsink, Error& fe) __attribute__((always_inline)) -> bool {
                                return parse_value(cur, fsink, fe);
                            },
                            e);
                        if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                        if (st == dialect::OrderedFieldStep::Error) return false;
                        if (st == dialect::OrderedFieldStep::Matched && cur.consume_if('e')) [[likely]] return true;
                    }

                    while (!cur.consume_if('e')) {
                        if (cur.eof()) [[unlikely]] return cur.fail(e, ErrorCode::UnexpectedEof, "unclosed Bencode dict");
                        dialect::StringToken key{};
                        if (!cur.scan_netstring(key, e)) return false;
                        if (has_prev && !(prev_key < key.bytes)) [[unlikely]] {
                            e = Error{ErrorCode::InvalidSyntax, key.offset,
                                      "Bencode dictionary keys must be strictly sorted"};
                            return false;
                        }
                        prev_key = key.bytes;
                        has_prev = true;
                        if (!obj.on_key(key,
                                        [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                        [&](Error& se) { return skip_value(cur, se); },
                                        e)) {
                            return false;
                        }
                    }
                    return true;
                }, err);
                cur.leave_depth();
                return ok;
            }
            default: {
                dialect::StringToken tok{};
                if (!cur.scan_netstring(tok, err)) return false;
                return sink.on_string(tok, err);
            }
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view input, Sink& sink, Error& err) {
        dialect::TextCursor cur(input);
        if (!parse_value(cur, sink, err)) return false;
        if (!cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::InvalidSyntax, "trailing bytes after Bencode root");
        }
        return true;
    }
};

struct BencodeEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = true;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = false;
    static constexpr core::KeyFrameSpec kWriteKeySpec{"", "", '\0', nullptr, core::KeyLenMode::DecimalColon};

    static void emit_null(flexser::detail::ByteSink& sink) { sink.put_2chars('0', ':'); }
    static void emit_bool(flexser::detail::ByteSink& sink, bool v) { sink.put_raw(v ? "i1e" : "i0e", 3u); }
    static void emit_i64(flexser::detail::ByteSink& sink, int64_t v) {
        sink.put_char('i');
        sink.put_i64(v);
        sink.put_char('e');
    }
    static void emit_u64(flexser::detail::ByteSink& sink, uint64_t v) {
        sink.put_char('i');
        sink.put_u64(v);
        sink.put_char('e');
    }
    static void emit_f64(flexser::detail::ByteSink& sink, double v) {
        char buf[40];
        char* end = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(buf, buf + 40, v);
        emit_string(sink, std::string_view(buf, static_cast<size_t>(end - buf)));
    }
    static void emit_string(flexser::detail::ByteSink& sink, std::string_view sv) {
        sink.put_u64(sv.size());
        sink.put_char(':');
        sink.put_sv(sv);
    }
    static void emit_bytes(flexser::detail::ByteSink& sink, std::span<const std::byte> b) {
        sink.put_u64(b.size());
        sink.put_char(':');
        sink.put_bytes(b);
    }
    static void begin_array(flexser::detail::ByteSink& sink, size_t) { sink.put_char('l'); }
    static void before_element(flexser::detail::ByteSink&, size_t) {}
    static void end_array(flexser::detail::ByteSink& sink) { sink.put_char('e'); }
    static void begin_object(flexser::detail::ByteSink& sink, size_t) { sink.put_char('d'); }
    static void emit_key(flexser::detail::ByteSink& sink, std::string_view k, size_t) { emit_string(sink, k); }
    static void end_object(flexser::detail::ByteSink& sink) { sink.put_char('e'); }
};

[[nodiscard]] inline Result<void> validate(std::string_view input) {
    return dialect::validate<BencodeDialect>(input);
}

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input) {
    return dialect::parse_dom_into<BencodeDialect>(doc, input);
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input) {
        return bencode::parse_into(doc, input);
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
    return dialect::read_direct_into<BencodeDialect, T>(input, out, forbid_views);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<BencodeDialect, T>(input, forbid_views);
}

template <typename T>
void to_string_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 256u);
    dialect::emit_reflected<BencodeEmitter>(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    dialect::emit_reflected<BencodeEmitter>(sink, val);
    return sink.to_string();
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 32u);
    dialect::emit_dom_node<BencodeEmitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::bencode
