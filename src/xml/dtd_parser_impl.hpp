// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/dtd_parser.hpp — Native Zero-Dependency W3C XML 1.0 §5.1 DTD Subset &
//                      Encoding Normalizer (Replaces External Expat)
// ============================================================================

#include <flexser/core/document.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/result.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace flexser::xml::detail {

[[nodiscard]] constexpr bool is_valid_xml_char_ref(uint32_t cp) noexcept {
    return cp == 0x9u || cp == 0xAu || cp == 0xDu ||
           (cp >= 0x20u && cp <= 0xD7FFu) ||
           (cp >= 0xE000u && cp <= 0xFFFDu) ||
           (cp >= 0x10000u && cp <= 0x10FFFFu);
}

[[nodiscard]] FLEXSER_AINLINE bool decode_xml_numeric_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict) noexcept {
    return escape::decode_numeric_char_ref<is_valid_xml_char_ref>(src, len, i, out, strict);
}

[[nodiscard]] constexpr bool dtd_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + 32) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline bool valid_enc_name(std::string_view enc) noexcept {
    if (enc.empty()) return false;
    const char c0 = enc.front();
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z'))) return false;
    for (size_t i = 1; i < enc.size(); ++i) {
        const char c = enc[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

[[nodiscard]] inline std::string_view sniff_xml_decl_encoding(std::string_view sv) noexcept {
    if (!sv.starts_with("<?xml") || sv.size() < 7u || !dtd_space(sv[5])) return {};
    const size_t end = sv.find("?>", 5u);
    if (end == std::string_view::npos) return {};
    const std::string_view decl = sv.substr(5u, end - 5u);
    for (size_t pos = decl.find("encoding"); pos != std::string_view::npos; pos = decl.find("encoding", pos + 8u)) {
        if (pos > 0 && dtd_space(decl[pos - 1u])) {
            size_t p = pos + 8u;
            while (p < decl.size() && dtd_space(decl[p])) ++p;
            if (p < decl.size() && decl[p] == '=') {
                ++p;
                while (p < decl.size() && dtd_space(decl[p])) ++p;
                if (p < decl.size() && (decl[p] == '"' || decl[p] == '\'')) {
                    const char q = decl[p++];
                    const size_t close = decl.find(q, p);
                    if (close != std::string_view::npos) return decl.substr(p, close - p);
                }
            }
        }
    }
    return {};
}

[[nodiscard]] inline Result<void> normalize_xml_encoding(
    std::string_view raw_input, std::string& out_transcoded, std::string_view& out_view) {
    const size_t n = raw_input.size();
    const auto* b = reinterpret_cast<const uint8_t*>(raw_input.data());
    if (n >= 4u && ((b[0] == 0x00 && b[1] == 0x00 && b[2] == 0xFE && b[3] == 0xFF) ||
                    (b[0] == 0xFF && b[1] == 0xFE && b[2] == 0x00 && b[3] == 0x00) ||
                    (b[0] == 0x00 && b[1] == 0x00 && b[2] == 0x00 && b[3] == 0x3C) ||
                    (b[0] == 0x3C && b[1] == 0x00 && b[2] == 0x00 && b[3] == 0x00))) {
        return Error{ErrorCode::InvalidSyntax, 0, "unsupported UCS-4 XML encoding"};
    }

    bool is_u16 = false, le = true, has_u16_bom = false;
    size_t start = 0;
    if (n >= 2u && b[0] == 0xFFu && b[1] == 0xFEu) { is_u16 = true; le = true; has_u16_bom = true; start = 2u; }
    else if (n >= 2u && b[0] == 0xFEu && b[1] == 0xFFu) { is_u16 = true; le = false; has_u16_bom = true; start = 2u; }
    else if (n >= 4u && b[0] == 0x3Cu && b[1] == 0x00u && b[2] != 0x00u && b[3] == 0x00u) { is_u16 = true; le = true; }
    else if (n >= 4u && b[0] == 0x00u && b[1] == 0x3Cu && b[2] == 0x00u && b[3] != 0x00u) { is_u16 = true; le = false; }

    if (is_u16) {
        if (((n - start) & 1u) != 0u) return Error{ErrorCode::InvalidUtf8, n - 1u, "odd byte length in UTF-16 XML"};
        out_transcoded.clear();
        out_transcoded.reserve(n);
        auto rd16 = [&](size_t off) noexcept -> uint16_t {
            return le ? static_cast<uint16_t>(b[off] | (static_cast<uint16_t>(b[off + 1u]) << 8))
                      : static_cast<uint16_t>((static_cast<uint16_t>(b[off]) << 8) | b[off + 1u]);
        };
        for (size_t i = start; i < n; i += 2u) {
            uint32_t cp = rd16(i);
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i + 2u >= n) return Error{ErrorCode::InvalidUtf8, i, "truncated UTF-16 surrogate pair"};
                const uint32_t lo = rd16(i + 2u);
                if (lo < 0xDC00u || lo > 0xDFFFu) return Error{ErrorCode::InvalidUtf8, i, "unpaired high surrogate"};
                i += 2u;
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                return Error{ErrorCode::InvalidUtf8, i, "unpaired low surrogate"};
            }
            if (!is_valid_xml_char_ref(cp)) return Error{ErrorCode::InvalidSyntax, i, "forbidden XML 1.0 character"};
            char tmp[4]; char* p = tmp;
            if (!escape::append_u32_utf8_checked(p, cp)) return Error{ErrorCode::InvalidUtf8, i, "invalid scalar"};
            out_transcoded.append(tmp, static_cast<size_t>(p - tmp));
        }
        const std::string_view enc = sniff_xml_decl_encoding(out_transcoded);
        if (!has_u16_bom && enc.empty()) return Error{ErrorCode::InvalidSyntax, 0, "UTF-16 XML lacks mandatory BOM"};
        if (!enc.empty()) {
            if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, 0, "invalid XML encoding name"};
            const bool ok_u16 = ascii_ieq(enc, "utf-16") || (le && ascii_ieq(enc, "utf-16le")) || (!le && ascii_ieq(enc, "utf-16be"));
            if (!ok_u16) return Error{ErrorCode::InvalidSyntax, 0, "encoding conflicts with UTF-16 stream"};
        }
        out_view = out_transcoded;
        return {};
    }

    std::string_view sv = raw_input;
    const bool has_utf8_bom = flexser::detail::strip_utf8_bom(sv) > 0;
    const std::string_view enc = sniff_xml_decl_encoding(sv);
    if (!enc.empty()) {
        if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, 0, "invalid XML encoding name"};
        if (has_utf8_bom && !ascii_ieq(enc, "utf-8")) return Error{ErrorCode::InvalidSyntax, 3, "encoding conflicts with UTF-8 BOM"};
        if (!has_utf8_bom && (ascii_ieq(enc, "iso-8859-1") || ascii_ieq(enc, "latin1"))) {
            bool has_hi = false;
            for (char ch : sv) if (static_cast<uint8_t>(ch) >= 0x80u) { has_hi = true; break; }
            if (has_hi) {
                out_transcoded.clear();
                out_transcoded.reserve(sv.size() + 64u);
                for (char ch : sv) {
                    const auto uc = static_cast<uint8_t>(ch);
                    if (uc < 0x80u) out_transcoded.push_back(ch);
                    else {
                        out_transcoded.push_back(static_cast<char>(0xC0u | (uc >> 6)));
                        out_transcoded.push_back(static_cast<char>(0x80u | (uc & 0x3Fu)));
                    }
                }
                out_view = out_transcoded;
                return {};
            }
        } else if (ascii_ieq(enc, "us-ascii") || ascii_ieq(enc, "ascii")) {
            for (size_t i = 0; i < sv.size(); ++i)
                if (static_cast<uint8_t>(sv[i]) >= 0x80u) return Error{ErrorCode::InvalidUtf8, i, "non-ASCII byte in US-ASCII XML"};
        } else if (!ascii_ieq(enc, "utf-8") && !ascii_ieq(enc, "iso-8859-1") && !ascii_ieq(enc, "latin1")) {
            return Error{ErrorCode::InvalidSyntax, 0, "unsupported XML encoding declaration"};
        }
    }
    out_view = raw_input;
    return {};
}

