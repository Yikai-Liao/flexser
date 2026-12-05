// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml.hpp — Thin Public YAML 1.2.2 Header + Zero-Tape Direct Fast Path
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"
#include "../core/serde.hpp"
#include "../core/staging.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <bit>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::yaml {

namespace detail {

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup);

[[nodiscard]] VELORI_AINLINE bool parse_fast_yaml_i64(std::string_view v, int64_t& out) noexcept {
    if (v.empty() || v.size() > 18u) return false;
    size_t i = 0;
    bool neg = false;
    if (v[0] == '-' || v[0] == '+') {
        neg = (v[0] == '-');
        i = 1u;
        if (i == v.size()) return false;
    }
    if (v.size() - i > 1u && v[i] == '0') return false;
    uint64_t acc = 0;
    for (; i < v.size(); ++i) {
        const uint8_t d = static_cast<uint8_t>(v[i] - '0');
        if (d > 9u) return false;
        acc = acc * 10ULL + d;
    }
    out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
    return true;
}

// Single-pass 32B SWAR colon splitter: extracts `key` and `val` and guarantees `val` has NO `:` when returns true!
[[nodiscard]] VELORI_AINLINE bool split_single_colon_kv(
    std::string_view content, std::string_view& out_k, std::string_view& out_v) noexcept {
    const size_t n = content.size();
    if (n <= 32u) [[likely]] {
        constexpr uint64_t kOne = 0x0101010101010101ULL;
        constexpr uint64_t kHi  = 0x8080808080808080ULL;
        constexpr uint64_t kCol = kOne * uint8_t(':');
        uint32_t mask = 0;
        size_t off = 0;
        for (; off + 8u <= n; off += 8u) {
            uint64_t w = 0;
            std::memcpy(&w, content.data() + off, 8u);
            const uint64_t x = w ^ kCol;
            uint64_t m = (x - kOne) & ~x & kHi;
            while (m != 0ULL) {
                const uint32_t bit = static_cast<uint32_t>(off) + static_cast<uint32_t>(std::countr_zero(m) >> 3);
                mask |= (1u << bit);
                m &= (m - 1ULL);
            }
        }
        for (; off < n; ++off) {
            if (content[off] == ':') mask |= (1u << off);
        }
        if (!std::has_single_bit(mask)) [[unlikely]] return false;
        const size_t mc = static_cast<size_t>(std::countr_zero(mask));
        if (mc == 0u || (mc + 1u < n && content[mc + 1u] != ' ')) [[unlikely]] return false;
        if (content[mc - 1u] != ' ') [[likely]] {
            out_k = content.substr(0, mc);
        } else {
            out_k = num::trim_ascii(content.substr(0, mc));
        }
        if (mc + 2u < n && content[mc + 2u] != ' ') [[likely]] {
            out_v = content.substr(mc + 2u);
        } else if (mc + 1u >= n) {
            out_v = std::string_view{};
        } else {
            out_v = num::trim_ascii(content.substr(mc + 1u));
        }
        return true;
    }
    const size_t mc = simd::find_byte_fast(content.data(), n, ':');
    if (mc == n || mc == 0u || (mc + 1u < n && content[mc + 1u] != ' ')) return false;
    out_k = num::trim_ascii(content.substr(0, mc));
    out_v = num::trim_ascii(content.substr(mc + 1u));
    if (!out_v.empty() && out_v.front() != '"' && out_v.front() != '\'') {
        const size_t vc = simd::find_byte_fast(out_v.data(), out_v.size(), ':');
        if (vc != out_v.size() && (vc + 1u == out_v.size() || out_v[vc + 1u] == ' ')) return false;
    }
    return true;
}

