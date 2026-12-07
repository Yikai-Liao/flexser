// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "byte_sink.hpp"
#include "dialect.hpp"
#include "document.hpp"
#include "escape.hpp"
#include "facade.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "serde.hpp"
#include "simd_scan.hpp"
#include "staging.hpp"
#include "utf8_dfa.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::detail::cfg {

[[nodiscard]] constexpr bool env_key_char(char c, bool first) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (!first && ((c >= '0' && c <= '9') || c == '.'));
}

[[nodiscard]] inline NodeKind bare_config_kind(std::string_view value) noexcept {
    if (value == "true" || value == "false") return NodeKind::Bool;
    switch (num::classify_relaxed_number(value)) {
        case num::NumLexKind::Int:   return NodeKind::Int;
        case num::NumLexKind::Float: return NodeKind::Float;
        default:                     return NodeKind::String;
    }
}

inline constexpr std::array<uint8_t, 256> kIniSpecialLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (char c : std::string_view(";#=\"'\\\n\r")) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}();

[[nodiscard]] inline bool needs_ini_quotes(std::string_view sv) noexcept {
    if (sv.empty() || static_cast<uint8_t>(sv.front()) <= 0x20u || static_cast<uint8_t>(sv.back()) <= 0x20u)
        return true;
    for (char c : sv) {
        const auto byte = static_cast<uint8_t>(c);
        if (byte < 0x20u || byte == 0x7fu || kIniSpecialLut[byte] != 0u) return true;
    }
    return false;
}

inline void put_escaped_with_7f(ByteSink& sink, std::string_view text, std::string_view del_seq) {
    constexpr char kDel = static_cast<char>(0x7fu);
    sink.put_char('"');
    for (size_t start = 0;;) {
        const auto del = text.find(kDel, start);
        if (del == std::string_view::npos) {
            sink.put_backslash_escaped(text.substr(start));
            break;
        }
        sink.put_backslash_escaped(text.substr(start, del - start));
        sink.put_sv(del_seq);
        start = del + 1u;
    }
    sink.put_char('"');
}

inline void put_toml_quoted(ByteSink& sink, std::string_view text) {
    put_escaped_with_7f(sink, text, "\\u007f");
}

inline void put_toml_key(ByteSink& sink, std::string_view text) {
    if (!text.empty() && std::all_of(text.begin(), text.end(), simd::is_ident_char)) sink.put_sv(text);
    else put_toml_quoted(sink, text);
}

inline void put_raw_seg(ByteSink& sink, std::string_view text) {
    sink.put_sv(text);
}

inline void put_ini_key(ByteSink& sink, std::string_view key) {
    if (needs_ini_quotes(key) || key.find_first_of(":[]") != std::string_view::npos)
        sink.put_double_quoted(key);
    else
        sink.put_sv(key);
}

inline void put_env_key(ByteSink& sink, std::string_view name) {
    if (!name.empty() && env_key_char(name.front(), true) &&
        std::all_of(name.begin() + 1, name.end(), [](char c) { return env_key_char(c, false); }))
        sink.put_sv(name);
    else
        sink.put_double_quoted(name);
}

inline void put_env_string(ByteSink& sink, std::string_view value) {
    if (!needs_ini_quotes(value) && value.find_first_of(" $\t") == std::string_view::npos &&
        bare_config_kind(value) == NodeKind::String) {
        sink.put_sv(value);
        return;
    }
    sink.put_char('"');
    for (char c : value) {
        if (c == '\n') sink.put_sv("\\n");
        else if (c == '"' || c == '\\' || c == '$') sink.put_2chars('\\', c);
        else sink.put_char(c);
    }
    sink.put_char('"');
}

template <typename T>
constexpr bool is_table_like() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean> || reflect::is_optional_v<Clean>)
        return is_table_like<typename Clean::value_type>();
    else
        return reflect::ReflectableAggregate<Clean> || reflect::is_string_map_v<Clean>;
}