[[nodiscard]] inline bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept {
    out_standalone_yes = false;
    size_t p = 0;
    const size_t n = decl_inner.size();
    auto skip_s = [&]() noexcept -> size_t {
        const size_t s = p;
        while (p < n && dtd_space(decl_inner[p])) ++p;
        return p - s;
    };
    auto read_eq_q = [&](std::string_view& val_out) noexcept -> bool {
        while (p < n && dtd_space(decl_inner[p])) ++p;
        if (p >= n || decl_inner[p] != '=') return false;
        ++p;
        while (p < n && dtd_space(decl_inner[p])) ++p;
        if (p >= n || (decl_inner[p] != '"' && decl_inner[p] != '\'')) return false;
        const char q = decl_inner[p++];
        const size_t close = decl_inner.find(q, p);
        if (close == std::string_view::npos) return false;
        val_out = decl_inner.substr(p, close - p);
        p = close + 1u;
        return true;
    };

    if (skip_s() == 0 || !decl_inner.substr(p).starts_with("version")) return false;
    p += 7u;
    std::string_view ver;
    if (!read_eq_q(ver) || ver.size() < 3u || ver[0] != '1' || ver[1] != '.') return false;
    for (size_t i = 2u; i < ver.size(); ++i) if (ver[i] < '0' || ver[i] > '9') return false;

    size_t ws = skip_s();
    if (p == n) return true;
    if (ws == 0) return false;

    if (decl_inner.substr(p).starts_with("encoding")) {
        p += 8u;
        std::string_view enc;
        if (!read_eq_q(enc) || !valid_enc_name(enc)) return false;
        ws = skip_s();
        if (p == n) return true;
        if (ws == 0) return false;
    }
    if (decl_inner.substr(p).starts_with("standalone")) {
        p += 10u;
        std::string_view sd;
        if (!read_eq_q(sd) || (sd != "yes" && sd != "no")) return false;
        out_standalone_yes = (sd == "yes");
        (void)skip_s();
    }
    return p == n;
}

struct EntityDef { std::string value; bool external = false, unparsed = false; };
struct AttrDefInfo { bool non_cdata = false, has_default = false, fixed = false; std::string default_val; };

class NativeDtdProcessor {
public:
    NativeDtdProcessor(TapeBuilder& tape, const ParseOptions& opts, size_t raw_size)
        : tape_(tape), opts_(opts),
          budget_(raw_size + std::min<size_t>(raw_size, 128u * 1024u) * 64u + 1024u * 1024u) {}

