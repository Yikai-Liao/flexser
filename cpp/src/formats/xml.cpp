// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/xml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/utf8_dfa.hpp>
#include <stria/stria.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flexser::xml {
namespace {

template <typename V>
using StrMap = stria::flat_map<std::string, V, stria::Hash<std::string_view>, std::equal_to<>>;
using StrSet = stria::flat_set<std::string, stria::Hash<std::string_view>, std::equal_to<>>;

using core::markup::detail::ascii_ieq;
using core::markup::detail::is_valid_xml_char_ref;
using core::markup::detail::sniff_xml_decl_encoding;
using core::markup::detail::valid_enc_name;
using core::markup::detail::xml_space;

constexpr void skip_ws(std::string_view s, size_t& p) noexcept {
    while (p < s.size() && xml_space(s[p])) ++p;
}
[[nodiscard]] constexpr bool req_ws(std::string_view s, size_t& p) noexcept {
    if (p >= s.size() || !xml_space(s[p])) return false;
    skip_ws(s, p);
    return true;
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

    bool is_u16 = false;
    bool le = true;
    bool has_u16_bom = false;
    size_t start = 0;
    if (n >= 2u && ((b[0] == 0xFFu && b[1] == 0xFEu) || (b[0] == 0xFEu && b[1] == 0xFFu))) {
        is_u16 = has_u16_bom = true;
        le = (b[0] == 0xFFu);
        start = 2u;
    } else if (n >= 4u && ((b[0] == 0x3Cu && b[1] == 0x00u && b[2] != 0x00u && b[3] == 0x00u) ||
                           (b[0] == 0x00u && b[1] == 0x3Cu && b[2] == 0x00u && b[3] != 0x00u))) {
        is_u16 = true;
        le = (b[0] == 0x3Cu);
    }

    if (is_u16) {
        if (((n - start) & 1u) != 0u)
            return Error{ErrorCode::InvalidUtf8, n - 1u, "odd byte length in UTF-16 XML"};
        out_transcoded.clear();
        out_transcoded.reserve(n);
        auto rd16 = [&](size_t o) noexcept -> uint16_t {
            return static_cast<uint16_t>(le ? (b[o] | (b[o + 1u] << 8)) : ((b[o] << 8) | b[o + 1u]));
        };
        for (size_t i = start; i < n; i += 2u) {
            uint32_t cp = rd16(i);
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i + 2u >= n) return Error{ErrorCode::InvalidUtf8, i, "truncated UTF-16 surrogate"};
                const uint32_t lo = rd16(i + 2u);
                if (lo < 0xDC00u || lo > 0xDFFFu) return Error{ErrorCode::InvalidUtf8, i, "unpaired high surrogate"};
                i += 2u;
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                return Error{ErrorCode::InvalidUtf8, i, "unpaired low surrogate"};
            }
            char tmp[4];
            char* p = tmp;
            if (!is_valid_xml_char_ref(cp) || !escape::append_u32_utf8_checked(p, cp))
                return Error{is_valid_xml_char_ref(cp) ? ErrorCode::InvalidUtf8 : ErrorCode::InvalidSyntax, i, "invalid UTF-16 XML char"};
            out_transcoded.append(tmp, static_cast<size_t>(p - tmp));
        }
        const std::string_view enc = sniff_xml_decl_encoding(out_transcoded);
        if (!has_u16_bom && enc.empty()) return Error{ErrorCode::InvalidSyntax, 0, "UTF-16 XML lacks BOM"};
        if (!enc.empty() && (!valid_enc_name(enc) ||
            !(ascii_ieq(enc, "utf-16") || (le && ascii_ieq(enc, "utf-16le")) || (!le && ascii_ieq(enc, "utf-16be"))))) {
            return Error{ErrorCode::InvalidSyntax, 0, "encoding conflicts with UTF-16 stream"};
        }
        out_view = out_transcoded;
        return {};
    }

    std::string_view sv = raw_input;
    const bool has_utf8_bom = flexser::detail::strip_utf8_bom(sv) > 0;
    const std::string_view enc = sniff_xml_decl_encoding(sv);
    if (!enc.empty()) {
        if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, 0, "invalid XML encoding name"};
        if (has_utf8_bom && !ascii_ieq(enc, "utf-8"))
            return Error{ErrorCode::InvalidSyntax, 3, "encoding conflicts with UTF-8 BOM"};
        const bool is_lat1 = ascii_ieq(enc, "iso-8859-1") || ascii_ieq(enc, "latin1");
        if (!has_utf8_bom && is_lat1 &&
            std::any_of(sv.begin(), sv.end(), [](char ch) { return static_cast<uint8_t>(ch) >= 0x80u; })) {
            out_transcoded.clear();
            out_transcoded.reserve(sv.size() + 64u);
            for (char ch : sv) {
                const auto uc = static_cast<uint8_t>(ch);
                if (uc < 0x80u) {
                    out_transcoded.push_back(ch);
                } else {
                    out_transcoded.push_back(static_cast<char>(0xC0u | (uc >> 6)));
                    out_transcoded.push_back(static_cast<char>(0x80u | (uc & 0x3Fu)));
                }
            }
            out_view = out_transcoded;
            return {};
        }
        if (ascii_ieq(enc, "us-ascii") || ascii_ieq(enc, "ascii")) {
            for (size_t i = 0; i < sv.size(); ++i)
                if (static_cast<uint8_t>(sv[i]) >= 0x80u)
                    return Error{ErrorCode::InvalidUtf8, i, "non-ASCII byte in US-ASCII XML"};
        } else if (!ascii_ieq(enc, "utf-8") && !is_lat1) {
            return Error{ErrorCode::InvalidSyntax, 0, "unsupported XML encoding"};
        }
    }
    out_view = raw_input;
    return {};
}

