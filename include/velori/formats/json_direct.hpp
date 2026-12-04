// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json_direct.hpp — Exact-Token Register-Unrolled JSON Direct Serde
// ----------------------------------------------------------------------------
// Combines:
//   1. Exact-token compile-time offset struct reader (`try_read_flat_struct`):
//      verifies the entire struct's token budget in ONE bounds check, indexes all
//      keys, colons, commas, strings, and scalars at compile-time constant `tp[K]`
//      offsets, decodes fields into CPU registers (`StructT local`) with zero
//      heap-aliasing reloads, and stores once at the end.
//   2. General speculative + `CompileTimeKeyMap` reader for nested/reordered/
//      omitted/escaped JSON objects with 100% RFC 8259 conformance.
// ============================================================================

#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/reflect.hpp"
#include "../core/result.hpp"
#include "../core/serde.hpp"
#include "json_reader.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace velori::json::detail {

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_value(
    JsonCursor& cur, T& raw_out, Error& err, bool forbid_views = false);

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_primitive(JsonCursor& cur, T& out, Error& err) {
    const auto value = cur.scalar();
    if constexpr (std::same_as<T, bool>) {
        if (classify_json_scalar(value) != NodeKind::Bool) [[unlikely]] {
            err = Error{ErrorCode::TypeMismatch, cur.offset(), "expected JSON boolean"};
            return false;
        }
        out = value.size() == 4u;
    } else {
        if (!serde::detail::decode_strict_number(value, cur.offset(), out, err)) [[unlikely]] {
            return false;
        }
    }
    cur.advance_scalar();
    return true;
}

[[nodiscard]] VELORI_AINLINE bool decode_direct_string(
    const JsonSource& source, JsonString token, std::string_view& out, Error& err, bool forbid_views = false) {
    const auto raw = source.bytes(token);
    if (source.first_escape(raw)) [[unlikely]] {
        if (!source.validate_string(token, err)) return false;
        err = Error{ErrorCode::UnbufferedEscapeInView, token.open + 1u,
                    "escaped JSON string requires a retained Document"};
        return false;
    }
    if (forbid_views && !raw.empty()) [[unlikely]] {
        err = Error{ErrorCode::UnbufferedEscapeInView, token.open + 1u,
                    "rvalue JSON string_view requires a retained Document"};
        return false;
    }
    out = raw;
    return true;
}

[[nodiscard]] inline bool decode_direct_string(
    const JsonSource& source, JsonString token, std::string& out, Error& err, bool /*forbid_views*/ = false) {
    const auto raw = source.bytes(token);
    const char* first = source.first_escape(raw);
    if (!first) [[likely]] {
        out.assign(raw);
        return true;
    }
    out.resize(raw.size());
    size_t written = 0;
    if (!escape::detail::unescape_backslash_from(raw.data(), raw.size(), first, out.data(), written, true)) [[unlikely]] {
        err = Error{ErrorCode::InvalidEscape, token.open, "invalid JSON string escape"};
        return false;
    }
    out.resize(written);
    return true;
}

template <typename F>
consteval bool is_flat_fast_direct_field() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<F&>()))>;
    return std::same_as<Clean, bool> ||
           std::is_arithmetic_v<Clean> ||
           std::same_as<Clean, std::string_view> ||
           std::same_as<Clean, std::string>;
}

template <typename F>
consteval bool is_flat_string_direct_field() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<F&>()))>;
    return std::same_as<Clean, std::string_view> || std::same_as<Clean, std::string>;
}

template <typename T>
struct FlatStructLayout {
    static constexpr bool kEligible = false;
    static constexpr size_t kTotalTokens = 8u;
};

template <reflect::ReflectableAggregate StructT>
struct FlatStructLayout<StructT> {
    static constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using Tup = typename reflect::CompileTimeKeyMap<StructT>::TupleT;

