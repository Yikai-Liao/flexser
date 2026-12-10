// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/line_engine.hpp"

#include <span>
#include <string>
#include <string_view>

namespace flexser::properties {

struct PropertiesSpec {
    static constexpr Format kFormat = Format::Properties;

    [[nodiscard]] static bool unescape_token(std::string_view raw, std::string& out, size_t base_off, Error& err) {
        out.clear();
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i++];
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i >= raw.size()) {
                out.push_back('\\');
                break;
            }
            const char e = raw[i++];
            if (e == 't') out.push_back('\t');
            else if (e == 'n') out.push_back('\n');
            else if (e == 'r') out.push_back('\r');
            else if (e == 'f') out.push_back('\f');
            else if (e == 'u') {
                if (!escape::decode_utf16_escape(raw.data(), raw.size(), i, out)) {
                    err = Error{ErrorCode::InvalidEscape, base_off + i - 2u, "invalid \\uXXXX"};
                    return false;
                }
            } else {
                out.push_back(e);
            }
        }
        return true;
    }

    [[nodiscard]] static bool trailing_cont(std::string_view ln) noexcept {
        size_t bs = 0;
        while (bs < ln.size() && ln[ln.size() - 1u - bs] == '\\') ++bs;
        return (bs & 1u) != 0u;
    }

    [[nodiscard]] static std::string_view ltrim_prop(std::string_view s) noexcept {
        const size_t i = s.find_first_not_of(" \t\f");
        return i == std::string_view::npos ? std::string_view{} : s.substr(i);
    }

    template <typename ObjScope>
    [[nodiscard]] static bool scan_entries(std::string_view input, size_t bom, ObjScope& obj, Error& oe) {
        size_t pos = 0;
        const size_t n = input.size();
        std::string logical, kbuf, vbuf;
        auto next_ln = [&](std::string_view& out_ln, size_t& loff) -> bool {
            if (pos >= n) return false;
            loff = bom + pos;
            const size_t nl = simd::find_byte_inline(input.data() + pos, n - pos, '\n');
            std::string_view ln = input.substr(pos, nl);
            if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1u);
            pos = (pos + nl < n) ? (pos + nl + 1u) : n;
            out_ln = ln;
            return true;
        };
        std::string_view raw_ln;
        size_t ln_off = 0;
        while (next_ln(raw_ln, ln_off)) {
            const std::string_view trimmed = ltrim_prop(raw_ln);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == '!') continue;
            const size_t entry_off = ln_off + static_cast<size_t>(trimmed.data() - raw_ln.data());
            bool borrowed = true;
            bool cont = trailing_cont(trimmed);
            std::string_view active = trimmed;
            if (cont) {
                logical.assign(trimmed.data(), trimmed.size() - 1u);
                while (cont) {
                    std::string_view cln;
                    size_t coff = 0;
                    if (!next_ln(cln, coff)) break;
                    const std::string_view ct = ltrim_prop(cln);
                    cont = trailing_cont(ct);
                    logical.append(ct.data(), cont ? (ct.size() - 1u) : ct.size());
                }
                active = logical;
                borrowed = false;
            }
            size_t i = 0;
            bool kbs = false;
            while (i < active.size()) {
                const char c = active[i];
                if (c == '\\') {
                    kbs = true;
                    i += (i + 1u < active.size()) ? 2u : 1u;
                    continue;
                }
                if (c == '=' || c == ':' || c == ' ' || c == '\t' || c == '\f') break;
                ++i;
            }
            const std::string_view rk = active.substr(0, i);
            std::string_view rest = ltrim_prop(active.substr(i));
            if (!rest.empty() && (rest[0] == '=' || rest[0] == ':')) rest = ltrim_prop(rest.substr(1u));
            const size_t voff = entry_off + (active.size() - rest.size());
            dsl::StringToken ktok{}, vtok{};
            if (!kbs && borrowed) {
                ktok = {rk, dsl::StringOrigin::InputBorrowed, entry_off};
            } else {
                if (!unescape_token(rk, kbuf, entry_off, oe)) return false;
                ktok = {kbuf, dsl::StringOrigin::ScratchUnescaped, entry_off};
            }
            if (rest.find('\\') == std::string_view::npos && borrowed) {
                vtok = {rest, dsl::StringOrigin::InputBorrowed, voff};
            } else {
                if (!unescape_token(rest, vbuf, voff, oe)) return false;
                vtok = {vbuf, dsl::StringOrigin::ScratchUnescaped, voff};
            }
            if (!obj.on_key(
                    ktok,
                    [&](auto& fs, Error& fe) { return core::line_detail::dispatch_coerced_string(fs, vtok, false, fe); },
                    [](Error&) noexcept { return true; },
                    oe)) return false;
        }
        return true;
    }
};

using PropertiesDialect = core::FlatLineKvDialect<PropertiesSpec>;

struct PropertiesEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = true;

    static void put_esc(flexser::detail::ByteSink& s, std::string_view sv, bool is_key) {
        for (size_t i = 0; i < sv.size(); ++i) {
            const char c = sv[i];
            if (c == '\\') s.put_raw("\\\\", 2u);
            else if (c == '\n') s.put_raw("\\n", 2u);
            else if (c == '\r') s.put_raw("\\r", 2u);
            else if (c == '\t') s.put_raw("\\t", 2u);
            else if (c == '\f') s.put_raw("\\f", 2u);
            else if ((is_key || i == 0u) && (c == '=' || c == ':' || c == '#' || c == '!' || c == ' '))
                s.put_2chars('\\', c);
            else s.put_char(c);
        }
    }

    static void emit_null(flexser::detail::ByteSink&) {}
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_bool(v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_i64(v); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_u64(v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_f64<num::FloatStyle::Shortest>(v); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { put_esc(s, sv, false); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        put_esc(s, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()), false);
    }
    static void begin_array(flexser::detail::ByteSink&, size_t) {}
    static void before_element(flexser::detail::ByteSink& s, size_t idx) {
        if (idx > 0u) s.put_char(',');
    }
    static void end_array(flexser::detail::ByteSink&) {}
    static void begin_object(flexser::detail::ByteSink&, size_t) {}
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t idx) {
        if (idx > 0u) s.put_char('\n');
        put_esc(s, k, true);
        s.put_char('=');
    }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char('\n'); }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(PropertiesDialect, bool, true)
FLEXSER_DEFINE_EMITTER_API(PropertiesEmitter)

} // namespace flexser::properties