template <bool ColonAlreadyVerified = false, typename Sink>
[[nodiscard]] VELORI_AINLINE bool try_parse_yaml_scalar_fast(
    std::string_view v, size_t voff, Sink& sink, Error& err) {
    using Target = typename Sink::target_type;

    if constexpr (std::same_as<Target, std::string_view> || std::same_as<Target, std::string>) {
        if (v.empty() || v == "~") return false;
        const char c0 = v.front();
        if (c0 == '"' || c0 == '\'') {
            if (v.size() < 2u || v.back() != c0) return false;
            const std::string_view body = v.substr(1u, v.size() - 2u);
            if (simd::find_byte_fast(body.data(), body.size(), c0) != body.size()) [[unlikely]] return false;
            return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, voff + 1u}, err);
        }
        if (v.size() <= 5u) [[unlikely]] {
            if (v == "null" || v == "Null" || v == "NULL" ||
                v == "true" || v == "True" || v == "TRUE" ||
                v == "false" || v == "False" || v == "FALSE" ||
                v == ".inf" || v == ".Inf" || v == ".INF" ||
                v == "-.inf" || v == "-.Inf" || v == "-.INF" ||
                v == ".nan" || v == ".NaN" || v == ".NAN") {
                return false;
            }
        }
        if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-' || c0 == '+') [[unlikely]] {
            int64_t dummy = 0;
            if (parse_fast_yaml_i64(v, dummy) || num::classify_relaxed_number(v) != num::NumLexKind::Invalid) {
                return false;
            }
        }
        if (c0 == '!' || c0 == '@' || c0 == '`' || c0 == '%' || c0 == '?') [[unlikely]] return false;
        if constexpr (!ColonAlreadyVerified) {
            const size_t col = simd::find_byte_fast(v.data(), v.size(), ':');
            if (col != v.size() && (col + 1u == v.size() || v[col + 1u] == ' ')) [[unlikely]] return false;
        }
        return sink.on_string(dialect::StringToken{v, dialect::StringOrigin::InputBorrowed, voff}, err);
    } else if constexpr (std::same_as<Target, bool>) {
        if (v.size() == 4u &&
            (velori::detail::load_u32_le(v.data()) == velori::detail::load_u32_le("true") ||
             v == "True" || v == "TRUE")) [[likely]] {
            return sink.on_bool(true, voff, err);
        }
        if (v.size() == 5u && (v == "false" || v == "False" || v == "FALSE")) {
            return sink.on_bool(false, voff, err);
        }
        return false;
    } else if constexpr (std::is_integral_v<Target> && !std::is_void_v<Target>) {
        int64_t iv = 0;
        if (parse_fast_yaml_i64(v, iv)) [[likely]] return sink.on_i64(iv, voff, err);
        if (v.size() > 2u && v[0] == '0' && (v[1] == 'x' || v[1] == 'o')) {
            if (const auto piv = num::parse_i64(v)) return sink.on_i64(*piv, voff, err);
            if (const auto puv = num::parse_u64(v)) return sink.on_u64(*puv, voff, err);
        }
        return false;
    } else {
        if (v.empty() || v == "~" || v == "null" || v == "Null" || v == "NULL") {
            return sink.on_null(voff, err);
        }
        if (v.front() == '"' || v.front() == '\'') {
            const char q = v.front();
            if (v.size() < 2u || v.back() != q) return false;
            const std::string_view body = v.substr(1u, v.size() - 2u);
            if (simd::find_byte_fast(body.data(), body.size(), q) != body.size()) return false;
            return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, voff + 1u}, err);
        }
        if (v == "true" || v == "True" || v == "TRUE")   return sink.on_bool(true, voff, err);
        if (v == "false" || v == "False" || v == "FALSE") return sink.on_bool(false, voff, err);
        if (v == ".inf" || v == ".Inf" || v == ".INF")   return sink.on_f64(std::numeric_limits<double>::infinity(), voff, err);
        if (v == "-.inf" || v == "-.Inf" || v == "-.INF") return sink.on_f64(-std::numeric_limits<double>::infinity(), voff, err);
        if (v == ".nan" || v == ".NaN" || v == ".NAN")   return sink.on_f64(std::numeric_limits<double>::quiet_NaN(), voff, err);

        const char c0 = v.front();
        if ((static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-' || c0 == '+') && v.find('_') == std::string_view::npos) {
            int64_t fiv = 0;
            if (parse_fast_yaml_i64(v, fiv)) return sink.on_i64(fiv, voff, err);
            if (num::classify_strict_decimal(v.data(), v.size()) == num::NumLexKind::Int) {
                if (const auto iv = num::parse_i64(v)) return sink.on_i64(*iv, voff, err);
                if (const auto uv = num::parse_u64(v)) return sink.on_u64(*uv, voff, err);
            }
            if (num::classify_relaxed_number(v) == num::NumLexKind::Float) {
                if (const auto dv = num::parse_f64(v)) return sink.on_f64(*dv, voff, err);
            }
        }
        if (c0 == '!' || c0 == '@' || c0 == '`' || c0 == '%' || c0 == '?' || c0 == ',') return false;
        if constexpr (!ColonAlreadyVerified) {
            const size_t col = simd::find_byte_fast(v.data(), v.size(), ':');
            if (col != v.size() && (col + 1u == v.size() || v[col + 1u] == ' ')) return false;
        }
        return sink.on_string(dialect::StringToken{v, dialect::StringOrigin::InputBorrowed, voff}, err);
    }
}