    static constexpr bool kEligible = []() consteval {
        if constexpr (N == 0 || N > 16) return false;
        for (size_t i = 0; i < N; ++i) {
            if (KeyMap::kTable.quoted_tokens[i].mask == 0) return false;
        }
        return []<size_t... Is>(std::index_sequence<Is...>) consteval {
            return (is_flat_fast_direct_field<std::tuple_element_t<Is, Tup>>() && ...);
        }(std::make_index_sequence<N>{});
    }();

    static constexpr std::array<size_t, N ? N : 1> kFieldTokOff = []() consteval {
        std::array<size_t, N ? N : 1> offs{};
        if constexpr (kEligible) {
            size_t cur = 0;
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                auto step = [&]<size_t I>() {
                    offs[I] = cur;
                    constexpr bool is_str = is_flat_string_direct_field<std::tuple_element_t<I, Tup>>();
                    cur += (is_str ? 5u : 4u) + ((I + 1u < N) ? 1u : 0u);
                };
                (step.template operator()<Is>(), ...);
            }(std::make_index_sequence<N>{});
        }
        return offs;
    }();

    static constexpr size_t kCloseBraceTok = []() consteval {
        if constexpr (!kEligible) return 0;
        else {
            constexpr bool last_str = is_flat_string_direct_field<std::tuple_element_t<N - 1u, Tup>>();
            return kFieldTokOff[N - 1u] + (last_str ? 5u : 4u);
        }
    }();
    static constexpr size_t kTotalTokens = kCloseBraceTok + 1u;
};

template <typename RawFieldT>
[[nodiscard]] VELORI_AINLINE bool decode_flat_field_fast(
    const char* __restrict base, const uint32_t* __restrict ftok, RawFieldT& raw_field, bool forbid_views) noexcept {
    auto& out = serde::detail::unwrap_all(raw_field);
    using Clean = std::remove_cvref_t<decltype(out)>;
    if constexpr (std::same_as<Clean, std::string_view>) {
        const uint32_t vopen = ftok[3], vclose = ftok[4];
        if (base[vopen] != '"') [[unlikely]] return false;
        const uint32_t len = vclose - vopen - 1u;
        if (forbid_views && len != 0u) [[unlikely]] return false;
        out = std::string_view(base + vopen + 1u, len);
        return true;
    } else if constexpr (std::same_as<Clean, std::string>) {
        const uint32_t vopen = ftok[3], vclose = ftok[4];
        if (base[vopen] != '"') [[unlikely]] return false;
        out.assign(base + vopen + 1u, vclose - vopen - 1u);
        return true;
    } else {
        const uint32_t vs = ftok[3];
        uint32_t ve = ftok[4];
        if (static_cast<uint8_t>(base[ve - 1u]) <= 0x20u) [[unlikely]] {
            while (ve > vs && is_json_whitespace(base[ve - 1u])) --ve;
        }
        const size_t vlen = ve - vs;
        if constexpr (std::same_as<Clean, bool>) {
            if (vlen == 4u && velori::detail::load_u32_le(base + vs) == velori::detail::load_u32_le("true")) {
                out = true;
                return true;
            }
            if (vlen == 5u && velori::detail::load_u32_le(base + vs) == velori::detail::load_u32_le("fals") &&
                base[vs + 4u] == 'e') {
                out = false;
                return true;
            }
            return false;
        } else {
            return num::detail::read_strict_number(std::string_view(base + vs, vlen), out);
        }
    }
}