template <typename T>
constexpr bool is_array_of_tables() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean>) return is_array_of_tables<typename Clean::value_type>();
    else if constexpr (reflect::is_vector_v<Clean>) return reflect::ReflectableAggregate<typename Clean::value_type>;
    else return false;
}

template <typename T>
void encode_ini_scalar(ByteSink& sink, const T& raw_v, bool is_env = false) {
    sink.put_scalar_or_str<num::FloatStyle::ForceDecimal>(serde::detail::unwrap_all(raw_v), [&](std::string_view sv) {
        if (is_env) put_env_string(sink, sv);
        else if (needs_ini_quotes(sv) || bare_config_kind(sv) != NodeKind::String) put_escaped_with_7f(sink, sv, "\\u007f");
        else sink.put_sv(sv);
    });
}

template <typename T>
void encode_toml_val(ByteSink& sink, const T& raw_v) {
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

struct SectionPath {
    std::array<std::string_view, 32> segs{};
    size_t depth = 0;

    [[nodiscard]] SectionPath child(std::string_view k) const noexcept {
        SectionPath next = *this;
        if (next.depth < next.segs.size()) next.segs[next.depth++] = k;
        return next;
    }

    template <auto PutSegFn>
    void put_header(ByteSink& sink, std::string_view open = "[", std::string_view close = "]\n") const {
        if (sink.size() > 0u) sink.put_char('\n');
        sink.put_sv(open);
        for (size_t i = 0; i < depth; ++i) {
            if (i > 0u) sink.put_char('.');
            PutSegFn(sink, segs[i]);
        }
        sink.put_sv(close);
    }
};

template <bool IsToml, typename T>
void encode_hierarchical_table(ByteSink& sink, const T& raw_obj, const SectionPath& path = {}) {
    constexpr auto kPutHdrSeg = IsToml ? &put_toml_key : &put_raw_seg;
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    auto emit_kv = [&](std::string_view k, const auto& val) {
        if constexpr (IsToml) put_toml_key(sink, k);
        else put_ini_key(sink, k);
        sink.put_raw(" = ", 3);
        if constexpr (IsToml) encode_toml_val(sink, val);
        else encode_ini_scalar(sink, val);
        sink.put_char('\n');
    };
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj)
            if constexpr (!is_table_like<decltype(v)>() && (!IsToml || !is_array_of_tables<decltype(v)>())) emit_kv(k, v);
        if constexpr (IsToml) {
            for (const auto& [k, v] : obj) {
                if constexpr (is_table_like<decltype(v)>()) {
                    const SectionPath sub = path.child(k);
                    sub.put_header<kPutHdrSeg>(sink);
                    encode_hierarchical_table<true>(sink, v, sub);
                }
            }
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (!is_table_like<FC>() && (IsToml ? !is_array_of_tables<FC>() : !reflect::is_vector_v<FC>)) {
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
                const SectionPath sub = path.child(fn);
                auto emit_sub = [&](const auto& target) {
                    sub.put_header<kPutHdrSeg>(sink);
                    encode_hierarchical_table<IsToml>(sink, target, sub);
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) emit_sub(*f);
                } else {
                    emit_sub(f);
                }
            } else if constexpr (IsToml && is_array_of_tables<FC>()) {
                const SectionPath sub = path.child(fn);
                for (const auto& item : f) {
                    sub.put_header<put_toml_key>(sink, "[[", "]]\n");
                    encode_hierarchical_table<true>(sink, item, sub);
                }
            }
        });
    }
}

template <typename T>
void encode_env_obj(ByteSink& sink, const T& raw_obj) {
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    auto emit_kv = [&](std::string_view k, const auto& v) {
        put_env_key(sink, k);
        sink.put_char('=');
        encode_ini_scalar(sink, v, true);
        sink.put_char('\n');
    };
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj) emit_kv(k, v);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (reflect::is_optional_v<FC>) {
                if (f.has_value()) emit_kv(fn, *f);
            } else if constexpr (!is_table_like<FC>() && !reflect::is_vector_v<FC>) {
                emit_kv(fn, f);
            }
        });
    }
}