using core::markup::detail::validate_xml_decl;

struct EntityDef {
    std::string value;
    bool external = false;
    bool unparsed = false;
};

struct AttrDefInfo {
    bool non_cdata = false;
    bool has_default = false;
    std::string default_val;
};

class NativeDtdProcessor {
public:
    NativeDtdProcessor(TapeBuilder& tape, const ParseOptions& opts, size_t raw_size)
        : tape_(tape), opts_(opts),
          budget_(raw_size + std::min<size_t>(raw_size, 128u * 1024u) * 64u + 1024u * 1024u) {}

    [[nodiscard]] static std::string normalize_eol(std::string_view raw) {
        std::string out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') {
                out.push_back('\n');
                if (i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
            } else {
                out.push_back(raw[i]);
            }
        }
        return out;
    }

    [[nodiscard]] Result<void> parse_document(
        std::string_view sv, size_t bom_off,
        bool (*valid_name_fn)(std::string_view) noexcept,
        Result<void> (*char_check_fn)(std::string_view, const ParseOptions&)) {
        valid_name_ = valid_name_fn;
        if (auto rc = char_check_fn(sv, opts_); !rc) {
            Error e = rc.error();
            e.offset += bom_off;
            return e;
        }
        src_ = sv;
        size_t pos = 0;
        if (sv.starts_with("<?xml") && sv.size() > 5u && (xml_space(sv[5]) || sv[5] == '?')) {
            const size_t ep = sv.find("?>", 5u);
            if (ep == std::string_view::npos)
                return Error{ErrorCode::UnexpectedEof, bom_off, "unterminated XML declaration"};
            if (opts_.strict_xml && !validate_xml_decl(sv.substr(5u, ep - 5u), standalone_yes_))
                return Error{ErrorCode::InvalidSyntax, bom_off, "malformed XML declaration"};
            pos = ep + 2u;
        }

        auto fail_bom = [&]() -> Error {
            err_.offset += bom_off;
            return err_;
        };

        bool saw_doctype = false;
        while (pos < sv.size()) {
            skip_ws(sv, pos);
            if (pos >= sv.size()) break;
            if (sv[pos] != '<') return Error{ErrorCode::InvalidSyntax, bom_off + pos, "unexpected char in XML prolog"};
            int mr = try_consume_misc(sv, pos, 0u, true);
            if (mr < 0) return fail_bom();
            if (mr > 0) continue;
            if (sv.substr(pos).starts_with("<!DOCTYPE")) {
                if (saw_doctype) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "duplicate DOCTYPE"};
                saw_doctype = true;
                if (!parse_doctype(sv, pos)) return fail_bom();
                continue;
            }
            break;
        }

        if (pos >= sv.size() || sv[pos] != '<' ||
            (pos + 1u < sv.size() && (sv[pos + 1u] == '!' || sv[pos + 1u] == '?' || sv[pos + 1u] == '/'))) {
            return Error{ErrorCode::InvalidSyntax, bom_off + pos, "missing root element"};
        }
        if (!parse_element_tree(sv, pos, 0u, 0u)) return fail_bom();

        while (pos < sv.size()) {
            skip_ws(sv, pos);
            if (pos >= sv.size()) break;
            const int mr = try_consume_misc(sv, pos, 0u, true);
            if (mr < 0) return fail_bom();
            if (mr == 0) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "trailing content after root"};
        }
        tape_.finish();
        return {};
    }