// Reads a complete flat struct right after `{` has been opened, using ONE bounds check
// and compile-time constant token offsets into stack-register `tmp` before writing `out`.
template <typename StructT>
[[nodiscard]] VELORI_AINLINE bool try_read_flat_struct_after_brace(
    JsonCursor& cur, StructT& out, bool forbid_views) {
    using Layout = FlatStructLayout<StructT>;
    if constexpr (!Layout::kEligible) {
        (void)cur; (void)out; (void)forbid_views;
        return false;
    } else {
        if (cur.source().has_backslash || cur.remaining() < Layout::kTotalTokens) [[unlikely]] return false;
        const uint32_t* __restrict const tp = cur.raw_tokens();
        const char* __restrict const base = cur.source().input.data();
        const size_t in_len = cur.source().input.size();
        constexpr size_t N = Layout::N;
        constexpr size_t kLastKeyTok = Layout::kFieldTokOff[N - 1u];

        if (base[tp[Layout::kCloseBraceTok]] != '}' || tp[kLastKeyTok] + 9u > in_len) [[unlikely]] {
            return false;
        }

        StructT tmp{};
        auto refs = reflect::detail::tie_fields<N>(tmp);
        using KeyMap = typename Layout::KeyMap;

        const bool ok = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            auto one = [&]<size_t I>() __attribute__((always_inline)) -> bool {
                constexpr size_t off = Layout::kFieldTokOff[I];
                if constexpr (I > 0) {
                    if (base[tp[off - 1u]] != ',') return false;
                }
                const uint32_t kopen = tp[off];
                const uint32_t kclose = tp[off + 1u];
                constexpr auto qt = KeyMap::kTable.quoted_tokens[I];
                if (base[kopen] != '"' || base[tp[off + 2u]] != ':' || (kclose - kopen) != (qt.key_len + 1u)) {
                    return false;
                }
                if (((velori::detail::load_u64_le(base + kopen + 1u) ^ qt.pattern) & qt.mask) != 0) {
                    return false;
                }
                return decode_flat_field_fast(base, tp + off, std::get<I>(refs), forbid_views);
            };
            return (one.template operator()<Is>() && ...);
        }(std::make_index_sequence<N>{});

        if (!ok) [[unlikely]] return false;
        out = std::move(tmp);
        cur.close_raw_tokens(tp + Layout::kTotalTokens);
        return true;
    }
}

template <typename StructT>
[[nodiscard]] inline bool read_direct_struct_body(JsonCursor& cur, StructT& out, Error& err, bool forbid_views);

template <typename StructT>
[[nodiscard]] VELORI_AINLINE bool decode_flat_struct_at_tokens(
    const char* __restrict base, size_t in_len, const uint32_t* __restrict tp,
    StructT& out, bool forbid_views) noexcept {
    using Layout = FlatStructLayout<StructT>;
    constexpr size_t N = Layout::N;
    constexpr size_t kLastKeyTok = Layout::kFieldTokOff[N - 1u];
    if (base[tp[Layout::kCloseBraceTok]] != '}' || tp[kLastKeyTok] + 9u > in_len) [[unlikely]] {
        return false;
    }
    StructT tmp{};
    auto refs = reflect::detail::tie_fields<N>(tmp);
    using KeyMap = typename Layout::KeyMap;
    const bool ok = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
        auto one = [&]<size_t I>() __attribute__((always_inline)) -> bool {
            constexpr size_t off = Layout::kFieldTokOff[I];
            if constexpr (I > 0) {
                if (base[tp[off - 1u]] != ',') return false;
            }
            const uint32_t kopen = tp[off];
            const uint32_t kclose = tp[off + 1u];
            constexpr auto qt = KeyMap::kTable.quoted_tokens[I];
            if (base[kopen] != '"' || base[tp[off + 2u]] != ':' || (kclose - kopen) != (qt.key_len + 1u)) {
                return false;
            }
            if (((velori::detail::load_u64_le(base + kopen + 1u) ^ qt.pattern) & qt.mask) != 0) {
                return false;
            }
            return decode_flat_field_fast(base, tp + off, std::get<I>(refs), forbid_views);
        };
        return (one.template operator()<Is>() && ...);
    }(std::make_index_sequence<N>{});
    if (!ok) [[unlikely]] return false;
    out = std::move(tmp);
    return true;
}