inline void write_dom_scalar_cfg(ByteSink& sink, Node n) {
    if (!n || n.is_null()) return;
    if (n.kind() == NodeKind::Bool) sink.put_bool(n.as<bool>());
    else if (n.kind() == NodeKind::String) encode_ini_scalar(sink, n.text());
    else sink.put_sv(n.text());
}

inline void write_dom_ini(ByteSink& sink, Node obj, const SectionPath& path = {}) {
    if (path.depth > 0u) path.put_header<put_raw_seg>(sink);
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        put_ini_key(sink, c.name());
        sink.put_raw(" = ", 3);
        write_dom_scalar_cfg(sink, c);
        sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object()) write_dom_ini(sink, c, path.child(c.name()));
    }
}

inline void write_dom_ini_doc(ByteSink& sink, const Document& doc) {
    write_dom_ini(sink, doc.root());
}

template <typename T>
void encode_ini_doc(ByteSink& sink, const T& val) {
    encode_hierarchical_table<false>(sink, val);
}

inline void write_dom_env_doc(ByteSink& sink, const Document& doc) {
    for (Node c = doc.root().first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        put_env_key(sink, c.name());
        sink.put_char('=');
        if (c.is_string()) put_env_string(sink, c.text());
        else write_dom_scalar_cfg(sink, c);
        sink.put_char('\n');
    }
}

} // namespace flexser::detail::cfg

namespace flexser::core {

namespace line_detail {

[[nodiscard]] Result<void> build_ini_staging_tree(
    std::string_view sv, size_t bom_off, CoreStagingTree& tree, bool validate_utf8);
[[nodiscard]] Result<void> parse_ini_dom_compiled(
    Document& doc, std::string_view raw_input, bool validate_utf8);

template <typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool dispatch_coerced_string(
    Sink& vsink, const dsl::StringToken& vtok, bool allow_ext_bool, Error& ve) {
    using VT = typename std::remove_cvref_t<Sink>::target_type;
    if constexpr (std::same_as<VT, bool>) {
        if (const auto b = num::parse_bool(vtok.bytes)) return vsink.on_bool(*b, vtok.offset, ve);
        if (allow_ext_bool) {
            const auto s = vtok.bytes;
            if (s == "yes" || s == "on" || s == "1") return vsink.on_bool(true, vtok.offset, ve);
            if (s == "no" || s == "off" || s == "0" || s.empty()) return vsink.on_bool(false, vtok.offset, ve);
        }
    } else if constexpr (std::is_arithmetic_v<VT> && !std::is_void_v<VT>) {
        return vsink.on_number(dsl::NumberToken{vtok.bytes, vtok.offset, NodeKind::Float}, ve);
    }
    return vsink.on_string(vtok, ve);
}

[[nodiscard]] inline bool check_utf8_bom(
    std::string_view& input, size_t& bom, bool validate_utf8, Error& err) noexcept {
    bom = flexser::detail::strip_utf8_bom(input);
    size_t bad = 0;
    if (validate_utf8 && !utf8::validate(input, &bad)) {
        err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8"};
        return false;
    }
    return true;
}

} // namespace line_detail

template <typename Spec>
struct FlatLineKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view input, Sink& sink, Error& err, bool validate_utf8 = true) {
        size_t bom = 0;
        if (!line_detail::check_utf8_bom(input, bom, validate_utf8, err)) return false;
        return sink.enter_object(0u, bom, [&](auto& obj, Error& oe) {
            return Spec::scan_entries(input, bom, obj, oe);
        }, err);
    }
};

