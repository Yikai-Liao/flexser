// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/line_engine.hpp"

#include <string>
#include <string_view>

namespace flexser::gitconfig {

struct GitConfigSpec {
    static constexpr Format kFormat = Format::GitConfig;

    [[nodiscard]] static constexpr bool has_upper(std::string_view sv) noexcept {
        for (char c : sv)
            if (c >= 'A' && c <= 'Z') return true;
        return false;
    }

    static void to_lower(std::string& dst, std::string_view sv) {
        dst.assign(sv.data(), sv.size());
        for (char& c : dst)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }

    static void skip_ws(std::string_view in, size_t& pos) noexcept {
        while (pos < in.size() && (in[pos] == ' ' || in[pos] == '\t')) ++pos;
    }

    static void skip_trivia(std::string_view in, size_t& pos) noexcept {
        const size_t n = in.size();
        while (pos < n) {
            while (pos < n && (in[pos] == ' ' || in[pos] == '\t' || in[pos] == '\r' || in[pos] == '\n')) ++pos;
            if (pos >= n || (in[pos] != '#' && in[pos] != ';')) break;
            while (pos < n && in[pos] != '\n') ++pos;
        }
    }

    [[nodiscard]] static bool scan_section(
        std::string_view in, size_t& pos, size_t bom, std::string& sbuf, dsl::StringToken& out, Error& err) {
        const size_t n = in.size();
        const size_t sec_off = bom + pos++;
        skip_ws(in, pos);
        const size_t s0 = pos;
        while (pos < n && (simd::is_ident_char(in[pos]) || in[pos] == '.')) ++pos;
        if (pos == s0) {
            err = Error{ErrorCode::InvalidSyntax, sec_off, "empty gitconfig section"};
            return false;
        }
        const std::string_view raw = in.substr(s0, pos - s0);
        skip_ws(in, pos);
        bool need_buf = has_upper(raw);
        if (pos < n && in[pos] == '"') {
            need_buf = true;
            to_lower(sbuf, raw);
            sbuf.push_back('.');
            ++pos;
            while (pos < n && in[pos] != '"') {
                if (in[pos] == '\n') {
                    err = Error{ErrorCode::UnclosedQuote, bom + pos, "newline in subsection"};
                    return false;
                }
                if (in[pos] == '\\' && pos + 1u < n) ++pos;
                sbuf.push_back(in[pos++]);
            }
            if (pos >= n || in[pos++] != '"') {
                err = Error{ErrorCode::UnclosedQuote, sec_off, "unclosed subsection"};
                return false;
            }
        } else if (need_buf) {
            to_lower(sbuf, raw);
        }
        skip_ws(in, pos);
        if (pos >= n || in[pos++] != ']') {
            err = Error{ErrorCode::InvalidSyntax, bom + pos, "expected ']'"};
            return false;
        }
        out = need_buf ? dsl::StringToken{sbuf, dsl::StringOrigin::ScratchUnescaped, sec_off}
                       : dsl::StringToken{raw, dsl::StringOrigin::InputBorrowed, bom + s0};
        return true;
    }

