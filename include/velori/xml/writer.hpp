// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/writer.hpp — High-Throughput SIMD XML Writer & Struct Serializer
// ============================================================================

#include "../core/byte_sink.hpp"
#include "../core/document.hpp"
#include "../core/reflect.hpp"
#include "../core/serde.hpp"
#include "../core/simd_scan.hpp"
#include "../core/small_stack.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>

namespace velori::xml {

struct WriteOptions {
    bool pretty = false;
    uint8_t indent_spaces = 2;
    bool xml_declaration = false;
};

namespace detail {

inline void put_xml_escaped(velori::detail::ByteSink& sink, std::string_view s, bool escape_quotes) {
    const char* p = s.data();
    size_t rem = s.size();
    while (rem > 0) {
        const size_t safe = escape_quotes
                                ? simd::find_byte4(p, rem, '&', '<', '>', '"')
                                : simd::find_byte4(p, rem, '&', '<', '>', '&');
        if (safe > 0) {
            sink.put_raw(p, safe);
            p += safe;
            rem -= safe;
            if (rem == 0) return;
        }
        switch (*p++) {
            case '&': sink.put_raw("&amp;", 5);  break;
            case '<': sink.put_raw("&lt;", 4);   break;
            case '>': sink.put_raw("&gt;", 4);   break;
            case '"': sink.put_raw("&quot;", 6); break;
            default: break;
        }
        --rem;
    }
}

struct WriterAccess {
    static void write_node(velori::detail::ByteSink& sink, Node n, const WriteOptions& opts, size_t depth) {
        if (!n) return;
        const NodeKind k = n.kind();
        if (opts.pretty && depth > 0 && (k == NodeKind::Element || k == NodeKind::Comment || k == NodeKind::PI)) {
            sink.put_spaces(depth * opts.indent_spaces);
        }

        switch (k) {
            case NodeKind::Element: {
                const std::string_view tag = n.name();
                sink.put_char('<');
                sink.put_sv(tag);
                if (n.has_attrs()) {
                    for (Attribute a : n.attributes()) {
                        sink.put_char(' ');
                        sink.put_sv(a.name());
                        sink.put_2chars('=', '"');
                        put_xml_escaped(sink, a.value(), true);
                        sink.put_char('"');
                    }
                }
                Node fc = n.first_child();
                if (!fc) {
                    sink.put_2chars('/', '>');
                    if (opts.pretty) sink.put_char('\n');
                    return;
                }
                sink.put_char('>');
                const bool single_inline_text =
                    !fc.next_sibling() && (fc.kind() == NodeKind::Text || fc.kind() == NodeKind::CData);
                if (opts.pretty && !single_inline_text) sink.put_char('\n');

                for (Node c = fc; c; c = c.next_sibling()) {
                    write_node(sink, c, opts, single_inline_text ? 0 : (depth + 1));
                }

                if (opts.pretty && !single_inline_text) sink.put_spaces(depth * opts.indent_spaces);
                sink.put_2chars('<', '/');
                sink.put_sv(tag);
                sink.put_char('>');
                if (opts.pretty) sink.put_char('\n');
                break;
            }
            case NodeKind::Text:
                put_xml_escaped(sink, n.text(), false);
                break;
            case NodeKind::CData:
                sink.put_raw("<![CDATA[", 9);
                sink.put_sv(n.text());
                sink.put_raw("]]>", 3);
                break;
            case NodeKind::Comment:
                sink.put_raw("<!--", 4);
                sink.put_sv(n.text());
                sink.put_raw("-->", 3);
                if (opts.pretty) sink.put_char('\n');
                break;
            case NodeKind::PI:
                sink.put_2chars('<', '?');
                sink.put_sv(n.name());
                if (!n.text().empty()) {
                    sink.put_char(' ');
                    sink.put_sv(n.text());
                }
                sink.put_2chars('?', '>');
                if (opts.pretty) sink.put_char('\n');
                break;
            default: {
                const std::string_view key = n.name().empty() ? std::string_view("item") : n.name();
                sink.put_char('<');
                sink.put_sv(key);
                if (n.is_null()) {
                    sink.put_2chars('/', '>');
                } else if (n.is_container()) {
                    sink.put_char('>');
                    for (Node c = n.first_child(); c; c = c.next_sibling()) {
                        write_node(sink, c, opts, depth + 1);
                    }
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                } else {
                    sink.put_char('>');
                    put_xml_escaped(sink, n.text(), false);
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                }
                if (opts.pretty) sink.put_char('\n');
                break;
            }
        }
    }
};

} // namespace detail

inline void write_escaped_xml(std::string& out, std::string_view s) {
    velori::detail::ByteSink sink(s.size() + 32u);
    detail::put_xml_escaped(sink, s, true);
    out.append(sink.view());
}

[[nodiscard]] inline std::string write_string(const Document& doc, WriteOptions opts = {}) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 128u);
    if (opts.xml_declaration) sink.put_sv("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    for (Node c = doc.virtual_root().first_child(); c; c = c.next_sibling()) {
        detail::WriterAccess::write_node(sink, c, opts, 0);
    }
    return sink.to_string();
}