template <typename VecT>
[[nodiscard]] inline bool read_direct_array(JsonCursor& cur, VecT& out, Error& err, bool forbid_views) {
    if (!cur.open('[', err)) return false;
    out.clear();
    if (cur.close(']')) return true;

    using ElemT = typename VecT::value_type;
    if constexpr (FlatStructLayout<ElemT>::kEligible) {
        using Layout = FlatStructLayout<ElemT>;
        constexpr size_t kElemStride = 1u + Layout::kTotalTokens; // '{' + body + '}'
        if (!cur.source().has_backslash && cur.remaining_depth() > 0u &&
            cur.remaining() >= kElemStride + 1u) [[likely]] {
            const char* __restrict const base = cur.source().input.data();
            const size_t in_len = cur.source().input.size();
            const uint32_t* __restrict tp = cur.raw_tokens();
            const uint32_t* const tok_end = tp + cur.remaining();

            if constexpr (requires { out.reserve(size_t{}); }) {
                const size_t est = (static_cast<size_t>(tok_end - tp) + 1u) / (kElemStride + 1u);
                if (out.capacity() < est) out.reserve(est);
            }

            while (static_cast<size_t>(tok_end - tp) >= kElemStride + 1u && base[tp[0]] == '{') {
                if constexpr (requires { out.capacity(); }) {
                    if (out.size() == out.capacity()) [[unlikely]] break;
                }
                ElemT item{};
                if (!decode_flat_struct_at_tokens(base, in_len, tp + 1u, item, forbid_views)) [[unlikely]] {
                    break;
                }
                out.push_back(std::move(item));
                tp += kElemStride;
                const char sep = base[tp[0]];
                if (sep == ',') [[likely]] {
                    ++tp;
                    if (tp < tok_end && base[tp[0]] == ']') [[unlikely]] {
                        // Trailing comma `[ {...}, ]`: sync cursor to `]` so general loop emits InvalidSyntax!
                        cur.set_raw_tokens(tp);
                        return cur.fail(err, ErrorCode::InvalidSyntax, "trailing comma in JSON array");
                    }
                    continue;
                }
                if (sep == ']') {
                    cur.set_raw_tokens(tp + 1u);
                    cur.restore_one_depth();
                    return true;
                }
                break;
            }
            cur.set_raw_tokens(tp);
        }
    }

    do {
        ElemT item{};
        if (!read_json_direct_value(cur, item, err, forbid_views)) return false;
        out.push_back(std::move(item));
    } while (cur.take(','));
    return cur.require_close(']', err);
}

template <typename MapT>
[[nodiscard]] inline bool read_direct_map(JsonCursor& cur, MapT& out, Error& err, bool forbid_views) {
    if (!cur.open('{', err)) return false;
    out.clear();
    return cur.read_members(err, [&](JsonString token) {
        typename MapT::key_type key;
        if (!decode_direct_string(cur.source(), token, key, err, forbid_views)) return false;
        typename MapT::mapped_type value{};
        if (!read_json_direct_value(cur, value, err, forbid_views)) return false;
        out[std::move(key)] = std::move(value);
        return true;
    });
}

template <typename KeyMap>
[[nodiscard]] VELORI_AINLINE bool match_json_struct_key(
    const JsonSource& source, JsonString key,
    size_t& io_expected_idx, bool& io_ordered, int& out_idx, Error& err) {
    const auto raw = source.bytes(key);
    const size_t koff = key.open + 1u;
    const size_t klen = raw.size();
    if (source.first_escape(raw)) [[unlikely]] {
        std::string esc_scratch;
        if (!decode_direct_string(source, key, esc_scratch, err, false)) return false;
        out_idx = KeyMap::lookup(esc_scratch, false);
        io_ordered = false;
        return true;
    }
    if (io_ordered && io_expected_idx < KeyMap::kFields) {
        const auto& qt = KeyMap::kTable.quoted_tokens[io_expected_idx];
        if (qt.mask != 0 && koff + 8u <= source.input.size()) [[likely]] {
            if ((key.close - key.open) == (qt.key_len + 1u) &&
                ((velori::detail::load_u64_le(raw.data()) ^ qt.pattern) & qt.mask) == 0) [[likely]] {
                out_idx = static_cast<int>(io_expected_idx++);
                return true;
            }
        }
        io_ordered = false;
    }
    out_idx = (koff + 8u <= source.input.size())
                  ? KeyMap::lookup_padded(raw.data(), klen)
                  : KeyMap::lookup(std::string_view(raw.data(), klen), false);
    return true;
}

