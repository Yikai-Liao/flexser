// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/toml.hpp — Thin Public TOML 1.0 Header + Zero-Tree Direct Fast Path
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"
#include "../core/staging.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::toml {

namespace detail {

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);

[[nodiscard]] Result<void> parse_into_tree(
    std::string_view sv, size_t bom, core::CoreStagingTree& tree,
    StringArena& arena, core::CoreStagingTree::Scratch& scratch, bool validate_utf8);

[[nodiscard]] VELORI_AINLINE bool parse_fast_dec_i64(std::string_view v, int64_t& out) noexcept {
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

template <typename Sink>
[[nodiscard]] VELORI_AINLINE bool try_parse_toml_scalar_fast(
    std::string_view val, size_t val_off, Sink& sink, Error& err) {
    if (val.empty()) return false;
    using Target = typename Sink::target_type;

    if constexpr (std::same_as<Target, std::string_view> || std::same_as<Target, std::string>) {
        const char q = val.front();
        if ((q != '"' && q != '\'') || val.size() < 2u || val.back() != q) return false;
        const std::string_view body = val.substr(1u, val.size() - 2u);
        if (simd::find_byte_fast(body.data(), body.size(), q) != body.size()) [[unlikely]] return false;
        return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, val_off + 1u}, err);
    } else if constexpr (std::same_as<Target, bool>) {
        if (val.size() == 4u && velori::detail::load_u32_le(val.data()) == velori::detail::load_u32_le("true")) {
            return sink.on_bool(true, val_off, err);
        }
        if (val == "false") return sink.on_bool(false, val_off, err);
        return false;
    } else if constexpr (std::is_integral_v<Target> && !std::is_void_v<Target>) {
        int64_t iv = 0;
        if (parse_fast_dec_i64(val, iv)) [[likely]] return sink.on_i64(iv, val_off, err);
        if (const auto piv = num::parse_i64(val)) return sink.on_i64(*piv, val_off, err);
        if (const auto puv = num::parse_u64(val)) return sink.on_u64(*puv, val_off, err);
        return false;
    } else {
        if (val.front() == '"' || val.front() == '\'') {
            const char q = val.front();
            if (val.size() < 2u || val.back() != q) return false;
            const std::string_view body = val.substr(1u, val.size() - 2u);
            if (simd::find_byte_fast(body.data(), body.size(), q) != body.size()) return false;
            return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, val_off + 1u}, err);
        }
        if (val.front() == '[') {
            if (val.back() != ']') return false;
            std::string_view inner = num::trim_ascii(val.substr(1u, val.size() - 2u));
            if (inner.find_first_of("[]{}\"'#") != std::string_view::npos) return false;
            return sink.enter_array(0u, val_off, [&](auto& arr, Error& ae) -> bool {
                if (inner.empty()) return true;
                size_t p = 0;
                while (p < inner.size()) {
                    const size_t rel = simd::find_byte_fast(inner.data() + p, inner.size() - p, ',');
                    const size_t comma = p + rel;
                    std::string_view elem = num::trim_ascii(inner.substr(p, comma - p));
                    p = comma + 1u;
                    if (elem.empty()) continue;
                    const size_t eoff = val_off + 1u + static_cast<size_t>(elem.data() - inner.data());
                    if (!arr.next_element([&](auto& esink, Error& ee) {
                            return try_parse_toml_scalar_fast(elem, eoff, esink, ee);
                        }, ae)) return false;
                }
                return true;
            }, err);
        }
        if (val == "true")  return sink.on_bool(true, val_off, err);
        if (val == "false") return sink.on_bool(false, val_off, err);
        int64_t fiv = 0;
        if (parse_fast_dec_i64(val, fiv)) return sink.on_i64(fiv, val_off, err);
        if (const auto iv = num::parse_i64(val)) return sink.on_i64(*iv, val_off, err);
        if (const auto uv = num::parse_u64(val)) return sink.on_u64(*uv, val_off, err);
        if (const auto dv = num::parse_f64(val)) return sink.on_f64(*dv, val_off, err);
        return false;
    }
}