struct YamlLine {
    size_t indent = 0;
    std::string_view content{};
    size_t byte_off = 0;
};

[[nodiscard]] VELORI_AINLINE bool next_yaml_line(
    std::string_view sv, size_t& pos, bool has_comments, bool has_quotes, YamlLine& out) noexcept {
    while (pos < sv.size()) {
        const size_t ls = pos;
        const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
        std::string_view line = sv.substr(pos, rel);
        pos = (ls + rel < sv.size()) ? (ls + rel + 1u) : sv.size();

        if (has_comments) [[unlikely]] {
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
            if (!has_quotes) {
                for (size_t i = 0; i < line.size(); ++i) {
                    if (line[i] == '#' && (i == 0u || line[i - 1u] == ' ')) {
                        line = line.substr(0, i);
                        break;
                    }
                }
            } else {
                char q = 0;
                for (size_t i = 0; i < line.size(); ++i) {
                    if (q) { if (line[i] == q) q = 0; }
                    else if (line[i] == '"' || line[i] == '\'') q = line[i];
                    else if (line[i] == '#' && (i == 0u || line[i - 1u] == ' ')) {
                        line = line.substr(0, i);
                        break;
                    }
                }
            }
        }

        const size_t lsz = line.size();
        if (lsz == 0u) continue;

        size_t ind = 0;
        if (lsz >= 4u) [[likely]] {
            const uint32_t lead4 = velori::detail::load_u32_le(line.data());
            if (lead4 == 0x20202020u) {
                ind = 4u;
                if (lsz > 4u && line[4] == ' ') [[unlikely]] {
                    do { ++ind; } while (ind < lsz && line[ind] == ' ');
                }
            } else if ((lead4 & 0xFFFFu) == 0x2020u) {
                ind = (line[2] == ' ') ? 3u : 2u;
            } else if (line[0] == ' ') {
                ind = 1u;
            }
        } else {
            while (ind < lsz && line[ind] == ' ') ++ind;
        }
        if (ind == lsz) continue;

        size_t end_idx = lsz;
        if (static_cast<uint8_t>(line[lsz - 1u]) <= 0x20u) [[unlikely]] {
            do { --end_idx; } while (end_idx > ind && static_cast<uint8_t>(line[end_idx - 1u]) <= 0x20u);
            if (end_idx == ind) continue;
        }
        const std::string_view trimmed = line.substr(ind, end_idx - ind);
        if (trimmed.size() == 3u && trimmed == "...") [[unlikely]] return false;
        out = YamlLine{ind, trimmed, ls + ind};
        return true;
    }
    return false;
}