template <typename StructT, typename FieldT>
VELORI_AINLINE void clear_if_vector(FieldT& f) {
    auto& uf = serde::detail::unwrap_rename(f);
    if constexpr (reflect::is_vector_v<std::remove_cvref_t<decltype(uf)>>) uf.clear();
}

template <typename StructT>
[[nodiscard]] inline bool read_direct_struct_body(JsonCursor& cur, StructT& out, Error& err, bool forbid_views) {
    constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;

    if constexpr (N > 0) {
        auto refs = reflect::detail::tie_fields<N>(out);
        [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            (clear_if_vector<StructT>(std::get<Is>(refs)), ...);
        }(std::make_index_sequence<N>{});
    }

    size_t expected_idx = 0;
    bool ordered = true;
    return cur.read_members(err, [&](JsonString key) {
        int field = -1;
        if (!match_json_struct_key<KeyMap>(cur.source(), key, expected_idx, ordered, field, err))
            return false;
        if (field < 0) return skip_json_value(cur, err);
        return reflect::dispatch_field(out, field, [&](auto& fref, auto) {
            return read_json_direct_value(cur, fref, err, forbid_views);
        });
    });
}

template <typename StructT>
[[nodiscard]] VELORI_AINLINE bool read_direct_struct(JsonCursor& cur, StructT& out, Error& err, bool forbid_views) {
    if (!cur.open('{', err)) return false;
    if constexpr (FlatStructLayout<StructT>::kEligible) {
        if (try_read_flat_struct_after_brace(cur, out, forbid_views)) [[likely]] return true;
    }
    return read_direct_struct_body(cur, out, err, forbid_views);
}

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_value(
    JsonCursor& cur, T& raw_out, Error& err, bool forbid_views) {
    auto& out = serde::detail::unwrap_rename(raw_out);
    using Clean = std::remove_cvref_t<decltype(out)>;

    if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        return read_json_direct_value(cur, out.get(), err, forbid_views);
    } else if constexpr (reflect::is_optional_v<Clean>) {
        if (cur.peek() == 'n' && cur.scalar() == "null") {
            out.reset();
            cur.advance_scalar();
            return true;
        }
        typename Clean::value_type inner{};
        if (!read_json_direct_value(cur, inner, err, forbid_views)) return false;
        out = std::move(inner);
        return true;
    } else if constexpr (std::same_as<Clean, std::string_view> || std::same_as<Clean, std::string>) {
        if (cur.peek() != '"') [[unlikely]]
            return cur.fail(err, ErrorCode::TypeMismatch, "expected JSON string");
        return decode_direct_string(cur.source(), cur.string_token(), out, err, forbid_views);
    } else if constexpr (std::is_arithmetic_v<Clean>) {
        return read_json_direct_primitive(cur, out, err);
    } else if constexpr (reflect::SequenceContainerLike<Clean>) {
        return read_direct_array(cur, out, err, forbid_views);
    } else if constexpr (reflect::StringMapLike<Clean>) {
        return read_direct_map(cur, out, err, forbid_views);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        return read_direct_struct(cur, out, err, forbid_views);
    } else {
        return cur.fail(err, ErrorCode::TypeMismatch, "unsupported type in direct JSON reader");
    }
}

} // namespace velori::json::detail
