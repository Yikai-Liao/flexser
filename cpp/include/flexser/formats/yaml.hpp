// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include <flexser/core/block_engine.hpp>
#include <flexser/core/facade.hpp>
#include <flexser/core/line_engine.hpp>
#include <flexser/core/shape_cache.hpp>
#include <flexser/core/staging.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::yaml {
namespace detail {

[[nodiscard]] NodeKind classify_yaml_core_scalar(std::string_view s) noexcept;
[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup);
[[nodiscard]] Document& tls_yaml_doc() noexcept;
[[nodiscard]] bool check_yaml_utf8(std::string_view sv, size_t bom, Error& err) noexcept;

[[nodiscard]] FLEXSER_AINLINE bool is_yaml_plain_strictly_string(const char* s0, uint32_t len) noexcept {
    if (len == 0u) [[unlikely]] return false;
    const uint8_t c0 = static_cast<uint8_t>(*s0), lo = c0 | 0x20u;
    if (static_cast<uint8_t>(lo - 'a') < 26u) [[likely]]
        return (len != 4u && len != 5u) || (lo != 'n' && lo != 't' && lo != 'f') ||
               classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
    if (static_cast<uint8_t>(c0 - '0') > 9u && c0 != '+' && c0 != '-' && c0 != '.' && c0 != '~') return true;
    return classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
}

inline constexpr core::PlainScalarSpec kYamlPlainSpec{true, 0u, &is_yaml_plain_strictly_string};

template <typename T>
[[nodiscard]] bool try_drain_root_seq_map(
    std::string_view raw_input, bool forbid_views, bool validate_utf8, T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        const auto win = dsl::SafeInputWindow<core::SAFE_SHAPE_READ_MARGIN>::from_raw(raw_input);
        if (!win.has_safe_zone()) return false;
        const std::string_view sv = win.view();
        const size_t bom = win.bom;
        const char* const base = win.base;
        const char* const end = win.end;
        const char* const safe_end = win.safe_end;
        const char* p = base;
        if ((static_cast<uint8_t>((*p | 0x20) - 'a') > 25u) && *p != '_') return false;
        while (p < safe_end && core::kIdentByteLut[static_cast<uint8_t>(*p)]) ++p;
        if (p + 2 >= safe_end || p[0] != ':' || p[1] != '\n') return false;
        const std::string_view key_sv(base, static_cast<size_t>(p - base));
        p += 2u;
        const char* const item_ls = p;
        while (p < safe_end && *p == ' ') ++p;
        const int seq_indent = static_cast<int>(p - item_ls);
        if (seq_indent < 0 || seq_indent > 22 || p + 2 >= safe_end || p[0] != '-' || p[1] != ' ') return false;

        bool saw_non_ascii = false, finished = false;
        dialect::DirectSink<T> sink(out, forbid_views);
        const dialect::StringToken ktok{key_sv, dialect::StringOrigin::InputBorrowed, bom};
        const bool ok = sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error& re) {
            return root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                return sub_sink.template enter_array<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& arr, Error&) {
                    char next_lead[28];
                    next_lead[0] = '\n';
                    std::memset(next_lead + 1, ' ', static_cast<size_t>(seq_indent + 2));
                    char cont_lead[28];
                    cont_lead[0] = '\n';
                    std::memset(cont_lead + 1, ' ', static_cast<size_t>(seq_indent));
                    cont_lead[seq_indent + 1] = '-';
                    cont_lead[seq_indent + 2] = ' ';
                    const auto cont_len = static_cast<size_t>(seq_indent + 3);
                    core::LinePrefixCont cont{};
                    cont.init(cont_lead, cont_len, static_cast<size_t>(seq_indent + 1));
                    finished = core::try_drain_shaped_struct_seq<kYamlPlainSpec>(
                        p, safe_end, saw_non_ascii, "- ", ": ",
                        std::string_view(next_lead, cont_len), arr,
                        [&](const char*& q, const char* lim) noexcept -> core::ShapedSeqStep {
                            if (cont.try_consume(q, lim)) [[likely]] return core::ShapedSeqStep::Continue;
                            if (q >= lim || *q != '\n') return core::ShapedSeqStep::Stop;
                            const char* const nl = q + 1u;
                            if (nl == lim) { q = nl; return core::ShapedSeqStep::FinishedContainer; }
                            const char* sp_p = nl;
                            while (sp_p < lim && *sp_p == ' ') ++sp_p;
                            if (static_cast<int>(sp_p - nl) == seq_indent && sp_p + 1 < lim && sp_p[0] == '-' && sp_p[1] == ' ') {
                                q = sp_p;
                                return core::ShapedSeqStep::Continue;
                            }
                            return core::ShapedSeqStep::Stop;
                        }, end);
                    return true;
                }, se);
            }, [](Error&) noexcept { return true; }, re);
        }, err);
        if (!ok || !finished || p != end) return false;
        if (validate_utf8 && saw_non_ascii && !check_yaml_utf8(sv, bom, err)) { hard_err = true; return false; }
        return true;
    }
    return false;
}