template <typename Sink>
[[nodiscard]] bool parse_yaml_block_node(
    std::string_view sv, size_t bom, size_t& pos, bool has_comments, bool has_quotes,
    bool& has_peek, YamlLine& peek, size_t min_indent, Sink& sink, Error& err, int depth = 0) {
    if (depth > 64) return false;
    auto pull = [&]() __attribute__((always_inline)) -> bool {
        if (has_peek) return true;
        has_peek = next_yaml_line(sv, pos, has_comments, has_quotes, peek);
        return has_peek;
    };
    if (!pull() || peek.indent < min_indent) {
        return sink.on_null(bom + pos, err);
    }
    const size_t block_indent = peek.indent;

    // Case 1: Block Sequence (`- ...`)
    if (peek.content == "-" || peek.content.starts_with("- ")) {
        return sink.enter_array(0u, bom + peek.byte_off, [&](auto& arr, Error& ae) -> bool {
            while (pull() && peek.indent == block_indent &&
                   (peek.content == "-" || peek.content.starts_with("- "))) {
                const YamlLine cur = peek;
                has_peek = false;
                const std::string_view rest = cur.content.size() > 2u
                                                  ? ((cur.content[2] != ' ') ? cur.content.substr(2u)
                                                                             : num::trim_ascii(cur.content.substr(2u)))
                                                  : std::string_view{};
                const bool elem_ok = arr.next_element([&](auto& esink, Error& ee) -> bool {
                    using ElemTarget = typename std::remove_cvref_t<decltype(esink)>::target_type;
                    constexpr bool kElemIsStruct = reflect::ReflectableAggregate<ElemTarget>;

                    if (rest.empty()) [[unlikely]] {
                        return parse_yaml_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                     block_indent + 1u, esink, ee, depth + 1);
                    }
                    std::string_view k0{}, v0{};
                    if (rest.front() != '"' && rest.front() != '\'' && split_single_colon_kv(rest, k0, v0)) [[likely]] {
                        if constexpr (!kElemIsStruct) {
                            if (!simd::is_ident_fast(k0)) return false;
                        }
                        const size_t item_map_indent = cur.indent + 2u;
                        return esink.template enter_object<false>(0u, bom + cur.byte_off + 2u, [&](auto& obj, Error& oe) -> bool {
                            const size_t k0_off = bom + static_cast<size_t>(k0.data() - sv.data());
                            auto parse_first_val = [&](auto& fs, Error& fe) __attribute__((always_inline)) -> bool {
                                if (!v0.empty()) [[likely]] {
                                    const size_t v0_off = bom + static_cast<size_t>(v0.data() - sv.data());
                                    return try_parse_yaml_scalar_fast<true>(v0, v0_off, fs, fe);
                                }
                                return parse_yaml_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                             item_map_indent + 1u, fs, fe, depth + 1);
                            };
                            if (!obj.on_key(
                                    dialect::StringToken{k0, dialect::StringOrigin::InputBorrowed, k0_off},
                                    parse_first_val,
                                    [&](Error& se) {
                                        if (!simd::is_ident_fast(k0)) return false;
                                        dialect::ValidateSink vs{};
                                        return parse_first_val(vs, se);
                                    },
                                    oe)) return false;

                            while (pull() && peek.indent == item_map_indent &&
                                   !(peek.content == "-" || peek.content.starts_with("- "))) {
                                const YamlLine ml = peek;
                                has_peek = false;
                                std::string_view mk{}, mv{};
                                if (!split_single_colon_kv(ml.content, mk, mv)) [[unlikely]] return false;
                                if constexpr (!kElemIsStruct) {
                                    if (!simd::is_ident_fast(mk)) return false;
                                }
                                const size_t mk_off = bom + static_cast<size_t>(mk.data() - sv.data());
                                auto parse_mv = [&](auto& fs, Error& fe) __attribute__((always_inline)) -> bool {
                                    if (!mv.empty()) [[likely]] {
                                        const size_t mv_off = bom + static_cast<size_t>(mv.data() - sv.data());
                                        return try_parse_yaml_scalar_fast<true>(mv, mv_off, fs, fe);
                                    }
                                    return parse_yaml_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                                 item_map_indent + 1u, fs, fe, depth + 1);
                                };
                                if (!obj.on_key(
                                        dialect::StringToken{mk, dialect::StringOrigin::InputBorrowed, mk_off},
                                        parse_mv,
                                        [&](Error& se) {
                                            if (!simd::is_ident_fast(mk)) return false;
                                            dialect::ValidateSink vs{};
                                            return parse_mv(vs, se);
                                        },
                                        oe)) return false;
                            }
                            return !(pull() && peek.indent > block_indent && peek.indent != item_map_indent);
                        }, ee);
                    }
                    const size_t roff = bom + static_cast<size_t>(rest.data() - sv.data());
                    return try_parse_yaml_scalar_fast<false>(rest, roff, esink, ee);
                }, ae);
                if (!elem_ok) return false;
            }
            return !(pull() && peek.indent > block_indent);
        }, err);
    }

    // Case 2: Block Mapping (`key: val` or `key:\n  ...`)
    using MapTarget = typename Sink::target_type;
    constexpr bool kMapIsStruct = reflect::ReflectableAggregate<MapTarget>;
    std::string_view pk{}, pv{};
    if (split_single_colon_kv(peek.content, pk, pv)) {
        return sink.template enter_object<false>(0u, bom + peek.byte_off, [&](auto& obj, Error& oe) -> bool {
            while (pull() && peek.indent == block_indent) {
                if (peek.content == "-" || peek.content.starts_with("- ")) return false;
                const YamlLine ml = peek;
                has_peek = false;
                std::string_view mk{}, mv{};
                if (!split_single_colon_kv(ml.content, mk, mv)) return false;
                if constexpr (!kMapIsStruct) {
                    if (!simd::is_ident_fast(mk)) return false;
                }
                const size_t mk_off = bom + static_cast<size_t>(mk.data() - sv.data());
                auto parse_mv = [&](auto& fs, Error& fe) -> bool {
                    if (!mv.empty()) {
                        const size_t mv_off = bom + static_cast<size_t>(mv.data() - sv.data());
                        return try_parse_yaml_scalar_fast<true>(mv, mv_off, fs, fe);
                    }
                    if (pull() && peek.indent == block_indent &&
                        (peek.content == "-" || peek.content.starts_with("- "))) {
                        return parse_yaml_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                     block_indent, fs, fe, depth + 1);
                    }
                    return parse_yaml_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                 block_indent + 1u, fs, fe, depth + 1);
                };
                if (!obj.on_key(
                        dialect::StringToken{mk, dialect::StringOrigin::InputBorrowed, mk_off},
                        parse_mv,
                        [&](Error& se) {
                            if (!simd::is_ident_fast(mk)) return false;
                            dialect::ValidateSink vs{};
                            return parse_mv(vs, se);
                        },
                        oe)) return false;
            }
            return !(pull() && peek.indent > block_indent);
        }, err);
    }

    return false;
}

