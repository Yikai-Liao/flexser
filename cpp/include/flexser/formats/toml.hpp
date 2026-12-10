// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include <flexser/core/block_engine.hpp>
#include <flexser/core/facade.hpp>
#include <flexser/core/line_engine.hpp>
#include <flexser/core/shape_cache.hpp>
#include <flexser/core/staging.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::toml {

namespace detail {

[[nodiscard]] Result<void> validate_toml(std::string_view raw_input, bool validate_utf8);
[[nodiscard]] Result<void> parse_toml_staging(
    std::string_view sv, size_t bom, bool validate_utf8, core::CoreStagingTree& tree);
[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);
[[nodiscard]] bool check_toml_utf8(std::string_view sv, size_t bom, Error& err) noexcept;
void write_dom_toml(flexser::detail::ByteSink& sink, Node obj, std::string prefix);

inline void write_dom_toml_doc(flexser::detail::ByteSink& sink, const Document& doc) {
    write_dom_toml(sink, doc.root(), "");
}

inline void put_toml_quoted(flexser::detail::ByteSink& sink, std::string_view text) {
    flexser::detail::cfg::put_escaped_with_7f(sink, text, "\\u007f");
}

[[nodiscard]] inline std::string toml_key(std::string_view text) {
    if (!text.empty() && std::all_of(text.begin(), text.end(), simd::is_ident_char))
        return std::string(text);
    flexser::detail::ByteSink sink(128u);
    put_toml_quoted(sink, text);
    return sink.to_string();
}

template <typename T>
constexpr bool is_array_of_tables() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean>) return is_array_of_tables<typename Clean::value_type>();
    else if constexpr (reflect::is_vector_v<Clean>) return reflect::ReflectableAggregate<typename Clean::value_type>;
    else return false;
}

template <typename T>
void encode_toml_val(flexser::detail::ByteSink& sink, const T& raw_v) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_floating_point_v<Clean>) {
        sink.put_f64<num::FloatStyle::ForceDecimal, num::NonFiniteStyle::LowerInfNan>(v);
    } else if constexpr (reflect::is_vector_v<Clean>) {
        sink.put_char('[');
        bool first = true;
        for (const auto& item : v) {
            if (!first) sink.put_2chars(',', ' ');
            first = false;
            encode_toml_val(sink, item);
        }
        sink.put_char(']');
    } else {
        sink.put_scalar_or_str(v, [&](std::string_view sv) { put_toml_quoted(sink, sv); });
    }
}

template <typename T>
void encode_toml_table(flexser::detail::ByteSink& sink, const T& raw_obj, std::string_view prefix) {
    using flexser::detail::cfg::is_table_like;
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    auto emit_kv = [&](std::string_view k, const auto& val) {
        sink.put_sv(toml_key(k));
        sink.put_raw(" = ", 3);
        encode_toml_val(sink, val);
        sink.put_char('\n');
    };
    auto sub_path = [&](std::string_view k) {
        const std::string tk = toml_key(k);
        return prefix.empty() ? tk : (std::string(prefix) + "." + tk);
    };
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj)
            if constexpr (!is_table_like<decltype(v)>() && !is_array_of_tables<decltype(v)>()) emit_kv(k, v);
        for (const auto& [k, v] : obj) {
            if constexpr (is_table_like<decltype(v)>()) {
                const std::string sub = sub_path(k);
                flexser::detail::cfg::put_section_line(sink, sub);
                encode_toml_table(sink, v, sub);
            }
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (!is_table_like<FC>() && !is_array_of_tables<FC>()) {
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) emit_kv(fn, *f);
                } else {
                    emit_kv(fn, f);
                }
            }
        });
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_rename(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (is_table_like<FC>()) {
                const std::string sub = sub_path(fn);
                auto emit_sub = [&](const auto& target) {
                    flexser::detail::cfg::put_section_line(sink, sub);
                    encode_toml_table(sink, target, sub);
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) emit_sub(*f);
                } else {
                    emit_sub(f);
                }
            } else if constexpr (is_array_of_tables<FC>()) {
                const std::string sub = sub_path(fn);
                for (const auto& item : f) {
                    if (sink.size() > 0u) sink.put_char('\n');
                    sink.put_raw("[[", 2);
                    sink.put_sv(sub);
                    sink.put_raw("]]\n", 3);
                    encode_toml_table(sink, item, sub);
                }
            }
        });
    }
}