inline void write_into(const Document& doc, std::string& out, WriteOptions opts = {}) {
    out = write_string(doc, opts);
}

class Writer {
public:
    explicit Writer(size_t reserve_bytes = 1024) : sink_(reserve_bytes) {}

    void open_tag(std::string_view tag) {
        close_pending_open_bracket();
        sink_.put_char('<');
        sink_.put_sv(tag);
        in_open_tag_ = true;
        (void)stack_.push_checked(tag, 4096u);
    }

    template <typename T>
    void attr(std::string_view name, const T& val) {
        if (!in_open_tag_) return;
        sink_.put_char(' ');
        sink_.put_sv(name);
        sink_.put_2chars('=', '"');
        write_scalar_val(val, true);
        sink_.put_char('"');
    }

    template <typename T>
    void text(const T& val) {
        close_pending_open_bracket();
        write_scalar_val(val, false);
    }

    void close_tag() {
        if (stack_.empty()) return;
        const std::string_view tag = stack_.pop();
        if (in_open_tag_) {
            sink_.put_2chars('/', '>');
            in_open_tag_ = false;
        } else {
            sink_.put_2chars('<', '/');
            sink_.put_sv(tag);
            sink_.put_char('>');
        }
    }

    [[nodiscard]] std::string finish() {
        while (!stack_.empty()) close_tag();
        return sink_.to_string();
    }

private:
    void close_pending_open_bracket() {
        if (in_open_tag_) {
            sink_.put_char('>');
            in_open_tag_ = false;
        }
    }

    template <typename T>
    void write_scalar_val(const T& val, bool escape_quotes) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (std::is_same_v<Clean, bool>) {
            sink_.put_bool(val);
        } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
            sink_.put_i64(static_cast<int64_t>(val));
        } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
            sink_.put_u64(static_cast<uint64_t>(val));
        } else if constexpr (std::is_floating_point_v<Clean>) {
            sink_.put_f64(val);
        } else {
            detail::put_xml_escaped(sink_, std::string_view(val), escape_quotes);
        }
    }

    velori::detail::ByteSink sink_;
    velori::detail::SmallStack<std::string_view, 64> stack_;
    bool in_open_tag_ = false;
};

namespace detail {

template <typename T>
void encode_xml_node(Writer& w, std::string_view tag, const T& val);

template <typename F>
void encode_xml_attr_pass(Writer& w, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean>) {
        using Inner = typename Clean::value_type;
        if constexpr (reflect::is_optional_v<Inner>) {
            if (field.get().has_value()) w.attr(fname, *field.get());
        } else {
            w.attr(fname, field.get());
        }
    }
}

template <typename F>
void encode_xml_child_pass(Writer& w, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_attr_v<Clean>) {
        return;
    } else if constexpr (reflect::is_text_v<Clean>) {
        using Inner = typename Clean::value_type;
        if constexpr (reflect::is_optional_v<Inner>) {
            if (field.get().has_value()) w.text(*field.get());
        } else {
            w.text(field.get());
        }
    } else if constexpr (reflect::is_optional_v<Clean>) {
        if (field.has_value()) encode_xml_node(w, fname, *field);
    } else if constexpr (reflect::is_vector_v<Clean>) {
        const std::string_view item_tag = reflect::singularize_plural(fname);
        if (item_tag != fname) {
            w.open_tag(fname);
            for (const auto& item : field) encode_xml_node(w, item_tag, item);
            w.close_tag();
        } else {
            for (const auto& item : field) encode_xml_node(w, fname, item);
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        w.open_tag(fname);
        for (const auto& [k, v] : field) encode_xml_node(w, k, v);
        w.close_tag();
    } else {
        encode_xml_node(w, fname, field);
    }
}

template <typename T>
void encode_xml_node(Writer& w, std::string_view tag, const T& raw_val) {
    const auto& val = serde::detail::unwrap_rename(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;
    if constexpr (reflect::is_vector_v<Clean>) {
        w.open_tag(tag);
        const std::string_view item_tag = reflect::singularize_plural(tag);
        const std::string_view sub_tag = (item_tag != tag) ? item_tag : std::string_view("item");
        for (const auto& item : val) encode_xml_node(w, sub_tag, item);
        w.close_tag();
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        w.open_tag(tag);
        for (const auto& [k, v] : val) encode_xml_node(w, k, v);
        w.close_tag();
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        w.open_tag(tag);
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
            encode_xml_attr_pass(w, fn, f);
        });
        reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
            encode_xml_child_pass(w, fn, f);
        });
        w.close_tag();
    } else {
        w.open_tag(tag);
        w.text(val);
        w.close_tag();
    }
}

} // namespace detail

template <typename T>
[[nodiscard]] std::string to_string(const T& value, std::string_view root_tag = "root", size_t reserve_hint = 1024) {
    Writer w(reserve_hint);
    detail::encode_xml_node(w, root_tag, value);
    return w.finish();
}

} // namespace velori::xml