template <typename T>
[[nodiscard]] bool try_read_yaml_direct_fast(
    std::string_view raw_input, T& out, bool validate_utf8, bool forbid_views,
    bool& touched_out, Result<void>& out_res) {
    touched_out = false;
    if (raw_input.starts_with("\xFF\xFE") || raw_input.starts_with("\xFE\xFF")) return false;
    std::string_view sv = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(sv);
    if (sv.starts_with("---") || sv.starts_with("%")) return false;

    const auto scan = simd::scan_config_text(sv, /*allow_brackets=*/false);
    if (!scan.clean_streaming) return false;
    if (validate_utf8 && scan.has_non_ascii) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            out_res = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
            return true;
        }
    }

    touched_out = true;
    dialect::DirectSink<T> sink(out, forbid_views);
    Error err{};
    size_t pos = 0;
    bool has_peek = false;
    YamlLine peek{};
    if (!parse_yaml_block_node(sv, bom, pos, scan.has_comments, scan.has_quotes, has_peek, peek, 0u, sink, err, 0)) {
        if (err.code == ErrorCode::UnbufferedEscapeInView) {
            out_res = err;
            return true;
        }
        return false;
    }
    if (has_peek || next_yaml_line(sv, pos, scan.has_comments, scan.has_quotes, peek)) return false;
    out_res = Result<void>{};
    return true;
}

} // namespace detail

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true);

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    {
        bool touched = false;
        Result<void> fast_res{};
        if (detail::try_read_yaml_direct_fast(raw_input, out, validate_utf8, forbid_views, touched, fast_res)) {
            return fast_res;
        }
        if (touched) out = T{};
    }
    thread_local Document tls_doc;
    auto r = parse_into(tls_doc, raw_input, validate_utf8);
    if (!r) {
        tls_doc.trim_scratch_if_huge();
        return r;
    }
    std::string_view sv = raw_input;
    (void)velori::detail::strip_utf8_bom(sv);
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : sv};
    auto res = serde::detail::decode_node(tls_doc.root(), out, life);
    tls_doc.trim_scratch_if_huge();
    return res;
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, bool validate_utf8 = true, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<T>(raw_input, out, validate_utf8, forbid_views);
    if (!r) return r.error();
    return out;
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return detail::parse_into_scratch(doc, input, validate_utf8, dedup_);
    }
private:
    core::FastKeyDedupTable dedup_;
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, bool validate_utf8 = true) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] std::string write_string(const Document& doc);

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_yaml_value(sink, val, 0u);
    return sink.to_string();
}

} // namespace velori::yaml