template <typename Spec>
struct SectionKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view input, bool validate_utf8 = true) {
        Error err{};
        if (!TapeBuilder::check_input_size(input.size(), err)) return err;
        size_t bom = 0;
        if (!line_detail::check_utf8_bom(input, bom, validate_utf8, err)) return err;
        TapeBuilder tb(doc, kFormat, input.data(), input.size(), (input.size() / 24u) + 32u);
        auto& scratch = CoreStagingTree::tls_scratch();
        CoreStagingTree tree(input, tb.arena(), scratch, NodeKind::Object);
        auto to_tok = [&](const dsl::StringToken& tok) -> StagingToken {
            if (tok.origin == dsl::StringOrigin::InputBorrowed && !tok.bytes.empty()) {
                return StagingToken{static_cast<uint32_t>(tok.bytes.data() - input.data()),
                                    static_cast<uint32_t>(tok.bytes.size()), false};
            }
            return StagingToken{tree.arena().append(tok.bytes), static_cast<uint32_t>(tok.bytes.size()), true};
        };
        size_t pos = 0;
        uint32_t cur_sec = 0u;
        std::string sbuf, kbuf, vbuf;
        while (pos < input.size()) {
            Spec::skip_trivia(input, pos);
            if (pos >= input.size()) break;
            if (input[pos] == '[') {
                dsl::StringToken stok{};
                if (!Spec::scan_section(input, pos, bom, sbuf, stok, err)) {
                    scratch.trim_if_huge();
                    return err;
                }
                const auto tk = to_tok(stok);
                const auto pr = tree.probe_key(0u, tk);
                cur_sec = pr.child ? pr.child : tree.append_child(0u, tk, NodeKind::Object);
                continue;
            }
            if (cur_sec == 0u) {
                scratch.trim_if_huge();
                return Error{ErrorCode::InvalidSyntax, bom + pos, "key-value outside section"};
            }
            dsl::StringToken ktok{}, vtok{};
            bool bare_bool = false;
            if (!Spec::scan_kv(input, pos, bom, kbuf, vbuf, ktok, vtok, bare_bool, err)) {
                scratch.trim_if_huge();
                return err;
            }
            NodeKind kind = NodeKind::String;
            int64_t iv = 0;
            if (bare_bool || vtok.bytes == "true" || vtok.bytes == "false") kind = NodeKind::Bool;
            else if (num::parse_decimal_i64(vtok.bytes, iv)) kind = NodeKind::Int;
            const auto tk = to_tok(ktok);
            const auto tv = to_tok(vtok);
            const auto pr = tree.probe_key(cur_sec, tk);
            const uint32_t nid = pr.child ? pr.child : tree.append_child(cur_sec, tk, kind);
            auto& node = tree.nodes()[nid];
            node.kind = kind;
            node.value = tv.offset;
            node.value_size = tv.size;
            node.flags = tv.arena ? static_cast<uint8_t>(node.flags | StagingNode::ValueInArena)
                                  : static_cast<uint8_t>(node.flags & ~StagingNode::ValueInArena);
        }
        tree.emit_tape(tb, 0u);
        scratch.trim_if_huge();
        return {};
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view input, Sink& sink, Error& err, bool validate_utf8 = true) {
        size_t bom = 0;
        if (!line_detail::check_utf8_bom(input, bom, validate_utf8, err)) return false;
        return sink.enter_object(0u, bom, [&](auto& root, Error& re) -> bool {
            size_t pos = 0;
            std::string sbuf, kbuf, vbuf;
            auto drain_kvs = [&](auto&& on_kv, Error& se) -> bool {
                while (pos < input.size()) {
                    Spec::skip_trivia(input, pos);
                    if (pos >= input.size() || input[pos] == '[') break;
                    dsl::StringToken ktok{}, vtok{};
                    bool bb = false;
                    if (!Spec::scan_kv(input, pos, bom, kbuf, vbuf, ktok, vtok, bb, se)) return false;
                    if (!on_kv(ktok, vtok, bb, se)) return false;
                }
                return true;
            };
            while (pos < input.size()) {
                Spec::skip_trivia(input, pos);
                if (pos >= input.size()) break;
                if (input[pos] != '[') {
                    re = Error{ErrorCode::InvalidSyntax, bom + pos, "key-value outside section"};
                    return false;
                }
                dsl::StringToken stok{};
                if (!Spec::scan_section(input, pos, bom, sbuf, stok, re)) return false;
                if (!root.on_key(
                        stok,
                        [&](auto& ssink, Error& se) {
                            return ssink.template enter_object<true>(0u, stok.offset, [&](auto& sobj, Error& soe) {
                                return drain_kvs([&](const auto& ktok, const auto& vtok, bool bb, Error& ke) {
                                    return sobj.on_key(ktok, [&](auto& vsink, Error& ve) {
                                        if (bb) return vsink.on_bool(true, ktok.offset, ve);
                                        return line_detail::dispatch_coerced_string(vsink, vtok, true, ve);
                                    }, [](Error&) noexcept { return true; }, ke);
                                }, soe);
                            }, se);
                        },
                        [&](Error& se) {
                            return drain_kvs([](const auto&, const auto&, bool, Error&) { return true; }, se);
                        },
                        re)) return false;
            }
            return true;
        }, err);
    }
};