[[nodiscard]] inline bool needs_yaml_quotes(std::string_view text) noexcept {
    if (text.empty() || text == "<<" || text == "null" || text == "Null" || text == "NULL" ||
        text == "true" || text == "True" || text == "TRUE" ||
        text == "false" || text == "False" || text == "FALSE") return true;
    if (static_cast<uint8_t>(text.front()) <= 0x20 || static_cast<uint8_t>(text.back()) <= 0x20 ||
        std::string_view(R"yaml(!&*{}[],#|>@`%:"'?-+~.0123456789)yaml").find(text.front()) != std::string_view::npos)
        return true;
    for (char c : text) {
        const auto b = static_cast<uint8_t>(c);
        if (b < 0x20 || b == 0x7f || c == ':' || c == '#' || c == '"' || c == '\'' || c == '\n' || c == '\r') return true;
    }
    return false;
}

inline void put_yaml_scalar(flexser::detail::ByteSink& sink, std::string_view text) {
    if (!needs_yaml_quotes(text)) { sink.put_sv(text); return; }
    flexser::detail::cfg::put_escaped_with_7f(sink, text, "\\x7f");
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent);

template <typename F>
void emit_yaml_kv(flexser::detail::ByteSink& sink, std::string_view fname, const F& raw_f, size_t indent, bool& first_in_seq, bool in_seq) {
    const auto& f = serde::detail::unwrap_all(raw_f);
    using FC = std::remove_cvref_t<decltype(f)>;
    if constexpr (reflect::is_optional_v<FC>) {
        if (f.has_value()) { emit_yaml_kv(sink, fname, *f, indent, first_in_seq, in_seq); return; }
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        put_yaml_scalar(sink, fname);
        sink.put_raw(": null\n", 7);
    } else {
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        put_yaml_scalar(sink, fname);
        if constexpr (reflect::ReflectableAggregate<FC> || reflect::is_string_map_v<FC>) {
            sink.put_2chars(':', '\n'); encode_yaml_value(sink, f, indent + 2u);
        } else if constexpr (reflect::is_vector_v<FC>) {
            if (f.empty()) sink.put_raw(": []\n", 5);
            else { sink.put_2chars(':', '\n'); encode_yaml_value(sink, f, indent + 2u); }
        } else {
            sink.put_2chars(':', ' '); encode_yaml_value(sink, f, indent); sink.put_char('\n');
        }
    }
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (reflect::is_optional_v<Clean>) {
        if (v.has_value()) encode_yaml_value(sink, *v, indent);
        else sink.put_raw("null", 4);
    } else if constexpr (std::is_floating_point_v<Clean>) {
        if (std::isnan(v)) sink.put_sv(".nan");
        else if (std::isinf(v)) sink.put_sv(v < 0 ? "-.inf" : ".inf");
        else sink.put_f64(v);
    } else if constexpr (std::is_arithmetic_v<Clean> || std::is_convertible_v<Clean, std::string_view>) {
        sink.put_scalar_or_str(v, [&](std::string_view sv) { put_yaml_scalar(sink, sv); });
    } else if constexpr (reflect::is_vector_v<Clean>) {
        if (v.empty()) { sink.put_sv("[]"); return; }
        using ElemT = typename Clean::value_type;
        for (const auto& item : v) {
            sink.put_spaces(indent);
            sink.put_2chars('-', ' ');
            if constexpr (reflect::ReflectableAggregate<ElemT>) {
                bool first = true;
                reflect::for_each_field(item, [&](std::string_view fn, const auto& f, auto) {
                    emit_yaml_kv(sink, fn, f, indent + 2u, first, true);
                });
            } else if constexpr (reflect::is_vector_v<ElemT> || reflect::is_string_map_v<ElemT>) {
                sink.put_char('\n'); encode_yaml_value(sink, item, indent + 2u);
            } else {
                encode_yaml_value(sink, static_cast<const ElemT&>(item), indent + 2u); sink.put_char('\n');
            }
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, val] : v) { bool first = false; emit_yaml_kv(sink, k, val, indent, first, false); }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(v, [&](std::string_view fn, const auto& f, auto) {
            bool first = false;
            emit_yaml_kv(sink, fn, f, indent, first, false);
        });
    }
}

} // namespace detail

struct YamlDialect {
    static constexpr Format kFormat = Format::Yaml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return parse_dom_compiled(detail::tls_yaml_doc(), raw_input, validate_utf8);
    }
    [[nodiscard]] static Result<void> parse_dom_compiled(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        auto& scratch = core::CoreStagingTree::tls_scratch();
        auto res = detail::parse_into_scratch(doc, raw_input, validate_utf8, scratch.fast_dedup);
        scratch.trim_if_huge();
        return res;
    }
    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        Error err{}; bool hard_err = false;
        if (detail::try_drain_root_seq_map(raw_input, forbid_views, validate_utf8, out, hard_err, err)) return {};
        if (hard_err) return err;
        Document& doc = detail::tls_yaml_doc();
        if (auto pres = parse_dom_compiled(doc, raw_input, validate_utf8); !pres) return pres.error();
        serde::detail::NodeValueCursor cur(doc.root());
        serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : raw_input};
        if (!serde::detail::decode_cursor(cur, out, life, err)) return err;
        return {};
    }
};

namespace detail {
void write_dom_yaml_doc(flexser::detail::ByteSink& sink, const Document& doc);
template <typename T>
void encode_yaml_doc(flexser::detail::ByteSink& sink, const T& val) {
    encode_yaml_value(sink, val, 0u);
}
} // namespace detail

FLEXSER_DEFINE_DIALECT_API_OPTS(YamlDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(detail::write_dom_yaml_doc, detail::encode_yaml_doc)

} // namespace flexser::yaml