[[nodiscard]] VELORI_AINLINE std::string_view strip_toml_comment(
    std::string_view raw_line, bool has_comments, bool has_quotes) noexcept {
    if (!has_comments) [[likely]] return num::trim_ascii(raw_line);
    if (!has_quotes) {
        const size_t h = simd::find_byte_fast(raw_line.data(), raw_line.size(), '#');
        return num::trim_ascii(raw_line.substr(0, h));
    }
    char q = 0;
    for (size_t i = 0; i < raw_line.size(); ++i) {
        if (q) { if (raw_line[i] == q) q = 0; }
        else if (raw_line[i] == '"' || raw_line[i] == '\'') q = raw_line[i];
        else if (raw_line[i] == '#') return num::trim_ascii(raw_line.substr(0, i));
    }
    return num::trim_ascii(raw_line);
}

template <typename T>
[[nodiscard]] bool try_read_toml_direct_fast(
    std::string_view sv, size_t bom, T& out, bool validate_utf8, bool forbid_views,
    core::FastKeyDedupTable& dedup, bool& touched_out, Result<void>& out_res) {
    touched_out = false;
    using CleanRoot = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (!reflect::ReflectableAggregate<CleanRoot> && !reflect::StringMapLike<CleanRoot>) {
        return false;
    } else {
        const auto scan = simd::scan_config_text(sv, /*allow_brackets=*/true);
        if (!scan.clean_streaming) return false;
        if (validate_utf8 && scan.has_non_ascii) {
            size_t bad = 0;
            if (!utf8::validate(sv, &bad)) {
                out_res = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
                return true;
            }
        }

        const char* const buf_end = sv.data() + sv.size();
        const bool has_comments = scan.has_comments;
        const bool has_quotes = scan.has_quotes;
        dedup.reset(std::max<size_t>(256u, std::bit_ceil((sv.size() / 32u) + 64u)));
        uint32_t next_scope = 1u;

        touched_out = true;
        dialect::DirectSink<T> root_sink(out, forbid_views);
        Error err{};

        auto parse_kv_lines = [&](size_t& pos, uint32_t scope_id, auto& obj_scope) -> bool {
            uint64_t inline_kw[4];
            uint8_t inline_cnt = (scope_id == 0u) ? 5u : 0u; // root scope always registers in `dedup` for `[sec]` checks
            while (pos < sv.size()) {
                const size_t line_start = pos;
                const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
                const std::string_view line = strip_toml_comment(sv.substr(pos, rel), has_comments, has_quotes);
                if (line.empty()) {
                    pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();
                    continue;
                }
                if (line.front() == '[') break;
                pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();

                const size_t eq = simd::find_byte_fast(line.data(), line.size(), '=');
                if (eq == line.size()) return false;
                const std::string_view k = num::trim_ascii(line.substr(0, eq));
                if (!simd::is_ident_fast(k)) return false;

                // Stack-inline 4-slot 64-bit key dedup (`0` hash probes on `<=4`-field sections!)
                if (inline_cnt < 4u && k.size() <= 7u && static_cast<size_t>(buf_end - k.data()) >= 8u) [[likely]] {
                    const uint64_t raw = velori::detail::load_u64_le(k.data()) & ((uint64_t{1} << (k.size() * 8u)) - 1ULL);
                    const uint64_t kw = (raw << 8) | static_cast<uint64_t>(k.size());
                    for (uint8_t i = 0; i < inline_cnt; ++i) {
                        if (inline_kw[i] == kw) [[unlikely]] return false;
                    }
                    inline_kw[inline_cnt++] = kw;
                } else {
                    if (inline_cnt < 5u) {
                        for (uint8_t i = 0; i < inline_cnt; ++i) {
                            char kb[8];
                            const uint64_t raw = inline_kw[i] >> 8;
                            std::memcpy(kb, &raw, 8u);
                            (void)dedup.insert_unique(scope_id, kb, static_cast<size_t>(inline_kw[i] & 0xFFu), kb + 8u);
                        }
                        inline_cnt = 5u;
                    }
                    if (!dedup.insert_unique(scope_id, k.data(), k.size(), buf_end)) return false;
                }

                const std::string_view v = num::trim_ascii(line.substr(eq + 1u));
                if (v.empty()) return false;
                if (v.front() == '[' && simd::find_byte_fast(v.data() + 1u, v.size() - 1u, '[') != v.size() - 1u) {
                    return false;
                }
                if (v.size() >= 5u && static_cast<uint8_t>(v[0] - '0') <= 9u &&
                    (simd::find_byte_fast(v.data(), v.size(), ':') != v.size() ||
                     simd::find_byte_fast(v.data() + 1u, v.size() - 1u, '-') != v.size() - 1u)) [[unlikely]] {
                    return false;
                }
                const size_t koff = bom + static_cast<size_t>(k.data() - sv.data());
                const size_t voff = bom + static_cast<size_t>(v.data() - sv.data());
                const dialect::StringToken ktok{k, dialect::StringOrigin::InputBorrowed, koff};
                const bool ok = obj_scope.on_key(
                    ktok,
                    [&](auto& fsink, Error& fe) { return try_parse_toml_scalar_fast(v, voff, fsink, fe); },
                    [&](Error& se) {
                        dialect::ValidateSink vs{};
                        return try_parse_toml_scalar_fast(v, voff, vs, se);
                    },
                    err);
                if (!ok) return false;
            }
            return true;
        };

        size_t pos = 0;
        const bool ok = root_sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error& e) -> bool {
            if (!parse_kv_lines(pos, 0u, root_obj)) return false;
            while (pos < sv.size()) {
                const size_t line_start = pos;
                const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
                const std::string_view line = strip_toml_comment(sv.substr(pos, rel), has_comments, has_quotes);
                pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();
                if (line.empty()) continue;

                const bool aot = line.size() >= 4u && line[1] == '[' && line.ends_with("]]");
                const bool tbl = !aot && line.size() >= 3u && line.back() == ']' && line[1] != '[';
                if (!aot && !tbl) return false;
                const std::string_view hdr = num::trim_ascii(
                    aot ? line.substr(2u, line.size() - 4u) : line.substr(1u, line.size() - 2u));
                if (hdr.empty()) return false;
                const size_t hoff = bom + static_cast<size_t>(hdr.data() - sv.data());

                if (aot) {
                    if (!simd::is_ident_fast(hdr)) return false;
                    const uint32_t sec_scope = next_scope++;
                    const dialect::StringToken htok{hdr, dialect::StringOrigin::InputBorrowed, hoff};
                    const bool sec_ok = root_obj.on_key(
                        htok,
                        [&](auto& arr_sink, Error& ae) -> bool {
                            if constexpr (requires { arr_sink.append_element(hoff, [](auto&, Error&) { return true; }, ae); }) {
                                return arr_sink.append_element(hoff, [&](auto& elem_sink, Error& ee) {
                                    return elem_sink.template enter_object<false>(0u, hoff, [&](auto& elem_obj, Error&) {
                                        return parse_kv_lines(pos, sec_scope, elem_obj);
                                    }, ee);
                                }, ae);
                            }
                            return false;
                        },
                        [&](Error&) {
                            dialect::ValidateSink::ObjectScope dummy{};
                            return parse_kv_lines(pos, sec_scope, dummy);
                        },
                        e);
                    if (!sec_ok) return false;
                } else {
                    if (!dedup.insert_unique(0x7FFFFu, hdr.data(), hdr.size(), buf_end)) return false;
                    const size_t dot = simd::find_byte_fast(hdr.data(), hdr.size(), '.');
                    const uint32_t sec_scope = next_scope++;
                    if (dot == hdr.size()) {
                        if (!simd::is_ident_fast(hdr)) return false;
                        if (dedup.contains_key(0u, hdr.data(), hdr.size(), buf_end)) return false;
                        const dialect::StringToken htok{hdr, dialect::StringOrigin::InputBorrowed, hoff};
                        const bool sec_ok = root_obj.on_key(
                            htok,
                            [&](auto& sub_sink, Error& se) {
                                return sub_sink.template enter_object<true>(0u, hoff, [&](auto& sub_obj, Error&) {
                                    return parse_kv_lines(pos, sec_scope, sub_obj);
                                }, se);
                            },
                            [&](Error&) {
                                dialect::ValidateSink::ObjectScope dummy{};
                                return parse_kv_lines(pos, sec_scope, dummy);
                            },
                            e);
                        if (!sec_ok) return false;
                    } else {
                        const std::string_view s0 = num::trim_ascii(hdr.substr(0, dot));
                        const std::string_view s1 = num::trim_ascii(hdr.substr(dot + 1u));
                        if (!simd::is_ident_fast(s0) || !simd::is_ident_fast(s1)) return false;
                        if (dedup.contains_key(0u, s0.data(), s0.size(), buf_end)) return false;
                        const dialect::StringToken t0{s0, dialect::StringOrigin::InputBorrowed, hoff};
                        const dialect::StringToken t1{s1, dialect::StringOrigin::InputBorrowed,
                                                      bom + static_cast<size_t>(s1.data() - sv.data())};
                        const bool sec_ok = root_obj.on_key(
                            t0,
                            [&](auto& mid_sink, Error& me) {
                                return mid_sink.template enter_object<true>(0u, hoff, [&](auto& mid_obj, Error& ie) {
                                    return mid_obj.on_key(
                                        t1,
                                        [&](auto& leaf_sink, Error& le) {
                                            return leaf_sink.template enter_object<true>(0u, t1.offset, [&](auto& leaf_obj, Error&) {
                                                return parse_kv_lines(pos, sec_scope, leaf_obj);
                                            }, le);
                                        },
                                        [&](Error&) {
                                            dialect::ValidateSink::ObjectScope dummy{};
                                            return parse_kv_lines(pos, sec_scope, dummy);
                                        },
                                        ie);
                                }, me);
                            },
                            [&](Error&) {
                                dialect::ValidateSink::ObjectScope dummy{};
                                return parse_kv_lines(pos, sec_scope, dummy);
                            },
                            e);
                        if (!sec_ok) return false;
                    }
                }
            }
            return true;
        }, err);

        if (!ok) {
            if (err.code == ErrorCode::UnbufferedEscapeInView) {
                out_res = err;
                return true;
            }
            return false;
        }
        out_res = Result<void>{};
        return true;
    }
}

} // namespace detail

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true);

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(sv);

    auto& scratch = core::CoreStagingTree::tls_scratch();
    {
        bool touched = false;
        Result<void> fast_res{};
        if (detail::try_read_toml_direct_fast(sv, bom, out, validate_utf8, forbid_views, scratch.fast_dedup, touched, fast_res)) {
            scratch.trim_if_huge();
            return fast_res;
        }
        if (touched) out = T{};
    }

    StringArena scratch_arena;
    core::CoreStagingTree tree(sv, scratch_arena, scratch, NodeKind::Object, 2u /* TableState::Header */);
    if (auto res = detail::parse_into_tree(sv, bom, tree, scratch_arena, scratch, validate_utf8); !res) {
        scratch.trim_if_huge();
        return res;
    }
    auto decoded = core::decode_staging_tree(tree, out, bom, forbid_views);
    scratch.trim_if_huge();
    return decoded;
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
        return detail::parse_into_scratch(doc, input, validate_utf8, scratch_);
    }
private:
    core::CoreStagingTree::Scratch scratch_;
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
    velori::detail::cfg::encode_toml_table(sink, val, "");
    return sink.to_string();
}

} // namespace velori::toml