template <typename Spec>
struct SectionKvEmitter {
    static void write_dom(flexser::detail::ByteSink& s, const Document& doc) {
        for (Node sec = doc.root().first_child(); sec; sec = sec.next_sibling()) {
            Spec::put_section_header(s, sec.name());
            for (Node kv = sec.first_child(); kv; kv = kv.next_sibling()) {
                Spec::put_kv_prefix(s, kv.name());
                if (kv.is_bool() || kv.is_number()) s.put_sv(kv.text());
                else Spec::put_value(s, kv.text());
                s.put_char('\n');
            }
        }
    }

    template <typename SecT>
    static void write_section_fields(flexser::detail::ByteSink& s, const SecT& sec) {
        using Clean = std::remove_cvref_t<SecT>;
        if constexpr (reflect::ReflectableAggregate<Clean>) {
            reflect::for_each_field(sec, [&](std::string_view fn, const auto& f, auto) {
                const auto& uf = serde::detail::unwrap_all(f);
                using FC = std::remove_cvref_t<decltype(uf)>;
                auto emit_one = [&](const auto& lv) {
                    Spec::put_kv_prefix(s, fn);
                    s.put_scalar_or_str(lv, [&](std::string_view sv) { Spec::put_value(s, sv); });
                    s.put_char('\n');
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (uf.has_value()) emit_one(*uf);
                } else {
                    emit_one(uf);
                }
            });
        } else if constexpr (reflect::StringMapLike<Clean>) {
            for (const auto& [k, v] : sec) {
                Spec::put_kv_prefix(s, std::string_view(k));
                Spec::put_value(s, std::string_view(v));
                s.put_char('\n');
            }
        }
    }

    template <typename T>
    static void write_reflected(flexser::detail::ByteSink& sink, const T& val) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (reflect::ReflectableAggregate<Clean>) {
            reflect::for_each_field(val, [&](std::string_view sec_name, const auto& sec_val, auto) {
                Spec::put_section_header(sink, sec_name);
                write_section_fields(sink, serde::detail::unwrap_all(sec_val));
            });
        } else if constexpr (reflect::StringMapLike<Clean>) {
            for (const auto& [sec_name, sec_val] : val) {
                Spec::put_section_header(sink, std::string_view(sec_name));
                write_section_fields(sink, sec_val);
            }
        }
    }
};