    [[nodiscard]] static std::string normalize_eol(std::string_view raw) {
        std::string out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') { out.push_back('\n'); if (i + 1u < raw.size() && raw[i + 1u] == '\n') ++i; }
            else out.push_back(raw[i]);
        }
        return out;
    }

    [[nodiscard]] Result<void> parse_document(
        std::string_view sv, size_t bom_off,
        bool (*valid_name_fn)(std::string_view) noexcept,
        Result<void> (*char_check_fn)(std::string_view, const ParseOptions&)) {
        valid_name_ = valid_name_fn;
        if (auto rc = char_check_fn(sv, opts_); !rc) {
            Error e = rc.error(); e.offset += bom_off; return e;
        }
        src_ = sv;
        size_t pos = 0;
        if (sv.starts_with("<?xml") && sv.size() > 5u && (dtd_space(sv[5]) || sv[5] == '?')) {
            const size_t ep = sv.find("?>", 5u);
            if (ep == std::string_view::npos) return Error{ErrorCode::UnexpectedEof, bom_off, "unterminated XML declaration"};
            if (opts_.strict_xml && !validate_xml_decl(sv.substr(5u, ep - 5u), standalone_yes_))
                return Error{ErrorCode::InvalidSyntax, bom_off, "malformed XML declaration"};
            pos = ep + 2u;
        }

        bool saw_doctype = false;
        while (pos < sv.size()) {
            while (pos < sv.size() && dtd_space(sv[pos])) ++pos;
            if (pos >= sv.size()) break;
            if (sv[pos] != '<') return Error{ErrorCode::InvalidSyntax, bom_off + pos, "unexpected character in XML prolog"};
            if (sv.substr(pos).starts_with("<!--")) {
                if (!consume_comment(sv, pos, 0u, true)) { err_.offset += bom_off; return err_; }
            } else if (sv.substr(pos).starts_with("<?")) {
                if (!consume_pi(sv, pos, 0u, true)) { err_.offset += bom_off; return err_; }
            } else if (sv.substr(pos).starts_with("<!DOCTYPE")) {
                if (saw_doctype) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "duplicate DOCTYPE declaration"};
                saw_doctype = true;
                if (!parse_doctype(sv, pos)) { err_.offset += bom_off; return err_; }
            } else break;
        }

        if (pos >= sv.size() || sv[pos] != '<' ||
            (pos + 1u < sv.size() && (sv[pos + 1u] == '!' || sv[pos + 1u] == '?' || sv[pos + 1u] == '/'))) {
            return Error{ErrorCode::InvalidSyntax, bom_off + pos, "missing root element"};
        }
        if (!parse_element_tree(sv, pos, 0u, 0u)) { err_.offset += bom_off; return err_; }

        while (pos < sv.size()) {
            while (pos < sv.size() && dtd_space(sv[pos])) ++pos;
            if (pos >= sv.size()) break;
            if (sv.substr(pos).starts_with("<!--")) {
                if (!consume_comment(sv, pos, 0u, true)) { err_.offset += bom_off; return err_; }
            } else if (sv.substr(pos).starts_with("<?")) {
                if (!consume_pi(sv, pos, 0u, true)) { err_.offset += bom_off; return err_; }
            } else {
                return Error{ErrorCode::InvalidSyntax, bom_off + pos, "trailing content after XML root element"};
            }
        }
        tape_.finish();
        return {};
    }

