// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/reflect.hpp"
#include "../core/result.hpp"
#include "../core/serde.hpp"
#include "json_reader.hpp"

#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::json::detail {

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_value(JsonCursor& cur, T& raw_out, Error& err);

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_primitive(JsonCursor& cur, T& out, Error& err) {
    const auto value = cur.scalar();
    if constexpr (std::same_as<T, bool>) {
        if (classify_json_scalar(value) != NodeKind::Bool) {
            err = serde::detail::json_scalar_mismatch(cur.offset());
            return false;
        }
        out = value.size() == 4u;
    } else {
        auto result = serde::detail::decode_json_number(value, cur.offset(), out);
        if (!result) {
            err = result.error();
            return false;
        }
    }
    cur.advance_scalar();
    return true;
}

[[nodiscard]] VELORI_AINLINE bool decode_direct_string(
    const JsonSource& source, JsonString token, std::string_view& out, Error& err) {
    const auto raw = source.bytes(token);
    if (source.first_escape(raw)) [[unlikely]] {
        if (!source.validate_string(token, err)) return false;
        err = Error{ErrorCode::UnbufferedEscapeInView, token.open + 1u,
                    "escaped JSON string requires a retained Document"};
        return false;
    }
    out = raw;
    return true;
}

[[nodiscard]] inline bool decode_direct_string(
    const JsonSource& source, JsonString token, std::string& out, Error& err) {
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

template <typename VecT>
[[nodiscard]] inline bool read_direct_array(JsonCursor& cur, VecT& out, Error& err) {
    if (!cur.open('[', err)) return false;
    out.clear();
    if (!cur.close(']')) {
        do {
            typename VecT::value_type item{};
            if (!read_json_direct_value(cur, item, err)) return false;
            out.push_back(std::move(item));
        } while (cur.take(','));
        if (!cur.require_close(']', err)) return false;
    }
    return true;
}

template <typename MapT>
[[nodiscard]] inline bool read_direct_map(JsonCursor& cur, MapT& out, Error& err) {
    if (!cur.open('{', err)) return false;
    out.clear();
    return cur.read_members(err, [&](JsonString token) {
        typename MapT::key_type key;
        if (!decode_direct_string(cur.source(), token, key, err)) return false;
        typename MapT::mapped_type value{};
        if (!read_json_direct_value(cur, value, err)) return false;
        out[std::move(key)] = std::move(value);
        return true;
    });
}

template <typename KeyMap>
[[nodiscard]] VELORI_AINLINE bool match_json_struct_key(
    const JsonSource& source, JsonString key,
    size_t& io_expected_idx, bool& io_ordered, std::string& esc_scratch, int& out_idx, Error& err) {
    const auto raw = source.bytes(key);
    const size_t koff = key.open + 1u;
    const size_t klen = raw.size();
    if (source.first_escape(raw)) [[unlikely]] {
        if (!decode_direct_string(source, key, esc_scratch, err)) return false;
        out_idx = KeyMap::lookup(esc_scratch, false);
        io_ordered = false;
        return true;
    }
    if (io_ordered && io_expected_idx < KeyMap::kFields) {
        const auto& qt = KeyMap::kTable.quoted_tokens[io_expected_idx];
        if (qt.mask != 0 && koff + 8u <= source.input.size()) [[likely]] {
            const uint64_t w = velori::detail::load_u64_le(raw.data());
            if (((w ^ qt.pattern) & qt.mask) == 0) [[likely]] {
                out_idx = static_cast<int>(io_expected_idx++);
                return true;
            }
        }
        io_ordered = false;
    }
    out_idx = (koff + 8u <= source.input.size())
                  ? KeyMap::lookup_json_padded(raw.data(), klen)
                  : KeyMap::lookup(std::string_view(raw.data(), klen), false);
    return true;
}

template <typename StructT>
[[nodiscard]] inline bool read_direct_struct(JsonCursor& cur, StructT& out, Error& err) {
    if (!cur.open('{', err)) return false;
    reflect::for_each_field(out, [](std::string_view, auto& f, auto) {
        auto& uf = serde::detail::unwrap_rename(f);
        if constexpr (reflect::is_vector_v<std::remove_cvref_t<decltype(uf)>>) uf.clear();
    });

    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    size_t expected_idx = 0;
    bool ordered = true;
    std::string unesc_key_scratch;
    return cur.read_members(err, [&](JsonString key) {
        int field = -1;
        if (!match_json_struct_key<KeyMap>(cur.source(), key, expected_idx, ordered, unesc_key_scratch, field, err))
            return false;
        if (field < 0) return skip_json_value(cur, err);
        return reflect::dispatch_field(out, field, [&](auto& fref, auto) {
            return read_json_direct_value(cur, fref, err);
        });
    });
}

template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_json_direct_value(JsonCursor& cur, T& raw_out, Error& err) {
    auto& out = serde::detail::unwrap_rename(raw_out);
    using Clean = std::remove_cvref_t<decltype(out)>;

    if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        return read_json_direct_value(cur, out.get(), err);
    } else if constexpr (reflect::is_optional_v<Clean>) {
        if (cur.peek() == 'n' && cur.scalar() == "null") {
            out.reset();
            cur.advance_scalar();
            return true;
        }
        typename Clean::value_type inner{};
        if (!read_json_direct_value(cur, inner, err)) return false;
        out = std::move(inner);
        return true;
    } else if constexpr (std::same_as<Clean, std::string_view> || std::same_as<Clean, std::string>) {
        if (cur.peek() != '"') [[unlikely]]
            return cur.fail(err, ErrorCode::TypeMismatch, "expected JSON string");
        return decode_direct_string(cur.source(), cur.string_token(), out, err);
    } else if constexpr (std::is_arithmetic_v<Clean>) {
        return read_json_direct_primitive(cur, out, err);
    } else if constexpr (reflect::SequenceContainerLike<Clean>) {
        return read_direct_array(cur, out, err);
    } else if constexpr (reflect::StringMapLike<Clean>) {
        return read_direct_map(cur, out, err);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        return read_direct_struct(cur, out, err);
    } else {
        return cur.fail(err, ErrorCode::TypeMismatch, "unsupported type in direct JSON reader");
    }
}

} // namespace velori::json::detail