template <typename Spec>
struct StanzaKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view input, Sink& sink, Error& err, bool validate_utf8 = true) {
        size_t bom = 0;
        if (!line_detail::check_utf8_bom(input, bom, validate_utf8, err)) return false;
        return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
            const size_t n = input.size();
            size_t pos = 0;
            std::string val_scratch;
            auto is_blank = [](std::string_view ln) noexcept {
                return ln.find_first_not_of(" \t") == std::string_view::npos;
            };
            auto peek_ln = [&](size_t at, std::string_view& out_ln, size_t& next_pos) noexcept -> bool {
                if (at >= n) return false;
                const size_t nl = simd::find_byte_fast(input.data() + at, n - at, '\n');
                std::string_view ln = input.substr(at, nl);
                if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1u);
                next_pos = (at + nl < n) ? (at + nl + 1u) : n;
                out_ln = ln;
                return true;
            };
            while (pos < n) {
                std::string_view ln;
                size_t next_pos = 0;
                const size_t line_off = bom + pos;
                if (!peek_ln(pos, ln, next_pos)) break;
                if ((!ln.empty() && ln[0] == Spec::kCommentChar) || is_blank(ln)) {
                    pos = next_pos;
                    continue;
                }
                if (!arr.next_element([&](auto& esink, Error& ee) {
                        return esink.enter_object(0u, line_off, [&](auto& obj, Error& oe) {
                            while (pos < n) {
                                std::string_view fln;
                                size_t fnext = 0;
                                const size_t foff = bom + pos;
                                if (!peek_ln(pos, fln, fnext)) break;
                                if (!fln.empty() && fln[0] == Spec::kCommentChar) {
                                    pos = fnext;
                                    continue;
                                }
                                if (is_blank(fln)) {
                                    pos = fnext;
                                    break;
                                }
                                if (fln[0] == ' ' || fln[0] == '\t') {
                                    oe = Error{ErrorCode::InvalidSyntax, foff, "orphaned continuation line"};
                                    return false;
                                }
                                pos = fnext;
                                const size_t sep = fln.find(Spec::kSepChar);
                                if (sep == std::string_view::npos || sep == 0u || !Spec::valid_field_name(fln.substr(0, sep))) {
                                    oe = Error{ErrorCode::InvalidSyntax, foff, "invalid stanza field header"};
                                    return false;
                                }
                                const std::string_view fname = fln.substr(0, sep);
                                const std::string_view fval = num::trim_ascii(fln.substr(sep + 1u));
                                const size_t voff = fval.empty()
                                    ? (foff + sep + 1u)
                                    : (bom + static_cast<size_t>(fval.data() - input.data()));
                                bool folded = false;
                                while (pos < n) {
                                    std::string_view cln;
                                    size_t cnext = 0;
                                    if (!peek_ln(pos, cln, cnext)) break;
                                    if (!cln.empty() && cln[0] == Spec::kCommentChar) {
                                        pos = cnext;
                                        continue;
                                    }
                                    if (cln.empty() || is_blank(cln) || (cln[0] != ' ' && cln[0] != '\t')) break;
                                    if (!folded) {
                                        val_scratch.assign(fval);
                                        folded = true;
                                    }
                                    val_scratch.push_back('\n');
                                    val_scratch.append(cln);
                                    pos = cnext;
                                }
                                const dsl::StringToken ktok{fname, dsl::StringOrigin::InputBorrowed, foff};
                                const dsl::StringToken vtok = folded
                                    ? dsl::StringToken{val_scratch, dsl::StringOrigin::ScratchUnescaped, voff}
                                    : dsl::StringToken{fval, dsl::StringOrigin::InputBorrowed, voff};
                                if (!obj.on_key(ktok, [&](auto& vsink, Error& ve) {
                                        return line_detail::dispatch_coerced_string(vsink, vtok, false, ve);
                                    }, [](Error&) noexcept { return true; }, oe)) return false;
                            }
                            return true;
                        }, ee);
                    }, ae)) return false;
            }
            return true;
        }, err);
    }
};