    [[nodiscard]] static bool scan_kv(
        std::string_view in, size_t& pos, size_t bom, std::string& kbuf, std::string& vbuf,
        dsl::StringToken& okey, dsl::StringToken& oval, bool& obare, Error& err) {
        const size_t n = in.size();
        const size_t kv_off = bom + pos;
        const size_t k0 = pos;
        while (pos < n && simd::is_ident_char(in[pos])) ++pos;
        if (pos == k0 || !((in[k0] >= 'A' && in[k0] <= 'Z') || (in[k0] >= 'a' && in[k0] <= 'z'))) {
            err = Error{ErrorCode::InvalidSyntax, kv_off, "invalid gitconfig key"};
            return false;
        }
        const std::string_view rk = in.substr(k0, pos - k0);
        if (has_upper(rk)) {
            to_lower(kbuf, rk);
            okey = {kbuf, dsl::StringOrigin::ScratchUnescaped, kv_off};
        } else {
            okey = {rk, dsl::StringOrigin::InputBorrowed, kv_off};
        }
        skip_ws(in, pos);
        if (pos >= n || in[pos] == '\n' || in[pos] == '\r' || in[pos] == '#' || in[pos] == ';') {
            if (pos < n && (in[pos] == '#' || in[pos] == ';'))
                while (pos < n && in[pos] != '\n') ++pos;
            obare = true;
            oval = {"true", dsl::StringOrigin::ScratchUnescaped, kv_off};
            return true;
        }
        if (in[pos++] != '=') {
            err = Error{ErrorCode::InvalidSyntax, bom + pos - 1u, "expected '='"};
            return false;
        }
        obare = false;
        skip_ws(in, pos);
        const size_t v0 = pos;
        vbuf.clear();
        bool mod = false;
        bool in_q = false;
        size_t trim_end = 0;
        while (pos < n) {
            const char vc = in[pos];
            if (!in_q && (vc == '\n' || vc == '\r')) break;
            if (!in_q && (vc == '#' || vc == ';')) {
                while (pos < n && in[pos] != '\n') ++pos;
                break;
            }
            if (vc == '"') {
                if (!mod) {
                    vbuf.assign(in.data() + v0, pos - v0);
                    mod = true;
                }
                in_q = !in_q;
                ++pos;
                trim_end = vbuf.size();
                continue;
            }
            if (vc == '\\') {
                if (!mod) {
                    vbuf.assign(in.data() + v0, pos - v0);
                    mod = true;
                }
                if (pos + 1u < n && in[pos + 1u] == '\n') {
                    pos += 2u;
                    continue;
                }
                if (pos + 2u < n && in[pos + 1u] == '\r' && in[pos + 2u] == '\n') {
                    pos += 3u;
                    continue;
                }
                if (pos + 1u >= n) {
                    err = Error{ErrorCode::InvalidEscape, bom + pos, "dangling '\\'"};
                    return false;
                }
                const char ec = in[++pos];
                ++pos;
                if (ec == 'n') vbuf.push_back('\n');
                else if (ec == 't') vbuf.push_back('\t');
                else if (ec == 'b') vbuf.push_back('\b');
                else if (ec == '"' || ec == '\\') vbuf.push_back(ec);
                else {
                    err = Error{ErrorCode::InvalidEscape, bom + pos - 2u, "unknown escape"};
                    return false;
                }
                trim_end = vbuf.size();
                continue;
            }
            if (mod) {
                vbuf.push_back(vc);
                if (in_q || (vc != ' ' && vc != '\t')) trim_end = vbuf.size();
            }
            ++pos;
        }
        if (in_q) {
            err = Error{ErrorCode::UnclosedQuote, kv_off, "unclosed quote"};
            return false;
        }
        if (mod) {
            vbuf.resize(trim_end);
            oval = {vbuf, dsl::StringOrigin::ScratchUnescaped, bom + v0};
        } else {
            std::string_view rv = in.substr(v0, pos - v0);
            while (!rv.empty() && (rv.back() == ' ' || rv.back() == '\t')) rv.remove_suffix(1u);
            oval = {rv, dsl::StringOrigin::InputBorrowed, bom + v0};
        }
        return true;
    }

    static void put_section_header(flexser::detail::ByteSink& s, std::string_view h) {
        const size_t dot = h.find('.');
        s.put_char('[');
        if (dot == std::string_view::npos) {
            s.put_sv(h);
        } else {
            s.put_sv(h.substr(0, dot));
            s.put_raw(" \"", 2u);
            for (char c : h.substr(dot + 1u)) {
                if (c == '"' || c == '\\') s.put_char('\\');
                s.put_char(c);
            }
            s.put_char('"');
        }
        s.put_raw("]\n", 2u);
    }

    static void put_kv_prefix(flexser::detail::ByteSink& s, std::string_view k) {
        s.put_char('\t');
        s.put_sv(k);
        s.put_raw(" = ", 3u);
    }

    static void put_value(flexser::detail::ByteSink& s, std::string_view v) {
        if (v.find_first_of(" \t#;\"\\\n") != std::string_view::npos) s.put_double_quoted(v);
        else s.put_sv(v);
    }
};

using GitConfigDialect = core::SectionKvDialect<GitConfigSpec>;
using GitConfigEmitter = core::SectionKvEmitter<GitConfigSpec>;

FLEXSER_DEFINE_DIALECT_API_OPTS(GitConfigDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(GitConfigEmitter::write_dom, GitConfigEmitter::write_reflected)

} // namespace flexser::gitconfig