private:
    bool fail(ErrorCode c, size_t off, const char* msg) noexcept {
        err_ = Error{c, off, msg};
        return false;
    }

    bool charge(size_t n, size_t off) noexcept {
        if (n > budget_) return fail(ErrorCode::InputTooLarge, off, "XML expansion budget exceeded");
        budget_ -= n;
        return true;
    }

    std::string_view read_name(std::string_view s, size_t& p) const noexcept {
        const size_t st = p;
        while (p < s.size() && !xml_space(s[p]) &&
               std::string_view(">/=?[]()|,*+;%&\"'").find(s[p]) == std::string_view::npos) ++p;
        const std::string_view nm = s.substr(st, p - st);
        if (nm.empty() || !valid_name_(nm)) {
            p = st;
            return {};
        }
        return nm;
    }

    std::string_view read_ref_name(std::string_view s, size_t pos, size_t& after_semi) const noexcept {
        const size_t semi = s.find(';', pos + 1u);
        if (semi == std::string_view::npos) return {};
        size_t np = pos + 1u;
        const std::string_view nm = read_name(s, np);
        if (nm.empty() || np != semi) return {};
        after_semi = semi + 1u;
        return nm;
    }

    bool decode_char_ref(std::string_view s, size_t& pos, std::string& dst, bool strict, size_t err_off) {
        char dec[8];
        char* dp = dec;
        if (!escape::decode_numeric_char_ref<is_valid_xml_char_ref>(s.data(), s.size(), pos, dp, strict))
            return fail(ErrorCode::InvalidEscape, err_off, "invalid numeric char ref");
        dst.append(dec, static_cast<size_t>(dp - dec));
        return true;
    }

    static bool decode_builtin_entity(std::string_view en, std::string& dst) {
        char c = 0;
        if (en == "lt") c = '<';
        else if (en == "gt") c = '>';
        else if (en == "amp") c = '&';
        else if (en == "quot") c = '"';
        else if (en == "apos") c = '\'';
        else return false;
        dst.push_back(c);
        return true;
    }

    int try_consume_misc(std::string_view s, size_t& pos, uint32_t parent, bool emit_dom) {
        if (s.substr(pos).starts_with("<!--")) {
            const size_t st = pos;
            const size_t end = s.find("-->", pos + 4u);
            if (end == std::string_view::npos) return fail(ErrorCode::UnclosedComment, st, "unterminated comment") ? 1 : -1;
            const std::string_view body = s.substr(pos + 4u, end - (pos + 4u));
            if (opts_.strict_xml && (body.ends_with('-') || body.find("--") != std::string_view::npos))
                return fail(ErrorCode::InvalidSyntax, st, "XML comment contains '--'") ? 1 : -1;
            if (emit_dom && opts_.preserve_comments) {
                const std::string norm = normalize_eol(body);
                tape_.emit_leaf(NodeKind::Comment, parent, 0, 0, false,
                                tape_.arena().append(norm), static_cast<uint32_t>(norm.size()), true);
            }
            pos = end + 3u;
            return 1;
        }
        if (s.substr(pos).starts_with("<?")) {
            const size_t st = pos;
            const size_t end = s.find("?>", pos + 2u);
            if (end == std::string_view::npos) return fail(ErrorCode::UnexpectedEof, st, "unterminated PI") ? 1 : -1;
            size_t p = pos + 2u;
            const std::string_view target = read_name(s, p);
            if (target.empty() || ascii_ieq(target, "xml") || (p < end && !xml_space(s[p])))
                return fail(ErrorCode::InvalidSyntax, st, "invalid PI target") ? 1 : -1;
            skip_ws(s, p);
            if (emit_dom && opts_.preserve_comments) {
                const std::string norm = normalize_eol(s.substr(p, end - p));
                tape_.emit_leaf(NodeKind::PI, parent,
                                tape_.arena().append(target), static_cast<uint32_t>(target.size()), true,
                                tape_.arena().append(norm), static_cast<uint32_t>(norm.size()), true);
            }
            pos = end + 2u;
            return 1;
        }
        return 0;
    }

    static bool parse_quoted_literal(std::string_view s, size_t& p, std::string_view& out_lit) noexcept {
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
        std::string_view lit;
        if (s.substr(p).starts_with("SYSTEM")) {
            p += 6u;
            if (!req_ws(s, p) || !parse_quoted_literal(s, p, lit)) return false;
            return found = has_external_subset_ = true;
        }
        if (s.substr(p).starts_with("PUBLIC")) {
            p += 6u;
            if (!req_ws(s, p) || !parse_quoted_literal(s, p, lit)) return false;
            for (char c : lit) {
                if (c != ' ' && c != '\r' && c != '\n' && static_cast<uint8_t>((c | 0x20) - 'a') >= 26u &&
                    static_cast<uint8_t>(c - '0') > 9u &&
                    std::string_view("-'()+,./:=?;!*#@$_%").find(c) == std::string_view::npos)
                    return false;
            }
            const size_t ws = p;
            skip_ws(s, p);
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                if (p == ws || !parse_quoted_literal(s, p, lit)) return false;
            } else if (!allow_pub_only) {
                return false;
            }
            return found = has_external_subset_ = true;
        }
        return true;
    }

    bool build_entity_value(std::string_view raw, bool from_pe, std::string& out, size_t err_off) {
        out.clear();
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c == '%') {
                size_t next = 0;
                const std::string_view pn = from_pe ? read_ref_name(raw, i, next) : std::string_view{};
                if (pn.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE ref");
                auto it = param_entities_.find(pn);
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) {
                        i = next;
                        continue;
                    }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared PE");
                }
                if (!charge(it->second.value.size() + 1u, err_off)) return false;
                out.append(it->second.value);
                i = next;
            } else if (c == '&' && i + 1u < raw.size() && raw[i + 1u] == '#') {
                if (!decode_char_ref(raw, i, out, true, err_off)) return false;
            } else if (c == '&') {
                size_t next = 0;
                if (read_ref_name(raw, i, next).empty())
                    return fail(ErrorCode::InvalidSyntax, err_off, "malformed entity ref");
                out.append(raw.substr(i, next - i));
                i = next;
            } else if (c == '\r') {
                out.push_back('\n');
                i += (i + 1u < raw.size() && raw[i + 1u] == '\n') ? 2u : 1u;
            } else {
                out.push_back(c);
                ++i;
            }
        }
        return true;
    }

    bool parse_entity_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 8u;
        if (!req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ENTITY");
        bool is_pe = false;
        if (p < s.size() && s[p] == '%') {
            is_pe = true;
            ++p;
            if (!req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "malformed PE decl");
        }
        const std::string_view ename = read_name(s, p);
        if (ename.empty() || !req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity name");

        EntityDef def{};
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
            std::string_view lit;
            if (!parse_quoted_literal(s, p, lit) || !build_entity_value(lit, from_pe, def.value, err_off)) return false;
        } else {
            bool ext_ok = false;
            if (!skip_external_id(s, p, false, ext_ok) || !ext_ok)
                return fail(ErrorCode::InvalidSyntax, err_off, "expected entity value");
            def.external = true;
            const size_t ws = p;
            skip_ws(s, p);
            if (!is_pe && s.substr(p).starts_with("NDATA")) {
                p += 5u;
                if (ws == p - 5u || !req_ws(s, p) || read_name(s, p).empty())
                    return fail(ErrorCode::InvalidSyntax, err_off, "invalid NDATA");
                def.unparsed = true;
            }
        }
        skip_ws(s, p);
        if (p >= s.size() || s[p++] != '>') return fail(ErrorCode::InvalidSyntax, err_off, "unclosed <!ENTITY>");
        (is_pe ? param_entities_ : general_entities_).try_emplace(std::string(ename), std::move(def));
        return true;
    }

    bool parse_attlist_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 9u;
        if (!req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ATTLIST");
        const std::string_view elem_name = read_name(s, p);
        if (elem_name.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST element");
        auto& elem_map = attlists_[std::string(elem_name)];

        for (;;) {
            const size_t wb = p;
            skip_ws(s, p);
            if (p < s.size() && s[p] == '>') {
                ++p;
                return true;
            }
            if (p == wb || (!from_pe && p < s.size() && s[p] == '%'))
                return fail(ErrorCode::InvalidSyntax, err_off, "malformed ATTLIST");
            const std::string_view aname = read_name(s, p);
            if (aname.empty() || !req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST attr");

            bool non_cdata = true;
            if (s.substr(p).starts_with("CDATA") && p + 5u < s.size() && xml_space(s[p + 5u])) {
                non_cdata = false;
                p += 5u;
            } else if (p < s.size() && s[p] == '(') {
                for (++p; p < s.size() && s[p] != ')'; ++p)
                    if (s[p] == '<' || s[p] == '"' || s[p] == '\'')
                        return fail(ErrorCode::InvalidSyntax, err_off, "bad enum in ATTLIST");
                if (p >= s.size()) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '('");
                ++p;
            } else {
                const std::string_view tn = read_name(s, p);
                if (tn == "NOTATION") {
                    if (!req_ws(s, p) || p >= s.size() || s[p++] != '(')
                        return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
                    const size_t rp = s.find(')', p);
                    if (rp == std::string_view::npos) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '('");
                    p = rp + 1u;
                } else if (tn != "ID" && tn != "IDREF" && tn != "IDREFS" && tn != "ENTITY" &&
                           tn != "ENTITIES" && tn != "NMTOKEN" && tn != "NMTOKENS") {
                    return fail(ErrorCode::InvalidSyntax, err_off, "unknown attribute type");
                }
            }

            if (!req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space before DefaultDecl");
            AttrDefInfo info{non_cdata, false, {}};
            if (s.substr(p).starts_with("#REQUIRED")) {
                p += 9u;
            } else if (s.substr(p).starts_with("#IMPLIED")) {
                p += 8u;
            } else {
                if (s.substr(p).starts_with("#FIXED")) {
                    p += 6u;
                    if (!req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after #FIXED");
                }
                std::string_view dlit;
                if (!parse_quoted_literal(s, p, dlit) || dlit.find('<') != std::string_view::npos ||
                    !expand_attribute_value(dlit, info.non_cdata, info.default_val, err_off))
                    return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, err_off, "bad default literal") : false;
                info.has_default = true;
            }
            elem_map.try_emplace(std::string(aname), std::move(info));
        }
    }

    bool parse_generic_markup_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        const bool is_elem = s.substr(p).starts_with("<!ELEMENT");
        const bool is_not  = !is_elem && s.substr(p).starts_with("<!NOTATION");
        p += 9u;
        if ((!is_elem && !is_not) || !req_ws(s, p) || read_name(s, p).empty() || p >= s.size() || !xml_space(s[p]))
            return fail(ErrorCode::InvalidSyntax, err_off, "invalid DTD declaration");
        if (is_not) {
            skip_ws(s, p);
            bool ext_ok = false;
            if (!skip_external_id(s, p, true, ext_ok) || !ext_ok)
                return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
            skip_ws(s, p);
            return (p < s.size() && s[p] == '>') ? (++p, true) : fail(ErrorCode::InvalidSyntax, err_off, "unclosed NOTATION");
        }
        int paren = 0;
        char q = 0;
        while (p < s.size()) {
            const char c = s[p++];
            if (q) {
                if (c == q) q = 0;
            } else if (c == '"' || c == '\'') {
                q = c;
            } else if (!from_pe && c == '%') {
                return fail(ErrorCode::InvalidSyntax, err_off, "PE inside <!ELEMENT>");
            } else if (c == '(') {
                ++paren;
            } else if (c == ')' && --paren < 0) {
                return fail(ErrorCode::InvalidSyntax, err_off, "unmatched ')'");
            } else if (c == '>' && paren == 0) {
                return true;
            }
        }
        return fail(ErrorCode::UnexpectedEof, err_off, "unterminated <!ELEMENT>");
    }

    bool parse_dtd_subset(std::string_view sub, bool from_pe, size_t err_off, size_t pe_depth) {
        if (pe_depth > 64u) return fail(ErrorCode::InvalidSyntax, err_off, "PE recursion limit exceeded");
        for (size_t p = 0; p < sub.size();) {
            skip_ws(sub, p);
            if (p >= sub.size()) break;
            if (sub[p] == '%') {
                size_t next = 0;
                const std::string_view pn = read_ref_name(sub, p, next);
                if (pn.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE ref");
                auto it = param_entities_.find(pn);
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { p = next; continue; }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared PE");
                }
                if (it->second.external) { has_external_subset_ = true; p = next; continue; }
                std::string key(pn);
                if (!active_pes_.insert(key).second || !charge(it->second.value.size() + 8u, err_off))
                    return fail(ErrorCode::InvalidSyntax, err_off, "recursive or excessive PE");
                const std::string val_copy = it->second.value;
                const bool ok = parse_dtd_subset(val_copy, true, err_off, pe_depth + 1u);
                active_pes_.erase(key);
                if (!ok) return false;
                p = next;
                continue;
            }
            const int mr = try_consume_misc(sub, p, 0u, false);
            if (mr < 0) return false;
            if (mr > 0) continue;
            if (sub.substr(p).starts_with("<!ENTITY")) {
                if (!parse_entity_decl(sub, p, from_pe, err_off)) return false;
            } else if (sub.substr(p).starts_with("<!ATTLIST")) {
                if (!parse_attlist_decl(sub, p, from_pe, err_off)) return false;
            } else if (sub.substr(p).starts_with("<!ELEMENT") || sub.substr(p).starts_with("<!NOTATION")) {
                if (!parse_generic_markup_decl(sub, p, from_pe, err_off)) return false;
            } else if (from_pe && sub.substr(p).starts_with("<![")) {
                p += 3u;
                skip_ws(sub, p);
                const bool inc = sub.substr(p).starts_with("INCLUDE");
                const bool ign = !inc && sub.substr(p).starts_with("IGNORE");
                if (!inc && !ign) return fail(ErrorCode::InvalidSyntax, err_off, "bad conditional section");
                p += inc ? 7u : 6u;
                skip_ws(sub, p);
                if (p >= sub.size() || sub[p++] != '[') return fail(ErrorCode::InvalidSyntax, err_off, "expected '['");
                if (inc) {
                    const size_t close = sub.rfind("]]>");
                    if (close == std::string_view::npos || close < p ||
                        !parse_dtd_subset(sub.substr(p, close - p), true, err_off, pe_depth + 1u))
                        return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, err_off, "unclosed INCLUDE") : false;
                    p = close + 3u;
                } else {
                    int d = 1;
                    while (p + 2u < sub.size() && d > 0) {
                        if (sub.substr(p, 3u) == "<![") { ++d; p += 3u; }
                        else if (sub.substr(p, 3u) == "]]>") { --d; p += 3u; }
                        else ++p;
                    }
                    if (d != 0) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed IGNORE");
                }
            } else {
                return fail(ErrorCode::InvalidSyntax, err_off, "malformed DTD declaration");
            }
        }
        return true;
    }

    bool parse_doctype(std::string_view s, size_t& pos) {
        const size_t st = pos;
        pos += 9u;
        if (!req_ws(s, pos) || read_name(s, pos).empty()) return fail(ErrorCode::InvalidSyntax, st, "invalid DOCTYPE");
        skip_ws(s, pos);
        bool ext = false;
        if (!skip_external_id(s, pos, false, ext)) return fail(ErrorCode::InvalidSyntax, pos, "invalid ExternalID");
        skip_ws(s, pos);
        if (pos < s.size() && s[pos] == '[') {
            const size_t sub_st = ++pos;
            char q = 0;
            int ib = 0;
            while (pos < s.size()) {
                if (!q && (s.substr(pos).starts_with("<!--") || s.substr(pos).starts_with("<?"))) {
                    const bool is_c = (s[pos + 1u] == '!');
                    const size_t ce = s.find(is_c ? "-->" : "?>", pos + (is_c ? 4u : 2u));
                    if (ce == std::string_view::npos)
                        return fail(is_c ? ErrorCode::UnclosedComment : ErrorCode::UnexpectedEof, pos, "unterminated misc");
                    pos = ce + (is_c ? 3u : 2u);
                    continue;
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
            skip_ws(s, pos);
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
                    if (!decode_char_ref(raw, i, out, true, err_off)) return false;
                    continue;
                }
                if (raw.find(';', i + 1u) == std::string_view::npos)
                    return fail(ErrorCode::InvalidEscape, err_off, "unterminated '&'");
                size_t next = 0;
                const std::string_view en = read_ref_name(raw, i, next);
                if (en.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity");
                if (decode_builtin_entity(en, out)) { i = next; continue; }
                auto it = general_entities_.find(en);
                if (it == general_entities_.end() || it->second.external || it->second.unparsed)
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared/external entity in attribute");
                std::string key(en);
                if (!active_ges_.insert(key).second || !charge(it->second.value.size() + 4u, err_off))
                    return fail(ErrorCode::InvalidSyntax, err_off, "recursive entity");
                const bool ok = expand_attribute_value(it->second.value, false, out, err_off, depth + 1u);
                active_ges_.erase(key);
                if (!ok) return false;
                i = next;
                continue;
            }
            if (c == '\r') {
                if (depth == 0 && i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
                out.push_back(' ');
            } else {
                out.push_back((c == '\n' || c == '\t') ? ' ' : c);
            }
            ++i;
        }
        if (depth == 0 && non_cdata) {
            std::string col;
            col.reserve(out.size());
            bool in_sp = true;
            for (char ch : out) {
                if (ch != ' ') { col.push_back(ch); in_sp = false; }
                else if (!in_sp) { col.push_back(' '); in_sp = true; }
            }
            if (!col.empty() && col.back() == ' ') col.pop_back();
            out = std::move(col);
        }
        return true;
    }

    struct PendingText {
        std::string_view borrowed{};
        std::string owned{};
        bool has_borrowed = false;
        bool in_arena = false;
        bool empty() const noexcept { return !has_borrowed && owned.empty(); }
        void clear() noexcept {
            borrowed = {};
            owned.clear();
            has_borrowed = false;
            in_arena = false;
        }
        std::string& materialize() {
            if (has_borrowed && !in_arena) {
                owned.assign(borrowed);
                borrowed = {};
                has_borrowed = false;
            }
            in_arena = true;
            return owned;
        }
    };

    void flush_text(uint32_t parent, PendingText& pt) {
        if (pt.empty()) return;
        const std::string_view sv = (!pt.in_arena && pt.has_borrowed) ? pt.borrowed : std::string_view(pt.owned);
        if (opts_.preserve_whitespace || sv.find_first_not_of(" \t\r\n") != std::string_view::npos) {
            const bool arena = pt.in_arena || !pt.has_borrowed;
            const uint32_t voff = arena ? tape_.arena().append(sv) : static_cast<uint32_t>(sv.data() - src_.data());
            tape_.emit_leaf(NodeKind::Text, parent, 0, 0, false, voff, static_cast<uint32_t>(sv.size()), arena);
        }
        pt.clear();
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
                    return fail(ErrorCode::InvalidSyntax, st, "']]>' forbidden in text");
                if (from_src && pt.empty() && span.find('\r') == std::string_view::npos) {
                    pt.borrowed = span;
                    pt.has_borrowed = true;
                    pt.in_arena = false;
                } else {
                    pt.materialize().append(normalize_eol(span));
                }
                continue;
            }
            if (s[pos] == '&') {
                auto& dst = pt.materialize();
                if (pos + 1u < s.size() && s[pos + 1u] == '#') {
                    if (!decode_char_ref(s, pos, dst, opts_.strict_xml, pos)) return false;
                    continue;
                }
                if (s.find(';', pos + 1u) == std::string_view::npos)
                    return fail(ErrorCode::InvalidEscape, pos, "unterminated '&'");
                size_t next = 0;
                const std::string_view en = read_ref_name(s, pos, next);
                if (en.empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid entity");
                if (decode_builtin_entity(en, dst)) { pos = next; continue; }
                auto it = general_entities_.find(en);
                if (it == general_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { pos = next; continue; }
                    return fail(ErrorCode::InvalidSyntax, pos, "undeclared general entity");
                }
                if (it->second.unparsed) return fail(ErrorCode::InvalidSyntax, pos, "unparsed entity forbidden");
                if (it->second.external) { pos = next; continue; }
                std::string key(en);
                if (!active_ges_.insert(key).second || !charge(it->second.value.size() + 8u, pos))
                    return fail(ErrorCode::InvalidSyntax, pos, "recursive entity");
                size_t sp = 0;
                const bool ok = parse_content_fragment(it->second.value, sp, parent, depth, pt, true);
                active_ges_.erase(key);
                if (!ok || sp != it->second.value.size())
                    return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, pos, "unbalanced entity") : false;
                pos = next;
                continue;
            }
            if (pos + 1u < s.size() && s[pos + 1u] == '/')
                return in_entity ? fail(ErrorCode::MismatchedTag, pos, "closing tag in entity") : true;
            flush_text(parent, pt);
            const int mr = try_consume_misc(s, pos, parent, true);
            if (mr < 0) return false;
            if (mr > 0) continue;
            if (s.substr(pos).starts_with("<![CDATA[")) {
                const size_t ce = s.find("]]>", pos + 9u);
                if (ce == std::string_view::npos) return fail(ErrorCode::UnclosedCData, pos, "unterminated CDATA");
                const std::string_view rcd = s.substr(pos + 9u, ce - (pos + 9u));
                const bool zero_cp = (from_src && rcd.find('\r') == std::string_view::npos);
                const std::string norm = zero_cp ? std::string{} : normalize_eol(rcd);
                const std::string_view vsv = zero_cp ? rcd : std::string_view(norm);
                const uint32_t voff = zero_cp ? static_cast<uint32_t>(rcd.data() - src_.data()) : tape_.arena().append(vsv);
                tape_.emit_leaf(NodeKind::CData, parent, 0, 0, false, voff, static_cast<uint32_t>(vsv.size()), !zero_cp);
                pos = ce + 3u;
            } else if (pos + 1u < s.size() && s[pos + 1u] == '!') {
                return fail(ErrorCode::InvalidSyntax, pos, "unexpected '<!'");
            } else if (!parse_element_tree(s, pos, parent, depth)) {
                return false;
            }
        }
        return true;
    }

    bool parse_element_tree(std::string_view s, size_t& pos, uint32_t parent, uint32_t depth) {
        if (depth >= opts_.max_depth) return fail(ErrorCode::DepthLimitExceeded, pos, "XML depth exceeded");
        const size_t lt = pos++;
        const std::string_view tag_name = read_name(s, pos);
        if (tag_name.empty() || !charge(tag_name.size() + sizeof(TapeNode), lt))
            return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, lt, "invalid element name") : false;

        const auto eit = attlists_.find(tag_name);
        const auto* eattrs = (eit != attlists_.end()) ? &eit->second : nullptr;
        std::vector<std::pair<std::string, std::string>> attrs;

        while (pos < s.size()) {
            const size_t ws = pos;
            skip_ws(s, pos);
            if (pos >= s.size()) return fail(ErrorCode::UnclosedTag, lt, "unclosed start tag");
            if (s[pos] == '>' || (s[pos] == '/' && pos + 1u < s.size() && s[pos + 1u] == '>')) break;
            if (pos == ws) return fail(ErrorCode::InvalidSyntax, pos, "missing whitespace between attributes");
            const std::string_view an = read_name(s, pos);
            if (an.empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid attribute name");
            for (const auto& [ex, _] : attrs)
                if (ex == an) return fail(ErrorCode::InvalidSyntax, pos, "duplicate attribute");
            skip_ws(s, pos);
            if (pos >= s.size() || s[pos++] != '=') return fail(ErrorCode::InvalidSyntax, pos, "expected '='");
            skip_ws(s, pos);
            std::string_view rv;
            if (!parse_quoted_literal(s, pos, rv)) return fail(ErrorCode::InvalidSyntax, pos, "expected quoted attribute");
            bool non_cd = false;
            if (eattrs) {
                auto ait = eattrs->find(an);
                if (ait != eattrs->end()) non_cd = ait->second.non_cdata;
            }
            std::string nv;
            if (!expand_attribute_value(rv, non_cd, nv, pos)) return false;
            attrs.emplace_back(std::string(an), std::move(nv));
        }
        if (eattrs) {
            for (const auto& [dn, di] : *eattrs) {
                if (di.has_default && std::none_of(attrs.begin(), attrs.end(), [&](const auto& kv) { return kv.first == dn; }))
                    attrs.emplace_back(dn, di.default_val);
            }
        }
        const bool self_close = (s[pos] == '/');
        pos += self_close ? 2u : 1u;

        const bool k_in_src = (tag_name.data() >= src_.data() && tag_name.data() + tag_name.size() <= src_.data() + src_.size());
        const uint32_t k_off = k_in_src ? static_cast<uint32_t>(tag_name.data() - src_.data()) : tape_.arena().append(tag_name);

        uint32_t ab_off = 0;
        const bool has_attrs = !attrs.empty();
        if (has_attrs) {
            const auto cnt = static_cast<uint32_t>(attrs.size());
            size_t tot = 4u;
            for (const auto& [k, v] : attrs) tot += 8u + k.size() + v.size();
            if (!charge(tot, lt)) return false;
            char* cur = tape_.arena().alloc_raw(tot, ab_off);
            std::memcpy(cur, &cnt, 4u);
            cur += 4u;
            for (const auto& [k, v] : attrs) {
                const auto kl = static_cast<uint32_t>(k.size());
                const auto vl = static_cast<uint32_t>(v.size());
                std::memcpy(cur, &kl, 4u);
                std::memcpy(cur + 4u, &vl, 4u);
                std::memcpy(cur + 8u, k.data(), kl);
                std::memcpy(cur + 8u + kl, v.data(), vl);
                cur += 8u + kl + vl;
            }
        }
        const uint32_t eidx = tape_.open_container(
            NodeKind::Element, parent, k_off, static_cast<uint32_t>(tag_name.size()), !k_in_src,
            has_attrs, 0u, has_attrs, ab_off);
        if (self_close) {
            tape_.close_container(eidx);
            return true;
        }

        PendingText pt;
        if (!parse_content_fragment(s, pos, eidx, depth + 1u, pt, false)) return false;
        flush_text(eidx, pt);
        if (pos + 2u >= s.size() || s[pos] != '<' || s[pos + 1u] != '/')
            return fail(ErrorCode::UnclosedTag, pos, "unclosed XML element at EOF");
        const size_t clt = pos;
        pos += 2u;
        const std::string_view cn = read_name(s, pos);
        skip_ws(s, pos);
        if (cn != tag_name || pos >= s.size() || s[pos] != '>')
            return fail((cn.empty() || pos >= s.size() || s[pos] != '>') ? ErrorCode::InvalidSyntax : ErrorCode::MismatchedTag,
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
    bool standalone_yes_ = false;
    bool has_external_subset_ = false;
    StrMap<EntityDef> param_entities_{};
    StrMap<EntityDef> general_entities_{};
    StrMap<StrMap<AttrDefInfo>> attlists_{};
    StrSet active_pes_{};
    StrSet active_ges_{};
    Error err_{ErrorCode::Ok, 0, {}};
};

[[nodiscard]] Result<void> parse_xml_dtd_fallback(
    Document& doc, std::string_view raw_input, const ParseOptions& opts,
    bool (*valid_name_fn)(std::string_view) noexcept,
    Result<void> (*char_check_fn)(std::string_view, const ParseOptions&)) {
    std::string transcoded;
    std::string_view active_view;
    if (auto enc_res = normalize_xml_encoding(raw_input, transcoded, active_view); !enc_res) return enc_res.error();
    if (!transcoded.empty()) {
        doc.attach_owned_input(std::move(transcoded));
        active_view = doc.raw_input();
    }
    const size_t bom_off = flexser::detail::strip_utf8_bom(active_view);
    TapeBuilder tb(doc, Format::Xml, active_view.data(), active_view.size(), (active_view.size() / 24u) + 32u);
    NativeDtdProcessor proc(tb, opts, raw_input.size());
    return proc.parse_document(active_view, bom_off, valid_name_fn, char_check_fn);
}

} // namespace

namespace detail {
Result<void> parse_xml_into(Document& doc, std::string_view input, ParseOptions opts) {
    return core::markup::detail::parse_markup_dom_hwy(doc, input, opts, Format::Xml, &parse_xml_dtd_fallback);
}
} // namespace detail

} // namespace flexser::xml