template <typename Spec>
struct StanzaKvEmitter {
    static void put_folded(flexser::detail::ByteSink& s, std::string_view v) {
        if (!v.empty() && v[0] != '\n') s.put_char(' ');
        for (size_t p = 0; p < v.size();) {
            const size_t nl = v.find('\n', p);
            if (nl == std::string_view::npos) {
                s.put_sv(v.substr(p));
                break;
            }
            s.put_sv(v.substr(p, nl - p));
            s.put_char('\n');
            p = nl + 1u;
            if (p < v.size() && v[p] != ' ' && v[p] != '\t') s.put_char(' ');
        }
        s.put_char('\n');
    }

    static void write_stanza_dom(flexser::detail::ByteSink& s, Node stanza) {
        for (Node f = stanza.first_child(); f; f = f.next_sibling()) {
            s.put_sv(f.name());
            s.put_char(Spec::kSepChar);
            put_folded(s, f.text());
        }
    }

    static void write_dom(flexser::detail::ByteSink& s, const Document& doc) {
        const Node root = doc.root();
        if (root.is_object()) {
            write_stanza_dom(s, root);
            return;
        }
        bool first = true;
        for (Node st = root.first_child(); st; st = st.next_sibling()) {
            if (!first) s.put_char('\n');
            first = false;
            write_stanza_dom(s, st);
        }
    }

    template <reflect::ReflectableAggregate StanzaT>
    static void write_reflected_stanza(flexser::detail::ByteSink& s, const StanzaT& st) {
        reflect::for_each_field(st, [&](std::string_view fn, const auto& f, auto) {
            const auto& uf = serde::detail::unwrap_all(f);
            using Clean = std::remove_cvref_t<decltype(uf)>;
            auto emit_one = [&](const auto& lv) {
                s.put_sv(fn);
                s.put_char(Spec::kSepChar);
                if constexpr (std::is_convertible_v<std::remove_cvref_t<decltype(lv)>, std::string_view>) {
                    put_folded(s, std::string_view(lv));
                } else {
                    s.put_char(' ');
                    s.put_scalar_or_str(lv, [](std::string_view) {});
                    s.put_char('\n');
                }
            };
            if constexpr (reflect::is_optional_v<Clean>) {
                if (uf.has_value()) emit_one(*uf);
            } else {
                emit_one(uf);
            }
        });
    }

    template <typename T>
    static void write_reflected(flexser::detail::ByteSink& sink, const T& val) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (reflect::ReflectableAggregate<Clean>) {
            write_reflected_stanza(sink, val);
        } else if constexpr (reflect::SequenceContainerLike<Clean>) {
            bool first = true;
            for (const auto& item : val) {
                if (!first) sink.put_char('\n');
                first = false;
                write_reflected_stanza(sink, item);
            }
        }
    }
};

struct IniSectionDialect {
    static constexpr Format kFormat = Format::Ini;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return line_detail::parse_ini_dom_compiled(doc, raw_input, validate_utf8);
    }

    template <typename Fn>
    [[nodiscard]] static Result<void> with_staging(std::string_view sv, bool validate_utf8, Fn&& fn) {
        Error sz{};
        if (!TapeBuilder::check_input_size(sv.size(), sz)) return sz;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        StringArena sa;
        auto& scratch = CoreStagingTree::tls_scratch();
        CoreStagingTree tree(sv, sa, scratch, NodeKind::Object);
        auto r = line_detail::build_ini_staging_tree(sv, bom, tree, validate_utf8);
        if (r) r = fn(tree, bom);
        scratch.trim_if_huge();
        return r;
    }

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return with_staging(raw_input, validate_utf8, [](CoreStagingTree&, size_t) -> Result<void> { return {}; });
    }

    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        return with_staging(raw_input, validate_utf8, [&](CoreStagingTree& tree, size_t bom) {
            return decode_staging_tree(tree, out, bom, forbid_views);
        });
    }
};

} // namespace flexser::core