template <typename T>
void encode_toml_doc(flexser::detail::ByteSink& sink, const T& val) {
    encode_toml_table(sink, val, "");
}

template <typename T>
[[nodiscard]] bool try_drain_root_table_map(
    std::string_view sv, size_t bom, bool forbid_views, bool validate_utf8,
    T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        const auto win = dsl::SafeInputWindow<core::SAFE_SHAPE_READ_MARGIN>::from_stripped(sv, bom);
        const char* const base = win.base;
        const char* const end = win.end;
        const char* const safe_end = win.safe_end;
        bool saw_non_ascii = false;
        const char* p = core::skip_toml_blank_and_comments(base, end, saw_non_ascii);
        if (p + 5 >= end || p[0] != '[' || p[1] == '[') return false;
        const char* const s0_start = p + 1u;
        const char* q = s0_start;
        while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
        if (q == s0_start || *q != '.' || static_cast<size_t>(q - s0_start) > 24u) return false;
        const std::string_view s0(s0_start, static_cast<size_t>(q - s0_start));
        const char* const s1_start = ++q;
        while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
        if (q == s1_start || q >= end || *q != ']') return false;
        ++q;
        if (q >= end || !core::consume_toml_line_end(q, end, saw_non_ascii)) return false;

        bool matched_map = false;
        dialect::DirectSink<T> sink(out, forbid_views);
        const size_t hdr_off = bom + static_cast<size_t>(p - base);
        const dialect::StringToken ktok{s0, dialect::StringOrigin::InputBorrowed, hdr_off + 1u};
        const bool ok = sink.template enter_object<false>(0u, hdr_off, [&](auto& root_obj, Error& re) {
            return root_obj.on_key(
                ktok,
                [&](auto& sub_sink, Error& se) -> bool {
                    using SubTarget = std::remove_cvref_t<typename std::remove_cvref_t<decltype(sub_sink)>::target_type>;
                    if constexpr (!std::is_void_v<SubTarget> && reflect::StringMapLike<SubTarget>) {
                        matched_map = true;
                        char prefix_buf[32];
                        prefix_buf[0] = '[';
                        std::memcpy(prefix_buf + 1u, s0.data(), s0.size());
                        prefix_buf[1u + s0.size()] = '.';
                        const std::string_view hprefix(prefix_buf, s0.size() + 2u);
                        return sub_sink.template enter_object<false>(0u, hdr_off, [&](auto& map_scope, Error& me) {
                            return core::try_drain_keyed_struct_map(
                                p, safe_end, end, saw_non_ascii, hprefix, " = ", bom, base, map_scope, me);
                        }, se);
                    }
                    return true;
                },
                [](Error&) noexcept { return true; },
                re);
        }, err);
        if (!ok) {
            hard_err = true;
            return false;
        }
        if (!matched_map || p != end) return false;
        if (validate_utf8 && saw_non_ascii && !check_toml_utf8(sv, bom, err)) {
            hard_err = true;
            return false;
        }
        return true;
    }
    return false;
}

} // namespace detail

struct TomlDialect {
    static constexpr Format kFormat = Format::Toml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return detail::validate_toml(raw_input, validate_utf8);
    }

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return detail::parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
    }

    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        Error err{};
        if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
        std::string_view sv = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        bool hard_err = false;
        if (detail::try_drain_root_table_map(sv, bom, forbid_views, validate_utf8, out, hard_err, err)) return {};
        if (hard_err) return err;
        StringArena arena{};
        auto& scratch = core::CoreStagingTree::tls_scratch();
        core::CoreStagingTree tree(sv, arena, scratch, NodeKind::Object, 2u);
        auto res = detail::parse_toml_staging(sv, bom, validate_utf8, tree);
        if (res) res = core::decode_staging_tree(tree, out, bom, forbid_views);
        scratch.trim_if_huge();
        return res;
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(TomlDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(detail::write_dom_toml_doc, detail::encode_toml_doc)

} // namespace flexser::toml