private:
    bool fail(ErrorCode c, size_t off, const char* msg) noexcept { err_ = Error{c, off, msg}; return false; }
    bool charge(size_t n, size_t off) noexcept {
        if (n > budget_) return fail(ErrorCode::InputTooLarge, off, "XML entity expansion budget exceeded");
        budget_ -= n; return true;
    }

    std::string_view read_name(std::string_view s, size_t& p) const noexcept {
        const size_t st = p;
        while (p < s.size()) {
            const char c = s[p];
            if (dtd_space(c) || std::string_view(">/=?[]()|,*+;%&\"'").find(c) != std::string_view::npos) break;
            ++p;
        }
        const std::string_view nm = s.substr(st, p - st);
        if (nm.empty() || !valid_name_(nm)) { p = st; return {}; }
        return nm;
    }

    static std::string collapse_nmtokens_spaces(std::string_view s) {
        std::string out; out.reserve(s.size());
        bool in_sp = true;
        for (char c : s) {
            if (c == ' ') { if (!in_sp) { out.push_back(' '); in_sp = true; } }
            else { out.push_back(c); in_sp = false; }
        }
        if (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    }

    bool consume_comment(std::string_view s, size_t& pos, uint32_t parent, bool emit_dom) {
        const size_t st = pos, end = s.find("-->", pos + 4u);
        if (end == std::string_view::npos) return fail(ErrorCode::UnclosedComment, st, "unterminated comment");
        const std::string_view body = s.substr(pos + 4u, end - (pos + 4u));
        if (opts_.strict_xml && (body.ends_with('-') || body.find("--") != std::string_view::npos))
            return fail(ErrorCode::InvalidSyntax, st, "XML comment contains '--'");
        if (emit_dom && opts_.preserve_comments) {
            const std::string norm = normalize_eol(body);
            const uint32_t voff = tape_.arena().append(norm);
            tape_.emit_leaf(NodeKind::Comment, parent, 0, 0, false, voff, static_cast<uint32_t>(norm.size()), true);
        }
        pos = end + 3u;
        return true;
    }

    bool consume_pi(std::string_view s, size_t& pos, uint32_t parent, bool emit_dom) {
        const size_t st = pos, end = s.find("?>", pos + 2u);
        if (end == std::string_view::npos) return fail(ErrorCode::UnexpectedEof, st, "unterminated PI");
        size_t p = pos + 2u;
        const std::string_view target = read_name(s, p);
        if (target.empty() || ascii_ieq(target, "xml") || (p < end && !dtd_space(s[p])))
            return fail(ErrorCode::InvalidSyntax, st, "invalid PI target");
        while (p < end && dtd_space(s[p])) ++p;
        if (emit_dom && opts_.preserve_comments) {
            const uint32_t koff = tape_.arena().append(target);
            const std::string norm = normalize_eol(s.substr(p, end - p));
            const uint32_t voff = tape_.arena().append(norm);
            tape_.emit_leaf(NodeKind::PI, parent, koff, static_cast<uint32_t>(target.size()), true,
                            voff, static_cast<uint32_t>(norm.size()), true);
        }
        pos = end + 2u;
        return true;
    }

    bool parse_quoted_literal(std::string_view s, size_t& p, std::string_view& out_lit) {
        if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) return false;
        const char q = s[p++];
        const size_t close = s.find(q, p);
        if (close == std::string_view::npos) return false;
        out_lit = s.substr(p, close - p);
        p = close + 1u;
        return true;
    }

    bool skip_external_id(std::string_view s, size_t& p, bool allow_pub_only, bool& found) {
        found = false;
        if (s.substr(p).starts_with("SYSTEM")) {
            p += 6u;
            if (p >= s.size() || !dtd_space(s[p])) return false;
            while (p < s.size() && dtd_space(s[p])) ++p;
            std::string_view lit;
            if (!parse_quoted_literal(s, p, lit)) return false;
            found = has_external_subset_ = true;
            return true;
        }
        if (s.substr(p).starts_with("PUBLIC")) {
            p += 6u;
            if (p >= s.size() || !dtd_space(s[p])) return false;
            while (p < s.size() && dtd_space(s[p])) ++p;
            std::string_view pub;
            if (!parse_quoted_literal(s, p, pub)) return false;
            for (char c : pub) {
                const bool ok = c == ' ' || c == '\r' || c == '\n' ||
                                (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                std::string_view("-'()+,./:=?;!*#@$_%").find(c) != std::string_view::npos;
                if (!ok) return false;
            }
            const size_t ws = p;
            while (p < s.size() && dtd_space(s[p])) ++p;
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                std::string_view sys;
                if (p == ws || !parse_quoted_literal(s, p, sys)) return false;
            } else if (!allow_pub_only) return false;
            found = has_external_subset_ = true;
            return true;
        }
        return true;
    }

    bool build_entity_value(std::string_view raw, bool from_pe, std::string& out, size_t err_off) {
        out.clear();
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c == '%') {
                if (!from_pe) return fail(ErrorCode::InvalidSyntax, err_off, "PE reference inside internal subset declaration");
                const size_t semi = raw.find(';', i + 1u);
                if (semi == std::string_view::npos) return fail(ErrorCode::InvalidSyntax, err_off, "malformed PE ref");
                size_t np = i + 1u;
                const std::string_view pn = read_name(raw, np);
                if (pn.empty() || np != semi) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE name");
                auto it = param_entities_.find(std::string(pn));
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { i = semi + 1u; continue; }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared parameter entity");
                }
                if (!charge(it->second.value.size() + 1u, err_off)) return false;
                out.append(it->second.value);
                i = semi + 1u;
            } else if (c == '&' && i + 1u < raw.size() && raw[i + 1u] == '#') {
                char dec[8]; char* dp = dec;
                if (!decode_xml_numeric_ref(raw.data(), raw.size(), i, dp, true))
                    return fail(ErrorCode::InvalidEscape, err_off, "invalid char ref in entity value");
                out.append(dec, static_cast<size_t>(dp - dec));
            } else if (c == '&') {
                const size_t semi = raw.find(';', i + 1u);
                if (semi == std::string_view::npos) return fail(ErrorCode::InvalidSyntax, err_off, "unterminated '&' in literal");
                size_t np = i + 1u;
                if (read_name(raw, np).empty() || np != semi) return fail(ErrorCode::InvalidSyntax, err_off, "malformed entity ref");
                out.append(raw.substr(i, semi - i + 1u));
                i = semi + 1u;
            } else if (c == '\r') {
                out.push_back('\n');
                if (i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
                ++i;
            } else {
                out.push_back(c);
                ++i;
            }
        }
        return true;
    }

    bool parse_entity_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 8u;
        if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ENTITY");
        while (p < s.size() && dtd_space(s[p])) ++p;
        bool is_pe = false;
        if (p < s.size() && s[p] == '%') {
            if (p + 1u >= s.size() || !dtd_space(s[p + 1u])) return fail(ErrorCode::InvalidSyntax, err_off, "malformed PE decl");
            is_pe = true; ++p;
            while (p < s.size() && dtd_space(s[p])) ++p;
        }
        const std::string_view ename = read_name(s, p);
        if (ename.empty() || p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity name");
        while (p < s.size() && dtd_space(s[p])) ++p;

        EntityDef def{};
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
            std::string_view lit;
            if (!parse_quoted_literal(s, p, lit) || !build_entity_value(lit, from_pe, def.value, err_off)) return false;
        } else {
            bool ext_ok = false;
            if (!skip_external_id(s, p, false, ext_ok) || !ext_ok) return fail(ErrorCode::InvalidSyntax, err_off, "expected entity value");
            def.external = true;
            const size_t ws = p;
            while (p < s.size() && dtd_space(s[p])) ++p;
            if (!is_pe && s.substr(p).starts_with("NDATA")) {
                if (p == ws) return fail(ErrorCode::InvalidSyntax, err_off, "missing space before NDATA");
                p += 5u;
                if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after NDATA");
                while (p < s.size() && dtd_space(s[p])) ++p;
                if (read_name(s, p).empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid NDATA notation");
                def.unparsed = true;
            }
        }
        while (p < s.size() && dtd_space(s[p])) ++p;
        if (p >= s.size() || s[p] != '>') return fail(ErrorCode::InvalidSyntax, err_off, "unclosed <!ENTITY>");
        ++p;
        (is_pe ? param_entities_ : general_entities_).try_emplace(std::string(ename), std::move(def));
        return true;
    }

    bool parse_attlist_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 9u;
        if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ATTLIST");
        while (p < s.size() && dtd_space(s[p])) ++p;
        const std::string_view elem_name = read_name(s, p);
        if (elem_name.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST element");

        for (;;) {
            const size_t wb = p;
            while (p < s.size() && dtd_space(s[p])) ++p;
            if (p < s.size() && s[p] == '>') { ++p; return true; }
            if (p == wb || (!from_pe && p < s.size() && s[p] == '%')) return fail(ErrorCode::InvalidSyntax, err_off, "malformed ATTLIST");
            const std::string_view aname = read_name(s, p);
            if (aname.empty() || p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST attr");
            while (p < s.size() && dtd_space(s[p])) ++p;

            bool non_cdata = true;
            if (s.substr(p).starts_with("CDATA") && p + 5u < s.size() && dtd_space(s[p + 5u])) {
                non_cdata = false; p += 5u;
            } else if (p < s.size() && s[p] == '(') {
                ++p;
                while (p < s.size() && s[p] != ')') {
                    if (s[p] == '<' || s[p] == '"' || s[p] == '\'') return fail(ErrorCode::InvalidSyntax, err_off, "bad enum in ATTLIST");
                    ++p;
                }
                if (p >= s.size()) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '(' in ATTLIST");
                ++p;
            } else {
                const std::string_view tn = read_name(s, p);
                if (tn == "NOTATION") {
                    if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
                    while (p < s.size() && dtd_space(s[p])) ++p;
                    if (p >= s.size() || s[p] != '(') return fail(ErrorCode::InvalidSyntax, err_off, "expected '('");
                    ++p;
                    while (p < s.size() && s[p] != ')') ++p;
                    if (p >= s.size()) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '('");
                    ++p;
                } else if (tn != "ID" && tn != "IDREF" && tn != "IDREFS" && tn != "ENTITY" &&
                           tn != "ENTITIES" && tn != "NMTOKEN" && tn != "NMTOKENS") {
                    return fail(ErrorCode::InvalidSyntax, err_off, "unknown attribute type");
                }
            }

            if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space before DefaultDecl");
            while (p < s.size() && dtd_space(s[p])) ++p;
            AttrDefInfo info{non_cdata, false, false, {}};
            if (s.substr(p).starts_with("#REQUIRED")) p += 9u;
            else if (s.substr(p).starts_with("#IMPLIED")) p += 8u;
            else {
                if (s.substr(p).starts_with("#FIXED")) {
                    p += 6u;
                    if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after #FIXED");
                    while (p < s.size() && dtd_space(s[p])) ++p;
                    info.fixed = true;
                }
                std::string_view dlit;
                if (!parse_quoted_literal(s, p, dlit) || dlit.find('<') != std::string_view::npos)
                    return fail(ErrorCode::InvalidSyntax, err_off, "bad default attribute literal");
                if (!expand_attribute_value(dlit, info.non_cdata, info.default_val, err_off)) return false;
                info.has_default = true;
            }
            attlists_[std::string(elem_name)].try_emplace(std::string(aname), std::move(info));
        }
    }

    bool parse_generic_markup_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        const bool is_elem = s.substr(p).starts_with("<!ELEMENT");
        const bool is_not  = !is_elem && s.substr(p).starts_with("<!NOTATION");
        if (!is_elem && !is_not) return fail(ErrorCode::InvalidSyntax, err_off, "unknown DTD declaration");
        p += 9u;
        if (p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "missing space");
        while (p < s.size() && dtd_space(s[p])) ++p;
        if (read_name(s, p).empty() || p >= s.size() || !dtd_space(s[p])) return fail(ErrorCode::InvalidSyntax, err_off, "invalid DTD name");
        if (is_not) {
            while (p < s.size() && dtd_space(s[p])) ++p;
            bool ext_ok = false;
            if (!skip_external_id(s, p, true, ext_ok) || !ext_ok) return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
            while (p < s.size() && dtd_space(s[p])) ++p;
            return (p < s.size() && s[p] == '>') ? (++p, true) : fail(ErrorCode::InvalidSyntax, err_off, "unclosed NOTATION");
        }
        int paren = 0; char q = 0;
        while (p < s.size()) {
            const char c = s[p++];
            if (q) { if (c == q) q = 0; continue; }
            if (c == '"' || c == '\'') { q = c; continue; }
            if (!from_pe && c == '%') return fail(ErrorCode::InvalidSyntax, err_off, "PE inside internal subset <!ELEMENT>");
            if (c == '(') ++paren;
            else if (c == ')') { if (--paren < 0) return fail(ErrorCode::InvalidSyntax, err_off, "unmatched ')'"); }
            else if (c == '>' && paren == 0) return true;
        }
        return fail(ErrorCode::UnexpectedEof, err_off, "unterminated <!ELEMENT>");
    }

    bool parse_dtd_subset(std::string_view sub, bool from_pe, size_t err_off, size_t pe_depth) {
        if (pe_depth > 64u) return fail(ErrorCode::InvalidSyntax, err_off, "PE recursion limit exceeded");
        size_t p = 0;
        while (p < sub.size()) {
            while (p < sub.size() && dtd_space(sub[p])) ++p;
            if (p >= sub.size()) break;
            if (sub[p] == '%') {
                const size_t semi = sub.find(';', p + 1u);
                if (semi == std::string_view::npos) return fail(ErrorCode::InvalidSyntax, err_off, "unterminated '%pe;'");
                size_t np = p + 1u;
                const std::string_view pn = read_name(sub, np);
                if (pn.empty() || np != semi) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE ref");
                const std::string key(pn);
                auto it = param_entities_.find(key);
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { p = semi + 1u; continue; }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared parameter entity");
                }
                if (it->second.external) { has_external_subset_ = true; p = semi + 1u; continue; }
                if (!active_pes_.insert(key).second || !charge(it->second.value.size() + 8u, err_off))
                    return fail(ErrorCode::InvalidSyntax, err_off, "recursive or excessive PE");
                const bool ok = parse_dtd_subset(it->second.value, true, err_off, pe_depth + 1u);
                active_pes_.erase(key);
                if (!ok) return false;
                p = semi + 1u;
            } else if (sub.substr(p).starts_with("<!--")) {
                if (!consume_comment(sub, p, 0u, false)) return false;
            } else if (sub.substr(p).starts_with("<?")) {
                if (!consume_pi(sub, p, 0u, false)) return false;
            } else if (sub.substr(p).starts_with("<!ENTITY")) {
                if (!parse_entity_decl(sub, p, from_pe, err_off)) return false;
            } else if (sub.substr(p).starts_with("<!ATTLIST")) {
                if (!parse_attlist_decl(sub, p, from_pe, err_off)) return false;
            } else if (sub.substr(p).starts_with("<!ELEMENT") || sub.substr(p).starts_with("<!NOTATION")) {
                if (!parse_generic_markup_decl(sub, p, from_pe, err_off)) return false;
            } else if (from_pe && sub.substr(p).starts_with("<![")) {
                p += 3u;
                while (p < sub.size() && dtd_space(sub[p])) ++p;
                if (sub.substr(p).starts_with("INCLUDE")) {
                    p += 7u; while (p < sub.size() && dtd_space(sub[p])) ++p;
                    if (p >= sub.size() || sub[p] != '[') return fail(ErrorCode::InvalidSyntax, err_off, "expected '['");
                    ++p;
                    const size_t close = sub.rfind("]]>");
                    if (close == std::string_view::npos || close < p) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed INCLUDE");
                    if (!parse_dtd_subset(sub.substr(p, close - p), true, err_off, pe_depth + 1u)) return false;
                    p = close + 3u;
                } else if (sub.substr(p).starts_with("IGNORE")) {
                    p += 6u; while (p < sub.size() && dtd_space(sub[p])) ++p;
                    if (p >= sub.size() || sub[p] != '[') return fail(ErrorCode::InvalidSyntax, err_off, "expected '['");
                    ++p;
                    int d = 1;
                    while (p + 2u < sub.size() && d > 0) {
                        if (sub.substr(p, 3u) == "<![") { ++d; p += 3u; }
                        else if (sub.substr(p, 3u) == "]]>") { --d; p += 3u; }
                        else ++p;
                    }
                    if (d != 0) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed IGNORE");
                } else return fail(ErrorCode::InvalidSyntax, err_off, "bad conditional section");
            } else return fail(ErrorCode::InvalidSyntax, err_off, "malformed DTD declaration");
        }
        return true;
    }

    bool parse_doctype(std::string_view s, size_t& pos) {
        const size_t st = pos;
        pos += 9u;
        if (pos >= s.size() || !dtd_space(s[pos])) return fail(ErrorCode::InvalidSyntax, st, "missing space after <!DOCTYPE");
        while (pos < s.size() && dtd_space(s[pos])) ++pos;
        if (read_name(s, pos).empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid DOCTYPE name");
        while (pos < s.size() && dtd_space(s[pos])) ++pos;
        bool ext = false;
        if (!skip_external_id(s, pos, false, ext)) return fail(ErrorCode::InvalidSyntax, pos, "invalid ExternalID");
        while (pos < s.size() && dtd_space(s[pos])) ++pos;

        if (pos < s.size() && s[pos] == '[') {
            const size_t sub_st = ++pos;
            char q = 0; int ib = 0;
            while (pos < s.size()) {
                if (!q && s.substr(pos).starts_with("<!--")) {
                    const size_t ce = s.find("-->", pos + 4u);
                    if (ce == std::string_view::npos) return fail(ErrorCode::UnclosedComment, pos, "unterminated comment");
                    pos = ce + 3u; continue;
                }
                if (!q && s.substr(pos).starts_with("<?")) {
                    const size_t pe = s.find("?>", pos + 2u);
                    if (pe == std::string_view::npos) return fail(ErrorCode::UnexpectedEof, pos, "unterminated PI");
                    pos = pe + 2u; continue;
                }
                const char c = s[pos];
                if (q) { if (c == q) q = 0; }
                else if (c == '"' || c == '\'') q = c;
                else if (c == '[') ++ib;
                else if (c == ']') { if (ib == 0) break; --ib; }
                ++pos;
            }
            if (pos >= s.size() || s[pos] != ']') return fail(ErrorCode::UnexpectedEof, st, "unclosed '[' in DOCTYPE");
            const std::string_view isub = s.substr(sub_st, pos++ - sub_st);
            if (!parse_dtd_subset(isub, false, sub_st, 0u)) return false;
            while (pos < s.size() && dtd_space(s[pos])) ++pos;
        }
        return (pos < s.size() && s[pos] == '>') ? (++pos, true) : fail(ErrorCode::InvalidSyntax, pos, "expected '>'");
    }

    bool expand_attribute_value(std::string_view raw, bool non_cdata, std::string& out, size_t err_off, size_t depth = 0) {
        if (depth > 64u) return fail(ErrorCode::InvalidSyntax, err_off, "entity recursion depth exceeded");
        if (depth == 0) out.clear();
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c == '<') return fail(ErrorCode::InvalidSyntax, err_off, "literal '<' forbidden in attribute");
            if (c == '&') {
                if (i + 1u < raw.size() && raw[i + 1u] == '#') {
                    char dec[8]; char* dp = dec;
                    if (!decode_xml_numeric_ref(raw.data(), raw.size(), i, dp, true))
                        return fail(ErrorCode::InvalidEscape, err_off, "invalid numeric ref in attribute");
                    out.append(dec, static_cast<size_t>(dp - dec));
                    continue;
                }
                const size_t semi = raw.find(';', i + 1u);
                if (semi == std::string_view::npos) return fail(ErrorCode::InvalidEscape, err_off, "unterminated '&'");
                const std::string_view en = raw.substr(i + 1u, semi - (i + 1u));
                if (en == "lt")   { out.push_back('<');  i = semi + 1u; continue; }
                if (en == "gt")   { out.push_back('>');  i = semi + 1u; continue; }
                if (en == "amp")  { out.push_back('&');  i = semi + 1u; continue; }
                if (en == "quot") { out.push_back('"');  i = semi + 1u; continue; }
                if (en == "apos") { out.push_back('\''); i = semi + 1u; continue; }
                size_t np = 0;
                if (read_name(en, np).empty() || np != en.size()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity");
                const std::string key(en);
                auto it = general_entities_.find(key);
                if (it == general_entities_.end() || it->second.external || it->second.unparsed)
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared/external entity in attribute");
                if (!active_ges_.insert(key).second) return fail(ErrorCode::InvalidSyntax, err_off, "recursive entity");
                if (!charge(it->second.value.size() + 4u, err_off)) return false;
                const bool ok = expand_attribute_value(it->second.value, false, out, err_off, depth + 1u);
                active_ges_.erase(key);
                if (!ok) return false;
                i = semi + 1u;
                continue;
            }
            if (c == '\r') { if (depth == 0 && i + 1u < raw.size() && raw[i + 1u] == '\n') ++i; out.push_back(' '); ++i; }
            else if (c == '\n' || c == '\t') { out.push_back(' '); ++i; }
            else { out.push_back(c); ++i; }
        }
        if (depth == 0 && non_cdata) out = collapse_nmtokens_spaces(out);
        return true;
    }

    struct PendingText {
        std::string_view borrowed{};
        std::string owned{};
        bool has_borrowed = false, in_arena = false;
        bool empty() const noexcept { return !has_borrowed && owned.empty(); }
        void clear() noexcept { borrowed = {}; owned.clear(); has_borrowed = in_arena = false; }
        std::string& materialize() {
            if (has_borrowed && !in_arena) { owned.assign(borrowed); borrowed = {}; has_borrowed = false; }
            in_arena = true;
            return owned;
        }
    };

    void flush_text(uint32_t parent, PendingText& pending) {
        if (pending.empty()) return;
        if (!pending.in_arena && pending.has_borrowed) {
            const std::string_view sv = pending.borrowed;
            if (opts_.preserve_whitespace || sv.find_first_not_of(" \t\r\n") != std::string_view::npos) {
                tape_.emit_leaf(NodeKind::Text, parent, 0, 0, false,
                                static_cast<uint32_t>(sv.data() - src_.data()), static_cast<uint32_t>(sv.size()), false);
            }
            pending.clear();
            return;
        }
        if (opts_.preserve_whitespace || pending.owned.find_first_not_of(" \t\r\n") != std::string::npos) {
            const uint32_t voff = tape_.arena().append(pending.owned);
            tape_.emit_leaf(NodeKind::Text, parent, 0, 0, false, voff, static_cast<uint32_t>(pending.owned.size()), true);
        }
        pending.clear();
    }

    bool parse_content_fragment(std::string_view s, size_t& pos, uint32_t parent, uint32_t depth,
                                PendingText& pt, bool in_entity) {
        const bool from_src = (!in_entity && s.data() >= src_.data() && s.data() + s.size() <= src_.data() + src_.size());
        while (pos < s.size()) {
            if (s[pos] != '<' && s[pos] != '&') {
                const size_t st = pos;
                while (pos < s.size() && s[pos] != '<' && s[pos] != '&') ++pos;
                const std::string_view span = s.substr(st, pos - st);
                if (opts_.strict_xml && span.find("]]>") != std::string_view::npos)
                    return fail(ErrorCode::InvalidSyntax, st, "']]>' forbidden in character data");
                if (from_src && pt.empty() && span.find('\r') == std::string_view::npos) {
                    pt.borrowed = span; pt.has_borrowed = true; pt.in_arena = false;
                } else {
                    auto& dst = pt.materialize();
                    for (size_t i = 0; i < span.size(); ++i) {
                        if (span[i] == '\r') { dst.push_back('\n'); if (i + 1u < span.size() && span[i + 1u] == '\n') ++i; }
                        else dst.push_back(span[i]);
                    }
                }
                continue;
            }
            if (s[pos] == '&') {
                auto& dst = pt.materialize();
                if (pos + 1u < s.size() && s[pos + 1u] == '#') {
                    char dec[8]; char* dp = dec;
                    if (!decode_xml_numeric_ref(s.data(), s.size(), pos, dp, opts_.strict_xml))
                        return fail(ErrorCode::InvalidEscape, pos, "invalid numeric char ref");
                    dst.append(dec, static_cast<size_t>(dp - dec));
                    continue;
                }
                const size_t semi = s.find(';', pos + 1u);
                if (semi == std::string_view::npos) return fail(ErrorCode::InvalidEscape, pos, "unterminated '&'");
                const std::string_view en = s.substr(pos + 1u, semi - (pos + 1u));
                if (en == "lt")   { dst.push_back('<');  pos = semi + 1u; continue; }
                if (en == "gt")   { dst.push_back('>');  pos = semi + 1u; continue; }
                if (en == "amp")  { dst.push_back('&');  pos = semi + 1u; continue; }
                if (en == "quot") { dst.push_back('"');  pos = semi + 1u; continue; }
                if (en == "apos") { dst.push_back('\''); pos = semi + 1u; continue; }
                size_t np = 0;
                if (read_name(en, np).empty() || np != en.size()) return fail(ErrorCode::InvalidSyntax, pos, "invalid entity");
                const std::string key(en);
                auto it = general_entities_.find(key);
                if (it == general_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { pos = semi + 1u; continue; }
                    return fail(ErrorCode::InvalidSyntax, pos, "undeclared general entity");
                }
                if (it->second.unparsed) return fail(ErrorCode::InvalidSyntax, pos, "unparsed entity forbidden");
                if (it->second.external) { pos = semi + 1u; continue; }
                if (!active_ges_.insert(key).second) return fail(ErrorCode::InvalidSyntax, pos, "recursive entity");
                if (!charge(it->second.value.size() + 8u, pos)) return false;
                size_t sp = 0;
                const bool ok = parse_content_fragment(it->second.value, sp, parent, depth, pt, true);
                active_ges_.erase(key);
                if (!ok) return false;
                if (sp != it->second.value.size()) return fail(ErrorCode::InvalidSyntax, pos, "unbalanced markup in entity");
                pos = semi + 1u;
                continue;
            }
            if (pos + 1u < s.size() && s[pos + 1u] == '/') {
                return in_entity ? fail(ErrorCode::MismatchedTag, pos, "unmatched closing tag inside entity") : true;
            }
            if (s.substr(pos).starts_with("<!--")) { flush_text(parent, pt); if (!consume_comment(s, pos, parent, true)) return false; }
            else if (s.substr(pos).starts_with("<![CDATA[")) {
                flush_text(parent, pt);
                const size_t ce = s.find("]]>", pos + 9u);
                if (ce == std::string_view::npos) return fail(ErrorCode::UnclosedCData, pos, "unterminated CDATA");
                const std::string_view rcd = s.substr(pos + 9u, ce - (pos + 9u));
                if (from_src && rcd.find('\r') == std::string_view::npos) {
                    tape_.emit_leaf(NodeKind::CData, parent, 0, 0, false,
                                    static_cast<uint32_t>(rcd.data() - src_.data()), static_cast<uint32_t>(rcd.size()), false);
                } else {
                    const std::string norm = normalize_eol(rcd);
                    const uint32_t voff = tape_.arena().append(norm);
                    tape_.emit_leaf(NodeKind::CData, parent, 0, 0, false, voff, static_cast<uint32_t>(norm.size()), true);
                }
                pos = ce + 3u;
            } else if (s.substr(pos).starts_with("<?")) {
                flush_text(parent, pt);
                if (!consume_pi(s, pos, parent, true)) return false;
            } else if (pos + 1u < s.size() && s[pos + 1u] == '!') {
                return fail(ErrorCode::InvalidSyntax, pos, "unexpected '<!' inside content");
            } else {
                flush_text(parent, pt);
                if (!parse_element_tree(s, pos, parent, depth)) return false;
            }
        }
        return true;
    }

    bool parse_element_tree(std::string_view s, size_t& pos, uint32_t parent, uint32_t depth) {
        if (depth >= opts_.max_depth) return fail(ErrorCode::DepthLimitExceeded, pos, "XML element depth exceeded");
        const size_t lt = pos++;
        const std::string_view tag_name = read_name(s, pos);
        if (tag_name.empty() || !charge(tag_name.size() + sizeof(TapeNode), lt))
            return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, lt, "invalid element name") : false;

        const auto eit = attlists_.find(std::string(tag_name));
        const auto* eattrs = (eit != attlists_.end()) ? &eit->second : nullptr;
        std::vector<std::pair<std::string, std::string>> attrs;

        while (pos < s.size()) {
            const size_t ws = pos;
            while (pos < s.size() && dtd_space(s[pos])) ++pos;
            if (pos >= s.size()) return fail(ErrorCode::UnclosedTag, lt, "unclosed start tag");
            if (s[pos] == '>' || (s[pos] == '/' && pos + 1u < s.size() && s[pos + 1u] == '>')) break;
            if (pos == ws) return fail(ErrorCode::InvalidSyntax, pos, "missing whitespace between attributes");
            const std::string_view an = read_name(s, pos);
            if (an.empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid attribute name");
            for (const auto& [ex, _] : attrs) if (ex == an) return fail(ErrorCode::InvalidSyntax, pos, "duplicate XML attribute");
            while (pos < s.size() && dtd_space(s[pos])) ++pos;
            if (pos >= s.size() || s[pos] != '=') return fail(ErrorCode::InvalidSyntax, pos, "expected '='");
            ++pos;
            while (pos < s.size() && dtd_space(s[pos])) ++pos;
            std::string_view rv;
            if (!parse_quoted_literal(s, pos, rv)) return fail(ErrorCode::InvalidSyntax, pos, "expected quoted attribute");
            bool non_cd = false;
            if (eattrs) { auto ait = eattrs->find(std::string(an)); if (ait != eattrs->end()) non_cd = ait->second.non_cdata; }
            std::string nv;
            if (!expand_attribute_value(rv, non_cd, nv, pos)) return false;
            attrs.emplace_back(std::string(an), std::move(nv));
        }
        if (eattrs) {
            for (const auto& [dn, di] : *eattrs) {
                if (!di.has_default) continue;
                bool pres = false;
                for (const auto& [an, _] : attrs) if (an == dn) { pres = true; break; }
                if (!pres) attrs.emplace_back(dn, di.default_val);
            }
        }
        const bool self_close = (s[pos] == '/');
        pos += self_close ? 2u : 1u;

        bool k_arena = true; uint32_t k_off = 0;
        if (tag_name.data() >= src_.data() && tag_name.data() + tag_name.size() <= src_.data() + src_.size()) {
            k_off = static_cast<uint32_t>(tag_name.data() - src_.data()); k_arena = false;
        } else k_off = tape_.arena().append(tag_name);

        uint32_t ab_off = 0;
        const bool has_attrs = !attrs.empty();
        if (has_attrs) {
            const auto cnt = static_cast<uint32_t>(attrs.size());
            size_t tot = 4u;
            for (const auto& [k, v] : attrs) tot += 8u + k.size() + v.size();
            if (!charge(tot, lt)) return false;
            char* dst = tape_.arena().alloc_raw(tot, ab_off);
            std::memcpy(dst, &cnt, 4u);
            char* cur = dst + 4u;
            for (const auto& [k, v] : attrs) {
                const auto kl = static_cast<uint32_t>(k.size()), vl = static_cast<uint32_t>(v.size());
                std::memcpy(cur, &kl, 4u); std::memcpy(cur + 4u, &vl, 4u);
                std::memcpy(cur + 8u, k.data(), kl); std::memcpy(cur + 8u + kl, v.data(), vl);
                cur += 8u + kl + vl;
            }
        }
        const uint32_t eidx = tape_.open_container(
            NodeKind::Element, parent, k_off, static_cast<uint32_t>(tag_name.size()), k_arena,
            has_attrs, 0u, has_attrs, ab_off);
        if (self_close) { tape_.close_container(eidx); return true; }

        PendingText pt;
        if (!parse_content_fragment(s, pos, eidx, depth + 1u, pt, false)) return false;
        flush_text(eidx, pt);
        if (pos + 2u >= s.size() || s[pos] != '<' || s[pos + 1u] != '/')
            return fail(ErrorCode::UnclosedTag, pos, "unclosed XML element at EOF");
        const size_t clt = pos; pos += 2u;
        const std::string_view cn = read_name(s, pos);
        while (pos < s.size() && dtd_space(s[pos])) ++pos;
        if (cn != tag_name || pos >= s.size() || s[pos] != '>')
            return fail(cn.empty() || pos >= s.size() || s[pos] != '>' ? ErrorCode::InvalidSyntax : ErrorCode::MismatchedTag,
                        clt, "mismatched or malformed closing tag");
        ++pos;
        tape_.close_container(eidx);
        return true;
    }

    TapeBuilder& tape_;
    const ParseOptions& opts_;
    size_t budget_;
    std::string_view src_;
    bool (*valid_name_)(std::string_view) noexcept = nullptr;
    bool standalone_yes_ = false, has_external_subset_ = false;
    std::unordered_map<std::string, EntityDef> param_entities_, general_entities_;
    std::unordered_map<std::string, std::unordered_map<std::string, AttrDefInfo>> attlists_;
    std::unordered_set<std::string> active_pes_, active_ges_;
    Error err_{ErrorCode::Ok, 0, {}};
};

} // namespace flexser::xml::detail
