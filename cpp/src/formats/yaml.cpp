// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/yaml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace flexser::yaml {
namespace detail {

namespace {

[[nodiscard]] constexpr bool yaml_ws(char c) noexcept {
    return c == ' ' || c == '\t';
}

[[nodiscard]] constexpr NodeKind classify_yaml_number_kind(std::string_view s) noexcept {
    std::string_view u = s;
    if (!u.empty() && (u.front() == '+' || u.front() == '-')) u.remove_prefix(1u);
    if (u.empty()) return NodeKind::String;
    if (u.size() > 2u && u[0] == '0' && (u[1] == 'x' || u[1] == 'o')) {
        const int base = (u[1] == 'x') ? 16 : 8;
        for (char c : u.substr(2u)) {
            const int d = escape::hex_nibble(c);
            if (d < 0 || d >= base) return NodeKind::String;
        }
        return NodeKind::Int;
    }
    size_t i = 0;
    auto dec = [&]() noexcept {
        const size_t st = i;
        while (i < u.size() && static_cast<uint8_t>(u[i] - '0') <= 9u) ++i;
        return i > st;
    };
    const bool lead = dec();
    if (lead && i == u.size()) return NodeKind::Int;
    bool mant = lead;
    if (i < u.size() && u[i] == '.') {
        if (i == 0 && u.size() == 4u &&
            (u == ".inf" || u == ".Inf" || u == ".INF" || s == ".nan" || s == ".NaN" || s == ".NAN")) {
            return NodeKind::Float;
        }
        ++i;
        mant = dec() || mant;
    }
    if (mant && i < u.size() && (u[i] == 'e' || u[i] == 'E')) {
        ++i;
        if (i < u.size() && (u[i] == '+' || u[i] == '-')) ++i;
        mant = dec();
    }
    return (mant && i == u.size()) ? NodeKind::Float : NodeKind::String;
}

[[nodiscard]] FLEXSER_AINLINE NodeKind classify_yaml_core_slow(std::string_view s) noexcept {
    const char c0 = s.front();
    if (c0 == 'n' || c0 == 'N') {
        if (s.size() != 4u) return NodeKind::String;
        return (s == "null" || s == "Null" || s == "NULL") ? NodeKind::Null : NodeKind::String;
    }
    if (c0 == 't' || c0 == 'T') {
        return (s.size() == 4u && (s == "true" || s == "True" || s == "TRUE")) ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == 'f' || c0 == 'F') {
        return (s.size() == 5u && (s == "false" || s == "False" || s == "FALSE")) ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == '~') return (s.size() == 1u) ? NodeKind::Null : NodeKind::String;
    if (c0 == '+' || c0 == '-' || c0 == '.') return classify_yaml_number_kind(s);
    return NodeKind::String;
}

[[nodiscard]] constexpr bool is_yaml_true_sv(std::string_view s) noexcept {
    return s.size() == 4u && (s[0] == 't' || s[0] == 'T');
}

[[nodiscard]] inline bool decode_yaml_dq_escape(
    std::string_view s, size_t& i, std::string& out, bool& escaped_newline) {
    escaped_newline = false;
    if (i >= s.size()) return false;
    const char c = s[i++];
    if (c == '\n' || c == '\r') {
        if (c == '\r' && i < s.size() && s[i] == '\n') ++i;
        while (i < s.size() && yaml_ws(s[i])) ++i;
        escaped_newline = true;
        return true;
    }
    switch (c) {
        case '0':  out.push_back('\0'); return true;
        case 'a':  out.push_back(static_cast<char>(0x07u)); return true;
        case 'b':  out.push_back('\b'); return true;
        case 't': case '\t': out.push_back('\t'); return true;
        case 'n':  out.push_back('\n'); return true;
        case 'v':  out.push_back(static_cast<char>(0x0Bu)); return true;
        case 'f':  out.push_back('\f'); return true;
        case 'r':  out.push_back('\r'); return true;
        case 'e':  out.push_back(static_cast<char>(0x1Bu)); return true;
        case ' ':  out.push_back(' '); return true;
        case '"':  out.push_back('"'); return true;
        case '/':  out.push_back('/'); return true;
        case '\\': out.push_back('\\'); return true;
        case 'N':  { const char u[2] = {char(0xC2u), char(0x85u)}; out.append(u, 2u); return true; }
        case '_':  { const char u[2] = {char(0xC2u), char(0xA0u)}; out.append(u, 2u); return true; }
        case 'L':  { const char u[3] = {char(0xE2u), char(0x80u), char(0xA8u)}; out.append(u, 3u); return true; }
        case 'P':  { const char u[3] = {char(0xE2u), char(0x80u), char(0xA9u)}; out.append(u, 3u); return true; }
        case 'x': {
            uint32_t cp = 0;
            if (i + 2u > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, 2u, cp)) return false;
            i += 2u;
            if (cp <= 0x7Fu) { out.push_back(static_cast<char>(cp)); return true; }
            char u8[4]; char* ep = u8;
            if (!escape::append_u32_utf8_checked(ep, cp)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        case 'u': {
            char u8[4]; char* ep = u8;
            if (!escape::detail::decode_u16_escape(s.data(), s.size(), i, ep)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        case 'U': {
            uint32_t cp = 0;
            if (i + 8u > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, 8u, cp)) return false;
            i += 8u;
            char u8[4]; char* ep = u8;
            if (!escape::append_u32_utf8_checked(ep, cp)) return false;
            out.append(u8, static_cast<size_t>(ep - u8));
            return true;
        }
        default: return false;
    }
}

} // namespace

NodeKind classify_yaml_core_scalar(std::string_view s) noexcept {
    if (s.empty()) return NodeKind::Null;
    const uint8_t c0 = static_cast<uint8_t>(s.front());
    if (static_cast<uint8_t>(c0 - '0') <= 9u) {
        size_t i = 1u;
        while (i < s.size() && static_cast<uint8_t>(s[i] - '0') <= 9u) ++i;
        return (i == s.size()) ? NodeKind::Int : classify_yaml_number_kind(s);
    }
    return classify_yaml_core_slow(s);
}

YamlLexSession::YamlLexSession(std::string_view raw_input, bool validate_utf8, StringArena& arena)
    : raw_input_(raw_input), validate_utf8_(validate_utf8), arena_(arena) {
    tag_handles_[0] = TagHandle{"!", "!"};
    tag_handles_[1] = TagHandle{"!!", "tag:yaml.org,2002:"};
    num_tag_handles_ = 2u;
}

Error YamlLexSession::normalize_error(Error e) const noexcept {
    if (validate_utf8_ && !src_.empty()) {
        size_t bad = 0;
        if (!utf8::validate(src_, &bad)) {
            return Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in YAML"};
        }
    }
    return e;
}

bool YamlLexSession::check_bom_and_prolog(Error& out_err) {
    if (raw_input_.size() >= 2u) {
        const auto b0 = static_cast<uint8_t>(raw_input_[0]);
        const auto b1 = static_cast<uint8_t>(raw_input_[1]);
        if ((b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu)) {
            out_err = Error{ErrorCode::InvalidUtf8, 0u, "UTF-16 BOM unsupported in YAML stream"};
            return false;
        }
    }
    src_ = raw_input_;
    bom_ = flexser::detail::strip_utf8_bom(src_);
    safe_end_ = (src_.size() >= 64u) ? (src_.data() + src_.size() - 64u) : src_.data();
    budget_ = src_.size() + std::min<size_t>(src_.size(), 128u * 1024u) * 64u + 1024u * 1024u;

    const size_t bad_ctrl = simd::find_forbidden_block_ctrl(src_.data(), src_.size());
    if (bad_ctrl < src_.size()) {
        return fail(out_err, ErrorCode::InvalidSyntax, bad_ctrl, "forbidden control byte in YAML");
    }

    bool saw_yaml = false;
    bool saw_any = false;
    for (;;) {
        skip_blank_and_comments();
        if (eof()) {
            return !saw_any || fail(out_err, ErrorCode::InvalidSyntax, pos_, "YAML directives require '---'");
        }
        if (at_doc_start_marker()) {
            pos_ += 3u;
            skip_inline_ws();
            if (!eof() && src_[pos_] == '#') skip_to_eol();
            return true;
        }
        if (at_line_start() && peek() == '%') {
            saw_any = true;
            const size_t doff = pos_++;
            const size_t ns = pos_;
            while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
            const std::string_view dn = src_.substr(ns, pos_ - ns);
            if (dn == "YAML") {
                if (saw_yaml) return fail(out_err, ErrorCode::InvalidSyntax, doff, "duplicate %YAML directive");
                saw_yaml = true;
                skip_inline_ws();
                const size_t vs = pos_;
                while (!eof() && ((peek() >= '0' && peek() <= '9') || peek() == '.')) ++pos_;
                const std::string_view ver = src_.substr(vs, pos_ - vs);
                if (ver.size() < 3u || ver[0] != '1' || ver[1] != '.')
                    return fail(out_err, ErrorCode::InvalidSyntax, vs, "unsupported %YAML version");
                skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                if (!eof() && !consume_newline())
                    return fail(out_err, ErrorCode::InvalidSyntax, pos_, "trailing garbage on %YAML");
            } else if (dn == "TAG") {
                skip_inline_ws();
                const size_t hs = pos_;
                if (peek() != '!') return fail(out_err, ErrorCode::InvalidSyntax, pos_, "invalid %TAG handle");
                ++pos_;
                while (!eof() && !yaml_ws(peek()) && peek() != '!' && peek() != '\n' && peek() != '\r') ++pos_;
                if (peek() == '!') ++pos_;
                const std::string_view handle = src_.substr(hs, pos_ - hs);
                skip_inline_ws();
                const size_t ps = pos_;
                while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                const std::string_view prefix = src_.substr(ps, pos_ - ps);
                if (prefix.empty()) return fail(out_err, ErrorCode::InvalidSyntax, ps, "missing %TAG prefix");
                bool updated = false;
                for (size_t ti = 0; ti < num_tag_handles_; ++ti) {
                    if (tag_handles_[ti].handle == handle) { tag_handles_[ti].prefix = prefix; updated = true; break; }
                }
                if (!updated && num_tag_handles_ < tag_handles_.size()) {
                    tag_handles_[num_tag_handles_++] = TagHandle{handle, prefix};
                }
                skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                if (!eof() && !consume_newline())
                    return fail(out_err, ErrorCode::InvalidSyntax, pos_, "trailing garbage on %TAG");
            } else {
                skip_to_eol();
                (void)consume_newline();
            }
            continue;
        }
        return !saw_any || fail(out_err, ErrorCode::InvalidSyntax, pos_, "expected '---' after YAML directives");
    }
}

bool YamlLexSession::finish_stream(Error& out_err) {
    if (!eof()) {
        if (at_doc_end_marker()) {
            pos_ += 3u;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!eof() && !consume_newline())
                return fail(out_err, ErrorCode::InvalidSyntax, pos_, "invalid characters after '...'");
        }
        for (;;) {
            skip_blank_and_comments();
            if (eof()) break;
            if (at_doc_end_marker()) {
                pos_ += 3u;
                skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                if (!eof() && !consume_newline())
                    return fail(out_err, ErrorCode::InvalidSyntax, pos_, "bad '...'");
                continue;
            }
            return fail(out_err, ErrorCode::InvalidSyntax, pos_, "unexpected trailing content or multiple YAML documents");
        }
    }
    if (validate_utf8_ && saw_non_ascii_) {
        size_t bad = 0;
        if (!utf8::validate(src_, &bad)) {
            out_err = Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in YAML"};
            return false;
        }
    }
    return true;
}

int YamlLexSession::current_column() const noexcept {
    size_t p = pos_;
    while (p > 0 && src_[p - 1u] != '\n' && src_[p - 1u] != '\r') --p;
    return static_cast<int>(pos_ - p);
}

bool YamlLexSession::at_line_start() const noexcept {
    return pos_ == 0 || src_[pos_ - 1u] == '\n' || src_[pos_ - 1u] == '\r';
}

bool YamlLexSession::at_doc_start_marker() const noexcept {
    return at_line_start() && pos_ + 3u <= src_.size() &&
           src_[pos_] == '-' && src_[pos_ + 1u] == '-' && src_[pos_ + 2u] == '-' &&
           (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || src_[pos_ + 3u] == '\n' || src_[pos_ + 3u] == '\r');
}

bool YamlLexSession::at_doc_end_marker() const noexcept {
    return at_line_start() && pos_ + 3u <= src_.size() &&
           src_[pos_] == '.' && src_[pos_ + 1u] == '.' && src_[pos_ + 2u] == '.' &&
           (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || src_[pos_ + 3u] == '\n' || src_[pos_ + 3u] == '\r');
}

void YamlLexSession::skip_inline_ws() noexcept {
    while (!eof() && yaml_ws(src_[pos_])) ++pos_;
}

void YamlLexSession::skip_to_eol() noexcept {
    const char* const b = src_.data();
    const size_t n = src_.size();
    constexpr uint64_t kOnes = 0x0101010101010101ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    while (pos_ + 8u <= n) {
        const uint64_t w = flexser::detail::load_u64_le(b + pos_);
        if ((w & kHi) != 0ULL) saw_non_ascii_ = true;
        const uint64_t xlf = w ^ (kOnes * 0x0Au);
        const uint64_t xcr = w ^ (kOnes * 0x0Du);
        const uint64_t m = (((xlf - kOnes) & ~xlf) | ((xcr - kOnes) & ~xcr)) & kHi;
        if (m != 0ULL) { pos_ += static_cast<size_t>(std::countr_zero(m) >> 3); return; }
        pos_ += 8u;
    }
    while (pos_ < n && b[pos_] != '\n' && b[pos_] != '\r') {
        if (static_cast<uint8_t>(b[pos_]) >= 0x80u) saw_non_ascii_ = true;
        ++pos_;
    }
}

bool YamlLexSession::consume_newline() noexcept {
    if (eof()) return false;
    if (src_[pos_] == '\r') { ++pos_; if (!eof() && src_[pos_] == '\n') ++pos_; return true; }
    if (src_[pos_] == '\n') { ++pos_; return true; }
    return false;
}

void YamlLexSession::skip_blank_and_comments() noexcept {
    for (;;) {
        const size_t lh = pos_;
        while (!eof() && yaml_ws(src_[pos_])) ++pos_;
        if (eof()) return;
        if (src_[pos_] == '#') { skip_to_eol(); if (!consume_newline()) return; continue; }
        if (src_[pos_] == '\n' || src_[pos_] == '\r') { (void)consume_newline(); continue; }
        if (lh == 0 || src_[lh - 1u] == '\n' || src_[lh - 1u] == '\r') pos_ = lh;
        return;
    }
}

void YamlLexSession::skip_flow_ws() noexcept {
    for (;;) {
        while (!eof() && (yaml_ws(src_[pos_]) || src_[pos_] == '\n' || src_[pos_] == '\r')) ++pos_;
        if (!eof() && src_[pos_] == '#') { skip_to_eol(); continue; }
        return;
    }
}

bool YamlLexSession::advance_to_block_token(int& out_col, Error& err, int min_tab_free_indent) {
    skip_blank_and_comments();
    if (eof()) { out_col = -1; return true; }
    if (at_line_start()) {
        const size_t ls = pos_;
        while (!eof() && src_[pos_] == ' ') ++pos_;
        if (!eof() && src_[pos_] == '\t') {
            const int sp = static_cast<int>(pos_ - ls);
            size_t p = pos_;
            while (p < src_.size() && yaml_ws(src_[p])) ++p;
            if (p < src_.size() && src_[p] != '\n' && src_[p] != '\r' && src_[p] != '#') {
                if (sp <= min_tab_free_indent || src_[p] == '-' || src_[p] == '?' || src_[p] == ':') {
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "tabs cannot be used for YAML block indentation");
                }
            }
        }
        out_col = static_cast<int>(pos_ - ls);
        return true;
    }
    skip_inline_ws();
    out_col = current_column();
    return true;
}

bool YamlLexSession::starts_block_mapping_at_pos() const noexcept {
    if (eof()) return false;
    const char c0 = src_[pos_];
    if (c0 == '-' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                      src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) return false;
    if (c0 == '?' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                      src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) return true;
    if (c0 == '[' || c0 == '{' || c0 == '|' || c0 == '>') return false;
    size_t p = pos_;
    if (c0 == '"' || c0 == '\'') {
        const char q = src_[p++];
        while (p < src_.size() && src_[p] != '\n' && src_[p] != '\r') {
            if (src_[p] == '\\' && q == '"' && p + 1u < src_.size()) { p += 2u; continue; }
            if (src_[p] == '\'' && q == '\'' && p + 1u < src_.size() && src_[p + 1u] == '\'') { p += 2u; continue; }
            if (src_[p] == q) {
                ++p;
                while (p < src_.size() && yaml_ws(src_[p])) ++p;
                return p < src_.size() && src_[p] == ':' &&
                       (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || src_[p + 1u] == '\n' || src_[p + 1u] == '\r');
            }
            ++p;
        }
        return false;
    }
    while (p < src_.size() && src_[p] != '\n' && src_[p] != '\r') {
        if (src_[p] == '#' && p > pos_ && yaml_ws(src_[p - 1u])) return false;
        if (src_[p] == ':' && (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) ||
                               src_[p + 1u] == '\n' || src_[p + 1u] == '\r')) return true;
        ++p;
    }
    return false;
}

bool YamlLexSession::parse_properties(YamlNodeProps& props, bool in_flow, Error& err) {
    props.offset = pos_;
    for (int iter = 0; iter < 2; ++iter) {
        skip_inline_ws();
        if (in_flow) {
            while (!eof() && (peek() == '\n' || peek() == '\r' || peek() == '#')) {
                if (peek() == '#') skip_to_eol();
                (void)consume_newline();
                skip_inline_ws();
            }
        }
        if (peek() == '&' && props.anchor.empty()) {
            const size_t aoff = pos_++, st = pos_;
            while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
                   peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') ++pos_;
            if (pos_ == st) return fail(err, ErrorCode::InvalidSyntax, aoff, "empty YAML anchor name");
            props.anchor = src_.substr(st, pos_ - st);
            saw_non_ascii_ = true;
            continue;
        }
        if (peek() == '!' && props.tag.empty()) {
            const size_t toff = pos_++;
            saw_non_ascii_ = true;
            auto store_arena_tag = [&](std::string_view pfx, std::string_view sfx) -> YamlTagRef {
                scratch_str_.assign(pfx);
                scratch_str_.append(sfx);
                const uint32_t aoff = arena_.append(scratch_str_);
                return YamlTagRef{{}, aoff, static_cast<uint32_t>(scratch_str_.size())};
            };
            if (peek() == '<') {
                ++pos_;
                const size_t us = pos_;
                while (!eof() && peek() != '>' && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                if (peek() != '>' || pos_ == us) return fail(err, ErrorCode::InvalidSyntax, toff, "malformed verbatim tag");
                props.tag = YamlTagRef{src_.substr(us, pos_ - us), 0u, 0u};
                ++pos_;
            } else {
                const size_t ts = pos_;
                while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
                       peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') {
                    if (peek() == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                          src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) break;
                    ++pos_;
                }
                const std::string_view rest = src_.substr(ts, pos_ - ts);
                if (rest.empty()) {
                    props.tag = YamlTagRef{"!", 0u, 0u};
                } else if (rest.front() == '!') {
                    std::string_view pfx = "tag:yaml.org,2002:";
                    for (size_t ti = 0; ti < num_tag_handles_; ++ti) {
                        if (tag_handles_[ti].handle == "!!") { pfx = tag_handles_[ti].prefix; break; }
                    }
                    props.tag = store_arena_tag(pfx, rest.substr(1u));
                } else {
                    const size_t b2 = rest.find('!');
                    if (b2 != std::string_view::npos) {
                        const std::string_view hname = src_.substr(toff, b2 + 2u);
                        std::string_view pfx{};
                        bool found = false;
                        for (size_t ti = 0; ti < num_tag_handles_; ++ti) {
                            if (tag_handles_[ti].handle == hname) { pfx = tag_handles_[ti].prefix; found = true; break; }
                        }
                        if (!found) return fail(err, ErrorCode::InvalidSyntax, toff, "undeclared YAML %TAG handle");
                        props.tag = store_arena_tag(pfx, rest.substr(b2 + 1u));
                    } else {
                        props.tag = YamlTagRef{src_.substr(toff, pos_ - toff), 0u, 0u};
                    }
                }
            }
            continue;
        }
        break;
    }
    return true;
}

bool YamlLexSession::parse_alias_name(std::string_view& out_name, size_t& out_off, Error& err) {
    out_off = pos_++;
    const size_t st = pos_;
    while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
           peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') {
        if (peek() == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                              src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                              src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == '}')) break;
        ++pos_;
    }
    out_name = src_.substr(st, pos_ - st);
    if (out_name.empty()) return fail(err, ErrorCode::InvalidSyntax, out_off, "empty YAML alias");
    return true;
}

uint32_t YamlLexSession::register_anchor(
    std::string_view name, uint32_t dom_tape_idx, size_t src_pos, int parent_indent, bool in_flow, bool open) {
    const uint64_t w0 = flexser::detail::pack_first8(name.data(), std::min<size_t>(name.size(), 8u));
    for (size_t i = 0; i < anchors_.size(); ++i) {
        if (anchors_[i].name_w0 == w0 && flexser::detail::fast_eq(anchors_[i].name, name)) {
            anchors_[i] = AnchorRec{name, w0, dom_tape_idx, src_pos, parent_indent, in_flow, open};
            return static_cast<uint32_t>(i);
        }
    }
    const auto idx = static_cast<uint32_t>(anchors_.size());
    anchors_.push_back(AnchorRec{name, w0, dom_tape_idx, src_pos, parent_indent, in_flow, open});
    return idx;
}

const YamlLexSession::AnchorRec* YamlLexSession::find_anchor(std::string_view name, uint32_t* out_idx) const noexcept {
    const uint64_t w0 = flexser::detail::pack_first8(name.data(), std::min<size_t>(name.size(), 8u));
    for (size_t i = anchors_.size(); i > 0u; --i) {
        const auto& r = anchors_[i - 1u];
        if (r.name_w0 == w0 && flexser::detail::fast_eq(r.name, name)) {
            if (out_idx) *out_idx = static_cast<uint32_t>(i - 1u);
            return &r;
        }
    }
    return nullptr;
}

bool YamlLexSession::parse_quoted_scalar(
    char q, int min_cont_indent, bool in_flow, YamlScalarTok& out, Error& err) {
    const size_t q_open = pos_++;
    const size_t raw_start = pos_;
    const char* const b = src_.data();
    const size_t n = src_.size();
    constexpr uint64_t kOnes = 0x0101010101010101ULL;
    constexpr uint64_t kHi   = 0x8080808080808080ULL;
    const uint64_t qb = kOnes * static_cast<uint8_t>(q);
    while (pos_ + 8u <= n) {
        const uint64_t w = flexser::detail::load_u64_le(b + pos_);
        if ((w & kHi) != 0ULL) saw_non_ascii_ = true;
        const uint64_t xq = w ^ qb;
        uint64_t m = ((xq - kOnes) & ~xq & kHi) | ((w - kOnes * 0x20u) & ~w & kHi);
        if (q == '"') {
            const uint64_t xb = w ^ (kOnes * 0x5Cu);
            m |= ((xb - kOnes) & ~xb & kHi);
        }
        if (m != 0ULL) {
            pos_ += static_cast<size_t>(std::countr_zero(m) >> 3);
            break;
        }
        pos_ += 8u;
    }
    if (pos_ < n && b[pos_] == q && !(q == '\'' && pos_ + 1u < n && b[pos_ + 1u] == '\'')) {
        const size_t qc = pos_++;
        out = YamlScalarTok{src_.substr(raw_start, qc - raw_start), NodeKind::String, false, false, false, false, bom_ + raw_start};
        return true;
    }

    scratch_str_.clear();
    bool multi_or_esc = false;

    while (!eof()) {
        const char c = src_[pos_];
        if (c == q) {
            if (q == '\'' && pos_ + 1u < src_.size() && src_[pos_ + 1u] == '\'') {
                if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                scratch_str_.push_back('\'');
                pos_ += 2u;
                continue;
            }
            const size_t qc = pos_++;
            if (!multi_or_esc) {
                out = YamlScalarTok{src_.substr(raw_start, qc - raw_start), NodeKind::String, false, false, false, false, bom_ + raw_start};
            } else {
                const uint32_t aoff = arena_.append(scratch_str_);
                out = YamlScalarTok{arena_.view(aoff, static_cast<uint32_t>(scratch_str_.size())), NodeKind::String, true, false, false, false, bom_ + raw_start};
            }
            return true;
        }
        if (c == '\\' && q == '"') {
            if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
            ++pos_;
            bool esc_nl = false;
            if (!decode_yaml_dq_escape(src_, pos_, scratch_str_, esc_nl))
                return fail(err, ErrorCode::InvalidEscape, q_open, "invalid escape in YAML string");
            if (esc_nl && !in_flow && (at_doc_start_marker() || at_doc_end_marker()))
                return fail(err, ErrorCode::InvalidSyntax, pos_, "document marker inside quoted string");
            continue;
        }
        if (c == '\n' || c == '\r') {
            if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
            while (!scratch_str_.empty() && yaml_ws(scratch_str_.back())) scratch_str_.pop_back();
            size_t empty_lines = 0;
            (void)consume_newline();
            for (;;) {
                const size_t ls = pos_;
                while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                if (pos_ == ls && (at_doc_start_marker() || at_doc_end_marker()))
                    return fail(err, ErrorCode::UnclosedQuote, q_open, "document marker inside unclosed quote");
                if (!eof() && (src_[pos_] == '\n' || src_[pos_] == '\r')) { ++empty_lines; (void)consume_newline(); continue; }
                if (!in_flow && min_cont_indent > 0 && static_cast<int>(pos_ - ls) < min_cont_indent)
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "under-indented multiline YAML quoted scalar");
                break;
            }
            if (empty_lines == 0) scratch_str_.push_back(' ');
            else scratch_str_.append(empty_lines, '\n');
            continue;
        }
        if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
        if (multi_or_esc) scratch_str_.push_back(c);
        ++pos_;
    }
    return fail(err, ErrorCode::UnclosedQuote, q_open, "unclosed YAML quoted scalar");
}

bool YamlLexSession::parse_block_scalar(int parent_indent, YamlScalarTok& out, Error& err) {
    const size_t hdr_off = pos_;
    const bool folded = (src_[pos_++] == '>');
    int chomp = 0;
    int exp_ind = 0;
    for (int k = 0; k < 2 && !eof(); ++k) {
        const char c = peek();
        if ((c == '-' || c == '+') && chomp == 0) { chomp = (c == '-') ? -1 : 1; ++pos_; }
        else if (c >= '1' && c <= '9' && exp_ind == 0) { exp_ind = c - '0'; ++pos_; }
        else break;
    }
    skip_inline_ws();
    if (!eof() && peek() != '\n' && peek() != '\r' && peek() != '#')
        return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid YAML block scalar header");
    if (!eof() && peek() == '#') {
        if (pos_ > hdr_off + 1u && !yaml_ws(src_[pos_ - 1u]))
            return fail(err, ErrorCode::InvalidSyntax, pos_, "missing space before '#' in block header");
        skip_to_eol();
    }
    (void)consume_newline();

    const int base_ind = (parent_indent < 0) ? 0 : parent_indent;
    const int min_ind = (exp_ind > 0) ? (base_ind + exp_ind) : (parent_indent + 1);
    int content_ind = (exp_ind > 0) ? min_ind : -1;
    int max_lead_sp = 0;
    blines_.clear();

    while (!eof()) {
        const size_t ls = pos_;
        while (!eof() && src_[pos_] == ' ') ++pos_;
        const int sp = static_cast<int>(pos_ - ls);
        if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = ls; break; }
        if (eof() || src_[pos_] == '\n' || src_[pos_] == '\r') {
            (void)consume_newline();
            if (content_ind < 0 && sp > max_lead_sp) max_lead_sp = sp;
            blines_.push_back(BLine{0u, 0u, sp, true, false});
            continue;
        }
        if (sp < min_ind || (content_ind >= 0 && sp < content_ind)) {
            if (src_[pos_] == '\t' && sp < min_ind)
                return fail(err, ErrorCode::InvalidSyntax, pos_, "tab indent in block scalar");
            pos_ = ls;
            break;
        }
        if (content_ind < 0) {
            content_ind = sp;
            if (max_lead_sp > content_ind)
                return fail(err, ErrorCode::InvalidSyntax, ls, "leading blank exceeds block scalar indent");
        }
        const size_t cb = ls + static_cast<size_t>(content_ind);
        skip_to_eol();
        const auto sl_len = static_cast<uint32_t>(pos_ - cb);
        const bool more = (sp > content_ind) || (sl_len > 0u && src_[cb] == '\t');
        (void)consume_newline();
        blines_.push_back(BLine{static_cast<uint32_t>(cb), sl_len, sp, false, more});
    }

    size_t last = blines_.size();
    while (last > 0 && blines_[last - 1u].blank) --last;
    scratch_str_.clear();
    if (last == 0) {
        if (chomp == 1) scratch_str_.append(blines_.size(), '\n');
    } else if (!folded) {
        for (size_t i = 0; i < last; ++i) {
            if (blines_[i].blank) {
                if (content_ind > 0 && blines_[i].sp > content_ind)
                    scratch_str_.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
            } else {
                scratch_str_.append(src_.data() + blines_[i].off, blines_[i].len);
            }
            if (i + 1u < last) scratch_str_.push_back('\n');
        }
        if (chomp >= 0) scratch_str_.push_back('\n');
        if (chomp == 1) {
            for (size_t i = last; i < blines_.size(); ++i) {
                if (content_ind > 0 && blines_[i].sp > content_ind)
                    scratch_str_.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
                scratch_str_.push_back('\n');
            }
        }
    } else {
        for (size_t i = 0; i < last;) {
            if (blines_[i].blank) { scratch_str_.push_back('\n'); ++i; continue; }
            scratch_str_.append(src_.data() + blines_[i].off, blines_[i].len);
            const bool pm = blines_[i].more;
            size_t j = i + 1u;
            size_t bcnt = 0;
            if (j >= last) break;
            while (j < last && blines_[j].blank && !(content_ind > 0 && blines_[j].sp > content_ind)) { ++bcnt; ++j; }
            const bool nm = (j < last) && (blines_[j].more || blines_[j].blank);
            if (pm || nm) scratch_str_.append(bcnt + 1u, '\n');
            else if (bcnt == 0) scratch_str_.push_back(' ');
            else scratch_str_.append(bcnt, '\n');
            i = j;
        }
        if (chomp >= 0) scratch_str_.push_back('\n');
        if (chomp == 1) scratch_str_.append(blines_.size() - last, '\n');
    }

    const uint32_t aoff = arena_.append(scratch_str_);
    out = YamlScalarTok{arena_.view(aoff, static_cast<uint32_t>(scratch_str_.size())), NodeKind::String, true, false, false, false, bom_ + hdr_off};
    return true;
}

bool YamlLexSession::parse_plain_scalar(
    int min_cont_indent, bool in_flow, bool stop_at_colon, YamlScalarTok& out, Error& err) {
    const size_t start = pos_;
    const char c0 = peek();
    if (c0 == '@' || c0 == '`' || c0 == ',' || c0 == '[' || c0 == ']' || c0 == '{' || c0 == '}')
        return fail(err, ErrorCode::InvalidSyntax, start, "invalid starting character for YAML plain scalar");

    auto scan_seg = [&](size_t& seg_end, bool& hit_colon) noexcept {
        hit_colon = false;
        const size_t seg_start = pos_;
        const char* const b = src_.data();
        const size_t n = src_.size();
        if (!in_flow) {
            constexpr uint64_t kOnes = 0x0101010101010101ULL;
            constexpr uint64_t kHi   = 0x8080808080808080ULL;
            while (pos_ + 8u <= n) {
                const uint64_t w = flexser::detail::load_u64_le(b + pos_);
                if ((w & kHi) != 0ULL) saw_non_ascii_ = true;
                const uint64_t xc = w ^ (kOnes * 0x3Au);
                const uint64_t xh = w ^ (kOnes * 0x23u);
                const uint64_t m = ((w - kOnes * 0x20u) & ~w & kHi) |
                                   (((xc - kOnes) & ~xc) & kHi) |
                                   (((xh - kOnes) & ~xh) & kHi);
                if (m != 0ULL) {
                    pos_ += static_cast<size_t>(std::countr_zero(m) >> 3);
                    break;
                }
                pos_ += 8u;
            }
        }
        while (!eof()) {
            const char c = src_[pos_];
            if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
            if (c == '\n' || c == '\r') break;
            if (c == '#' && pos_ > seg_start && yaml_ws(src_[pos_ - 1u])) break;
            if (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}')) break;
            if (c == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                             src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                             (in_flow && (src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == ']' || src_[pos_ + 1u] == '}')))) {
                hit_colon = true;
                break;
            }
            ++pos_;
        }
        seg_end = pos_;
        while (seg_end > seg_start && yaml_ws(src_[seg_end - 1u])) --seg_end;
    };

    size_t first_end = start;
    bool hit_colon = false;
    scan_seg(first_end, hit_colon);
    const std::string_view first_seg = src_.substr(start, first_end - start);
    if (first_seg.empty() || first_seg == "-")
        return fail(err, ErrorCode::InvalidSyntax, start, "invalid empty or '-' YAML plain scalar");
    if (stop_at_colon || hit_colon) {
        out = YamlScalarTok{first_seg, NodeKind::String, false, true, false, false, bom_ + start};
        return true;
    }

    scratch_str_.clear();
    bool is_multi = false;
    for (;;) {
        const size_t saved = pos_;
        if (!eof() && peek() == '#') break;
        if (!consume_newline()) break;
        size_t empty_lines = 0;
        int next_col = -1;
        for (;;) {
            const size_t lh = pos_;
            while (!eof() && src_[pos_] == ' ') ++pos_;
            const int sp = static_cast<int>(pos_ - lh);
            if (!eof() && src_[pos_] == '\t') {
                size_t p = pos_;
                while (p < src_.size() && yaml_ws(src_[p])) ++p;
                if (p < src_.size() && src_[p] != '\n' && src_[p] != '\r' && src_[p] != '#') {
                    if (!in_flow && sp < min_cont_indent)
                        return fail(err, ErrorCode::InvalidSyntax, pos_, "tab indent in multiline scalar");
                    while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                }
            }
            if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = saved; next_col = -1; break; }
            if (eof()) { pos_ = saved; next_col = -1; break; }
            if (src_[pos_] == '\n' || src_[pos_] == '\r') { ++empty_lines; (void)consume_newline(); continue; }
            if (src_[pos_] == '#') { pos_ = saved; next_col = -1; break; }
            next_col = sp;
            break;
        }
        if (next_col < 0 || (!in_flow && next_col < min_cont_indent)) { pos_ = saved; break; }
        if (in_flow && (peek() == ',' || peek() == '[' || peek() == ']' || peek() == '{' || peek() == '}')) { pos_ = saved; break; }
        if (!in_flow && (peek() == '-' || peek() == '?' || peek() == ':') &&
            (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
            pos_ = saved;
            break;
        }
        const size_t cs = pos_;
        size_t ce = cs;
        bool cc = false;
        scan_seg(ce, cc);
        if (cc || ce == cs) { pos_ = saved; break; }
        if (!is_multi) { is_multi = true; scratch_str_.assign(first_seg); }
        if (empty_lines == 0) scratch_str_.push_back(' ');
        else scratch_str_.append(empty_lines, '\n');
        scratch_str_.append(src_.substr(cs, ce - cs));
    }

    if (!is_multi) {
        out = YamlScalarTok{first_seg, NodeKind::String, false, true, false, false, bom_ + start};
    } else {
        const uint32_t aoff = arena_.append(scratch_str_);
        out = YamlScalarTok{arena_.view(aoff, static_cast<uint32_t>(scratch_str_.size())), NodeKind::String, true, true, false, false, bom_ + start};
    }
    return true;
}

bool YamlLexSession::apply_scalar_tag(
    YamlScalarTok& tok, const YamlTagRef& tag_ref, size_t off, Error& err) const noexcept {
    if (tag_ref.empty()) [[likely]] {
        tok.kind = tok.plain_style ? classify_yaml_core_scalar(tok.sv) : NodeKind::String;
        tok.is_merge_key = tok.plain_style && (tok.sv == "<<");
        tok.bool_val = (tok.kind == NodeKind::Bool) && is_yaml_true_sv(tok.sv);
        return true;
    }
    const std::string_view tag = tag_ref.arena_len ? arena_.view(tag_ref.arena_off, tag_ref.arena_len) : tag_ref.direct;
    if (tag == "!") {
        tok.kind = NodeKind::String;
        tok.is_merge_key = false;
        return true;
    }
    if (tag == "tag:yaml.org,2002:str") {
        tok.kind = NodeKind::String;
        tok.is_merge_key = false;
        return true;
    }
    if (tag == "tag:yaml.org,2002:merge") {
        tok.kind = NodeKind::String;
        tok.is_merge_key = (tok.sv == "<<");
        return true;
    }
    const NodeKind inf = classify_yaml_core_scalar(tok.sv);
    if (tag == "tag:yaml.org,2002:null") {
        if (inf != NodeKind::Null) return fail(err, ErrorCode::InvalidSyntax, off, "invalid !!null");
        tok.kind = NodeKind::Null;
        return true;
    }
    if (tag == "tag:yaml.org,2002:bool") {
        if (inf != NodeKind::Bool) return fail(err, ErrorCode::InvalidSyntax, off, "invalid !!bool");
        tok.kind = NodeKind::Bool;
        tok.bool_val = is_yaml_true_sv(tok.sv);
        return true;
    }
    if (tag == "tag:yaml.org,2002:int") {
        if (inf != NodeKind::Int) return fail(err, ErrorCode::InvalidSyntax, off, "invalid !!int");
        tok.kind = NodeKind::Int;
        return true;
    }
    if (tag == "tag:yaml.org,2002:float") {
        if (inf != NodeKind::Int && inf != NodeKind::Float)
            return fail(err, ErrorCode::InvalidSyntax, off, "invalid !!float");
        tok.kind = NodeKind::Float;
        return true;
    }
    if (tag.starts_with("tag:yaml.org,2002:")) {
        return fail(err, ErrorCode::InvalidSyntax, off, "unsupported YAML core tag");
    }
    tok.kind = NodeKind::String;
    return true;
}

bool YamlLexSession::validate_container_tag(
    NodeKind kind, const YamlTagRef& tag_ref, size_t off, Error& err) const noexcept {
    if (tag_ref.empty()) [[likely]] return true;
    const std::string_view tag = tag_ref.arena_len ? arena_.view(tag_ref.arena_off, tag_ref.arena_len) : tag_ref.direct;
    if (tag == "!") return true;
    if (kind == NodeKind::Array && tag == "tag:yaml.org,2002:seq") return true;
    if (kind == NodeKind::Object && tag == "tag:yaml.org,2002:map") return true;
    if (tag.starts_with("tag:yaml.org,2002:")) {
        return fail(err, ErrorCode::InvalidSyntax, off, "mismatched YAML core container tag");
    }
    return true;
}

namespace {

// Unified Single-Pass Arena-Backed YAML 1.2 DOM Engine (zero heap AST, zero whole-file fallback)
class YamlTapeEngine {
public:
    YamlTapeEngine(YamlLexSession& s, TapeBuilder& tb, core::FastKeyDedupTable& dedup)
        : s_(s), tb_(tb), emit_(tb, (s.src().size() / 3u) + 32u), dedup_(dedup) {}

    [[nodiscard]] bool run(Error& err) {
        int col = -1;
        if (!s_.advance_to_block_token(col, err)) return false;
        if (s_.eof() || s_.at_doc_end_marker()) {
            (void)emit_.emit_leaf(NodeKind::Null, 0u, 0u, 0u, false, static_cast<uint32_t>(s_.pos()), 0u, false, false);
            emit_.finish();
            return true;
        }
        if (!parse_block_node(0u, 0u, 0u, false, -1, true, 0u, err)) return false;
        emit_.finish();
        return true;
    }

private:
    struct DeferredMerge {
        uint32_t tape_idx = 0;
        int inline_doc_idx = -1;
    };

    [[nodiscard]] bool check_and_insert_map_key(
        uint32_t open_map_idx, core::ScopeKeyGuard& guard,
        uint32_t koff, uint32_t klen, bool karena, size_t err_off, Error& err) {
        const char* kptr = karena ? (tb_.arena().base() + koff) : (s_.base() + koff);
        const char* kend = karena ? (tb_.arena().base() + tb_.arena().size()) : s_.end();
        const auto res = guard.insert_unique(kptr, klen, kend, dedup_, dedup_init_, s_.src().size());
        if (res == core::KeyCheckResult::DuplicateExact) {
            err = Error{ErrorCode::InvalidSyntax, err_off, "duplicate YAML mapping key"};
            return false;
        }
        if (res == core::KeyCheckResult::PossibleLongDuplicate) {
            const std::string_view ksv(kptr, klen);
            if (emit_.has_open_child_key(open_map_idx, ksv, s_.base())) {
                err = Error{ErrorCode::InvalidSyntax, err_off, "duplicate YAML mapping key"};
                return false;
            }
        }
        return true;
    }

    FLEXSER_AINLINE void resolve_tok_span(const YamlScalarTok& tok, uint32_t& out_off, uint32_t& out_len, bool& out_arena) noexcept {
        out_len = static_cast<uint32_t>(tok.sv.size());
        out_arena = tok.in_arena;
        if (out_len == 0u) {
            out_off = static_cast<uint32_t>(tok.src_off - s_.bom());
        } else if (tok.in_arena) {
            out_off = static_cast<uint32_t>(tok.sv.data() - tb_.arena().base());
        } else {
            out_off = static_cast<uint32_t>(tok.sv.data() - s_.base());
        }
    }

    FLEXSER_AINLINE uint32_t emit_scalar_tok(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, const YamlScalarTok& tok) {
        if (tok.kind == NodeKind::Null) {
            return emit_.emit_leaf(
                NodeKind::Null, parent_idx, koff, klen, karena,
                static_cast<uint32_t>(tok.src_off - s_.bom()), 0u, false, false);
        }
        uint32_t voff = 0, vlen = 0;
        bool varena = false;
        resolve_tok_span(tok, voff, vlen, varena);
        return emit_.emit_leaf(tok.kind, parent_idx, koff, klen, karena, voff, vlen, varena, tok.bool_val);
    }

    // 64B Highway SIMD fast-path for clean `key: val\n` runs inside any block mapping!
    [[nodiscard]] FLEXSER_AINLINE bool try_drain_clean_map_chunks(
        uint32_t map_idx, int map_indent, core::ScopeKeyGuard& guard, bool& consumed_any, Error& err) {
        const char* const base = s_.base();
        const size_t total = s_.src().size();
        while (s_.pos() < total && s_.at_line_start()) {
            const size_t blk_off = s_.pos();
            const size_t rem = total - blk_off;
            const size_t valid = std::min<size_t>(rem, 64u);
            const auto scan = simd::scan_block_lines64(base + blk_off, valid);
            if (!scan.clean_block || scan.lf == 0ULL) break;

            uint64_t lf_bits = scan.lf;
            uint64_t col_bits = scan.colon;
            size_t cur_in_blk = 0;
            bool stopped_mid_blk = false;

            while (lf_bits != 0ULL) {
                const auto nl_rel = static_cast<size_t>(std::countr_zero(lf_bits));
                const size_t ls = blk_off + cur_in_blk;
                const size_t le = blk_off + nl_rel;
                if (ls == le) {
                    // Blank line: skip cleanly
                    cur_in_blk = nl_rel + 1u;
                    lf_bits &= (lf_bits - 1ULL);
                    continue;
                }
                size_t p = ls;
                while (p < le && base[p] == ' ') ++p;
                const int sp = static_cast<int>(p - ls);
                if (sp != map_indent || p == le || base[p] == '-' ||
                    (sp == 0 && le - ls >= 3u &&
                     ((base[ls] == '-' && base[ls + 1] == '-' && base[ls + 2] == '-') ||
                      (base[ls] == '.' && base[ls + 1] == '.' && base[ls + 2] == '.')))) {
                    s_.set_pos(ls);
                    stopped_mid_blk = true;
                    break;
                }
                // Find first colon in [cur_in_blk, nl_rel)
                const uint64_t line_mask = ((nl_rel == 63u) ? ~0ULL : ((uint64_t{1} << nl_rel) - 1ULL)) &
                                           ~((cur_in_blk == 0u) ? 0ULL : ((uint64_t{1} << cur_in_blk) - 1ULL));
                const uint64_t c_in_line = col_bits & line_mask;
                if (c_in_line == 0ULL) {
                    s_.set_pos(ls);
                    stopped_mid_blk = true;
                    break;
                }
                const auto c_rel = static_cast<size_t>(std::countr_zero(c_in_line));
                const size_t c_abs = blk_off + c_rel;
                if (c_abs + 1u >= le || base[c_abs + 1u] != ' ') {
                    s_.set_pos(ls);
                    stopped_mid_blk = true;
                    break;
                }
                // Ensure no second ': ' in the value!
                const uint64_t rest_col = c_in_line & (c_in_line - 1ULL);
                if (rest_col != 0ULL) {
                    uint64_t rc = rest_col;
                    bool bad_col = false;
                    while (rc != 0ULL) {
                        const size_t r2 = blk_off + static_cast<size_t>(std::countr_zero(rc));
                        if (r2 + 1u == le || base[r2 + 1u] == ' ') { bad_col = true; break; }
                        rc &= (rc - 1ULL);
                    }
                    if (bad_col) { s_.set_pos(ls); stopped_mid_blk = true; break; }
                }
                size_t ke = c_abs;
                while (ke > p && base[ke - 1u] == ' ') --ke;
                size_t vs = c_abs + 2u;
                while (vs < le && base[vs] == ' ') ++vs;
                size_t ve = le;
                while (ve > vs && base[ve - 1u] == ' ') --ve;
                if (ke == p || vs == ve || (ke - p == 2u && base[p] == '<' && base[p + 1] == '<') ||
                    (base[vs] == '-' && (ve - vs == 1u || base[vs + 1u] == ' '))) {
                    s_.set_pos(ls);
                    stopped_mid_blk = true;
                    break;
                }
                if (!check_and_insert_map_key(map_idx, guard, static_cast<uint32_t>(p), static_cast<uint32_t>(ke - p), false, s_.bom() + p, err))
                    return false;
                const std::string_view vsv(base + vs, ve - vs);
                const NodeKind nk = classify_yaml_core_scalar(vsv);
                if (nk == NodeKind::Null) {
                    (void)emit_.emit_leaf(NodeKind::Null, map_idx, static_cast<uint32_t>(p), static_cast<uint32_t>(ke - p), false,
                                          static_cast<uint32_t>(vs), 0u, false, false);
                } else {
                    (void)emit_.emit_leaf(nk, map_idx, static_cast<uint32_t>(p), static_cast<uint32_t>(ke - p), false,
                                          static_cast<uint32_t>(vs), static_cast<uint32_t>(ve - vs), false,
                                          (nk == NodeKind::Bool) && is_yaml_true_sv(vsv));
                }
                consumed_any = true;
                cur_in_blk = nl_rel + 1u;
                lf_bits &= (lf_bits - 1ULL);
            }
            if (stopped_mid_blk) break;
            s_.set_pos(blk_off + cur_in_blk);
            if (cur_in_blk == 0u) break;
        }
        return true;
    }

    // WireShapeCache sequence drainer & learner: 4.2+ GB/s on clean items, zero-veto local step-out on complex items!
    [[nodiscard]] FLEXSER_AINLINE bool try_exec_or_learn_seq_shape(uint32_t seq_tape_idx, int seq_indent) {
        if (seq_indent < 0 || seq_indent > 22) return false;
        const char* const base = s_.base();
        const char* const end = s_.end();
        const char* const safe_end = s_.safe_end();
        const char* p = base + s_.pos();
        if (p >= safe_end) return false;

        if (seq_shape_.sealed && seq_shape_indent_ == seq_indent) {
            if (!seq_shape_.can_fast_exec) return false;
            const uint8_t n = seq_shape_.count;
            const size_t stride = static_cast<size_t>(n) + 2u;
            TapeNode* out_p = emit_.out;
            bool any_drained = false;
            bool f0_prematched = false;
            while (p < safe_end && (f0_prematched || core::match_wire_prefix(p, seq_shape_.fields[0]))) {
                f0_prematched = false;
                if (static_cast<size_t>(emit_.cap_end - out_p) < stride) [[unlikely]] {
                    emit_.out = out_p;
                    emit_.ensure_extra(stride);
                    out_p = emit_.out;
                }
                const auto obj_idx = static_cast<uint32_t>(out_p - emit_.tape_base);
                out_p[0] = TapeNode::make_container(
                    NodeKind::Object, seq_tape_idx, 0u, 0u, static_cast<uint32_t>(obj_idx + stride), false);
                const char* q = p;
                bool item_ok = true;
                for (uint8_t i = 0; i < n; ++i) {
                    const auto& fp = seq_shape_.fields[i];
                    if (q >= safe_end || (i > 0u && !core::match_wire_prefix(q, fp))) { item_ok = false; break; }
                    const auto ko_i = static_cast<uint32_t>((q + fp.key_rel) - base);
                    q += fp.wire_len;
                    NodeKind kind = fp.kind_hint;
                    uint32_t vlen = 0u;
                    bool bval = false;
                    const auto voff_raw = static_cast<uint32_t>(q - base);
                    uint32_t voff = voff_raw;
                    if (kind == NodeKind::String) {
                        const char qc = *q;
                        if (qc == '"' || qc == '\'') {
                            ++q;
                            voff = static_cast<uint32_t>(q - base);
                            const bool ok = (qc == '"')
                                ? core::scan_clean_quoted_swar<'"'>(q, vlen, s_.saw_non_ascii_ref())
                                : core::scan_clean_quoted_swar<'\''>(q, vlen, s_.saw_non_ascii_ref());
                            if (!ok || *q != '\n') { item_ok = false; break; }
                        } else {
                            if (!core::scan_plain_line_swar(q, vlen, s_.saw_non_ascii_ref()) ||
                                !is_yaml_plain_strictly_string(base + voff, vlen)) {
                                item_ok = false; break;
                            }
                        }
                    } else if (kind == NodeKind::Int) {
                        if (!core::scan_int_span_swar<core::kStrictLfStopLut>(q, vlen)) {
                            if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vlen, kind)) { item_ok = false; break; }
                        }
                    } else if (kind == NodeKind::Float) {
                        if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vlen, kind)) { item_ok = false; break; }
                    } else if (kind == NodeKind::Bool) {
                        const uint64_t w = flexser::detail::load_u64_le(q);
                        if ((w & 0xFFFFFFFFFFULL) == 0x0A65757274ULL) { vlen = 4u; bval = true; q += 4u; }
                        else if ((w & 0xFFFFFFFFFFFFULL) == 0x0A65736C6166ULL) { vlen = 5u; bval = false; q += 5u; }
                        else { item_ok = false; break; }
                    } else {
                        item_ok = false; break;
                    }
                    out_p[1u + i] = TapeNode::make_fast_leaf(kind, obj_idx, ko_i, fp.key_len, voff, vlen, bval, false, false);
                }
                if (!item_ok || *q != '\n') break;
                if (has_seq_next_f0_ && q < safe_end && core::match_wire_prefix(q, seq_next_f0_)) [[likely]] {
                    out_p += stride;
                    p = q + 1 + seq_indent;
                    any_drained = true;
                    f0_prematched = true;
                    continue;
                }
                const char* const nl = q + 1u;
                const char* sp_p = nl;
                while (sp_p < end && *sp_p == ' ') ++sp_p;
                const int sp = static_cast<int>(sp_p - nl);
                bool next_is_dash = false;
                if (nl == end) {
                    q = nl;
                } else if (sp == seq_indent && sp_p + 1 < end && sp_p[0] == '-' && sp_p[1] == ' ') {
                    q = sp_p;
                    next_is_dash = true;
                } else if ((sp < seq_indent || (sp == seq_indent && sp_p < end && *sp_p != '-')) &&
                           sp_p < end && *sp_p != '\n' && *sp_p != '\r' && *sp_p != '#' && *sp_p != '\t') {
                    q = nl;
                } else {
                    break;
                }
                out_p += stride;
                p = q;
                any_drained = true;
                if (!next_is_dash) break;
            }
            if (any_drained) {
                emit_.out = out_p;
                s_.set_pos(static_cast<size_t>(p - base));
            }
            return any_drained;
        }
        if (!seq_shape_.sealed) return try_learn_seq_shape(seq_tape_idx, seq_indent);
        return false;
    }

    [[nodiscard]] bool try_learn_seq_shape(uint32_t seq_tape_idx, int seq_indent) {
        const char* const base = s_.base();
        const char* const end = s_.end();
        const char* const safe_end = s_.safe_end();
        const char* p = base + s_.pos();
        if (p + 4 >= safe_end || p[0] != '-' || p[1] != ' ') return false;

        core::ScopeKeyGuard local_guard{};
        local_guard.init(99999998u);
        const char* pfx[8];
        uint8_t wl[8], kr[8];
        uint32_t ko[8], kl[8], vo[8], vl[8];
        NodeKind nk[8];
        bool bv[8];
        uint8_t cnt = 0u;
        const int field_indent = seq_indent + 2;

        while (cnt < 8u && p < safe_end) {
            const uint8_t idx = cnt;
            const char* const prefix_p = p;
            uint8_t krel = 0u;
            if (idx == 0u) {
                p += 2u;
                krel = 2u;
            } else {
                if (*p != '\n') return false;
                const char* sp_p = p + 1u;
                while (sp_p < safe_end && *sp_p == ' ') ++sp_p;
                if (static_cast<int>(sp_p - (p + 1u)) != field_indent) return false;
                krel = static_cast<uint8_t>(1 + field_indent);
                p = sp_p;
            }
            const char* const k0 = p;
            while (p < safe_end && simd::is_ident_char(*p)) ++p;
            const auto klen = static_cast<size_t>(p - k0);
            if (klen == 0u || klen > 22u || p[0] != ':' || p[1] != ' ') return false;
            if (local_guard.insert_unique(k0, klen, end, dedup_, dedup_init_, s_.src().size()) !=
                core::KeyCheckResult::Unique) return false;
            p += 2u;
            const auto wlen = static_cast<size_t>(p - prefix_p);
            if (wlen > 32u || p >= safe_end) return false;

            NodeKind kind = NodeKind::Null;
            uint32_t v_off = 0u, v_len = 0u;
            bool b_val = false;
            if (*p == '"' || *p == '\'') {
                const char qc = *p++;
                v_off = static_cast<uint32_t>(p - base);
                const bool ok = (qc == '"')
                    ? core::scan_clean_quoted_swar<'"'>(p, v_len, s_.saw_non_ascii_ref())
                    : core::scan_clean_quoted_swar<'\''>(p, v_len, s_.saw_non_ascii_ref());
                if (!ok || *p != '\n') return false;
                kind = NodeKind::String;
            } else {
                v_off = static_cast<uint32_t>(p - base);
                const uint64_t w = flexser::detail::load_u64_le(p);
                if ((w & 0xFFFFFFFFFFULL) == 0x0A65757274ULL) {
                    v_len = 4u; b_val = true; p += 4u; kind = NodeKind::Bool;
                } else if ((w & 0xFFFFFFFFFFFFULL) == 0x0A65736C6166ULL) {
                    v_len = 5u; b_val = false; p += 5u; kind = NodeKind::Bool;
                } else if (!core::scan_num_span_swar<core::kStrictLfStopLut>(p, v_len, kind)) {
                    p = base + v_off;
                    if (!core::scan_plain_line_swar(p, v_len, s_.saw_non_ascii_ref()) ||
                        !is_yaml_plain_strictly_string(base + v_off, v_len)) return false;
                    kind = NodeKind::String;
                }
            }

            pfx[idx] = prefix_p;
            wl[idx] = static_cast<uint8_t>(wlen);
            kr[idx] = krel;
            ko[idx] = static_cast<uint32_t>(k0 - base);
            kl[idx] = static_cast<uint32_t>(klen);
            vo[idx] = v_off; vl[idx] = v_len; nk[idx] = kind; bv[idx] = b_val;
            ++cnt;

            if (*p != '\n') return false;
            const char* const nl = p + 1u;
            const char* sp_p = nl;
            while (sp_p < end && *sp_p == ' ') ++sp_p;
            const int sp = static_cast<int>(sp_p - nl);
            const bool next_dash = (sp == seq_indent && sp_p + 1 < end && sp_p[0] == '-' && sp_p[1] == ' ');
            const bool end_seq = (nl == end) ||
                ((sp < seq_indent || (sp == seq_indent && sp_p < end && *sp_p != '-')) &&
                 sp_p < end && *sp_p != '\n' && *sp_p != '\r' && *sp_p != '#' && *sp_p != '\t');
            if (next_dash || end_seq) {
                for (uint8_t i = 0; i < cnt; ++i) {
                    core::record_wire_prefix(pfx[i], wl[i], kr[i], static_cast<uint8_t>(kl[i]), seq_shape_.fields[i]);
                    seq_shape_.fields[i].kind_hint = nk[i];
                }
                seq_shape_.count = cnt;
                seq_shape_.sealed = true;
                seq_shape_.all_scalars = true;
                seq_shape_.can_fast_exec = (cnt > 0u);
                seq_shape_indent_ = seq_indent;
                const size_t nf0_len = static_cast<size_t>(1 + seq_indent) + wl[0];
                if (cnt > 0u && nf0_len <= 32u) {
                    alignas(8) char nbuf[48]{};
                    nbuf[0] = '\n';
                    std::memset(nbuf + 1, ' ', static_cast<size_t>(seq_indent));
                    std::memcpy(nbuf + 1 + seq_indent, pfx[0], wl[0]);
                    core::record_wire_prefix(nbuf, static_cast<uint8_t>(nf0_len),
                                             static_cast<uint8_t>(1 + seq_indent + 2), static_cast<uint8_t>(kl[0]), seq_next_f0_);
                    has_seq_next_f0_ = true;
                } else {
                    has_seq_next_f0_ = false;
                }

                emit_.ensure_extra(static_cast<size_t>(cnt) + 2u);
                TapeNode* out_p = emit_.out;
                const uint32_t obj_idx = emit_.emit_container_to(out_p, NodeKind::Object, seq_tape_idx, 0u, 0u, false);
                for (uint8_t i = 0; i < cnt; ++i) {
                    emit_.emit_leaf_to(out_p, nk[i], obj_idx, ko[i], kl[i], false, vo[i], vl[i], false, bv[i]);
                }
                emit_.close_container_to(out_p, obj_idx);
                emit_.out = out_p;
                s_.set_pos(static_cast<size_t>((next_dash ? sp_p : nl) - base));
                if (next_dash) (void)try_exec_or_learn_seq_shape(seq_tape_idx, seq_indent);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool emit_alias_clone(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, Error& err) {
        std::string_view aname{};
        size_t aoff = 0;
        if (!s_.parse_alias_name(aname, aoff, err)) return false;
        const auto* rec = s_.find_anchor(aname);
        if (!rec) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
        if (rec->open) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "cyclic YAML alias");
        if (rec->dom_tape_idx == 0u) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "unmaterialized YAML alias");
        if (!emit_.clone_subtree(rec->dom_tape_idx, parent_idx, koff, klen, karena, s_.budget_ref())) {
            return s_.fail(err, ErrorCode::InputTooLarge, aoff, "YAML expansion budget exceeded");
        }
        return true;
    }

    [[nodiscard]] bool parse_tape_key_scalar(int map_indent, bool in_flow, YamlScalarTok& ktok, Error& err) {
        if (s_.try_lex_fast_bare_key(in_flow, ktok)) [[likely]] return true;
        if (s_.peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, err)) return false;
            const auto* rec = s_.find_anchor(aname);
            if (!rec || rec->open || rec->dom_tape_idx == 0u)
                return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "invalid YAML alias key");
            const TapeNode& kn = emit_.tape_base[rec->dom_tape_idx];
            if (kn.is_container()) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "YAML mapping key must be scalar");
            const uint32_t vlen = emit_.resolve_val_len(rec->dom_tape_idx);
            const bool varena = kn.has_val_in_arena();
            const std::string_view sv = (kn.kind() == NodeKind::Null)
                ? std::string_view{}
                : (varena ? tb_.arena().view(kn.val_or_end, vlen) : std::string_view(s_.base() + kn.val_or_end, vlen));
            ktok = YamlScalarTok{sv, kn.kind(), varena, false, false, kn.bool_val(), s_.bom() + aoff};
            return true;
        }
        YamlNodeProps kprops{};
        const size_t koff = s_.pos();
        if (!s_.parse_properties(kprops, in_flow, err)) return false;
        if (in_flow) s_.skip_flow_ws();
        else s_.skip_inline_ws();

        if (s_.eof() || (!in_flow && (s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#')) ||
            (in_flow && (s_.peek() == ':' || s_.peek() == ',' || s_.peek() == '}'))) {
            ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + koff};
        } else if (s_.peek() == '[' || s_.peek() == '{') {
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML mapping key must be scalar");
        } else {
            const bool ok = (s_.peek() == '"' || s_.peek() == '\'')
                ? s_.parse_quoted_scalar(s_.peek(), in_flow ? 0 : (map_indent + 1), in_flow, ktok, err)
                : s_.parse_plain_scalar(in_flow ? 0 : (map_indent + 1), in_flow, true, ktok, err);
            if (!ok) return false;
        }
        return s_.apply_scalar_tag(ktok, kprops.tag, koff, err);
    }

    struct TapeMergeItem {
        uint32_t closed_tape_idx = 0;
        size_t inline_pos = 0;
        int parent_indent = -1;
        bool in_flow = false;
    };

    [[nodiscard]] bool collect_tape_merge_value(
        int map_indent, bool in_flow, size_t depth,
        std::array<TapeMergeItem, 16>& merges, size_t& nmerges, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML merge depth exceeded");
        if (in_flow) s_.skip_flow_ws();
        else s_.skip_inline_ws();

        auto push_alias = [&](Error& e) -> bool {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, e)) return false;
            const auto* rec = s_.find_anchor(aname);
            if (!rec) return s_.fail(e, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias in merge");
            if (rec->open || rec->dom_tape_idx == 0u) return s_.fail(e, ErrorCode::InvalidSyntax, aoff, "cyclic YAML alias in merge");
            if (emit_.tape_base[rec->dom_tape_idx].kind() != NodeKind::Object)
                return s_.fail(e, ErrorCode::InvalidSyntax, aoff, "YAML merge target is not a mapping");
            if (nmerges < merges.size()) merges[nmerges++] = TapeMergeItem{rec->dom_tape_idx, 0u, -1, false};
            return true;
        };

        if (!in_flow && (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#')) {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int col = -1;
            if (!s_.advance_to_block_token(col, err, map_indent)) return false;
            if (col < 0) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "empty YAML merge value");
            if (s_.peek() == '-' && (s_.pos() + 1u >= s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                const int seq_ind = col;
                while (!s_.eof()) {
                    int ic = -1;
                    if (!s_.advance_to_block_token(ic, err, seq_ind - 1)) return false;
                    if (ic != seq_ind || s_.at_doc_start_marker() || s_.at_doc_end_marker() || s_.peek() != '-') break;
                    s_.set_pos(s_.pos() + 1u);
                    s_.skip_inline_ws();
                    if (s_.peek() == '*') {
                        if (!push_alias(err)) return false;
                        s_.skip_inline_ws();
                        if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                        (void)s_.consume_newline();
                    } else {
                        const size_t mp = s_.pos();
                        if (nmerges < merges.size()) merges[nmerges++] = TapeMergeItem{0u, mp, seq_ind, false};
                        dialect::ValidateSink vs{};
                        YamlDirectDriver skip_drv(s_, tb_.arena(), dedup_);
                        (void)skip_drv;
                        return s_.fail(err, ErrorCode::InvalidSyntax, mp, "expected alias or flow mapping in block merge");
                    }
                }
                return true;
            }
        }
        if (s_.peek() == '*') return push_alias(err);
        if (s_.peek() == '[') {
            s_.set_pos(s_.pos() + 1u);
            s_.skip_flow_ws();
            while (!s_.eof() && s_.peek() != ']') {
                if (s_.peek() == '*') {
                    if (!push_alias(err)) return false;
                } else if (s_.peek() == '{') {
                    const size_t mp = s_.pos();
                    if (nmerges < merges.size()) merges[nmerges++] = TapeMergeItem{0u, mp, -1, true};
                    if (!skip_flow_braces(err)) return false;
                } else {
                    return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML merge sequence item must be mapping");
                }
                s_.skip_flow_ws();
                if (s_.peek() == ',') { s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws(); }
            }
            if (s_.peek() != ']') return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "unclosed '[' in YAML merge");
            s_.set_pos(s_.pos() + 1u);
            return true;
        }
        if (s_.peek() == '{') {
            const size_t mp = s_.pos();
            if (nmerges < merges.size()) merges[nmerges++] = TapeMergeItem{0u, mp, -1, true};
            return skip_flow_braces(err);
        }
        return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML merge target must be mapping or alias");
    }

    [[nodiscard]] bool skip_flow_braces(Error& err) {
        int depth = 0;
        while (!s_.eof()) {
            const char c = s_.peek();
            if (c == '"' || c == '\'') {
                YamlScalarTok dummy{};
                if (!s_.parse_quoted_scalar(c, 0, true, dummy, err)) return false;
                continue;
            }
            if (c == '#') { s_.skip_to_eol(); continue; }
            s_.set_pos(s_.pos() + 1u);
            if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') { if (--depth == 0) return true; }
        }
        return s_.fail(err, ErrorCode::UnexpectedEof, s_.pos(), "unclosed '{' in YAML merge");
    }

    [[nodiscard]] bool apply_tape_merges(
        uint32_t map_idx, core::ScopeKeyGuard& guard,
        const std::array<TapeMergeItem, 16>& merges, size_t nmerges, size_t depth, Error& err) {
        for (size_t i = 0; i < nmerges; ++i) {
            const auto& m = merges[i];
            if (m.closed_tape_idx != 0u) {
                if (!emit_.merge_object_children(
                        m.closed_tape_idx, map_idx, guard, dedup_, dedup_init_,
                        s_.base(), s_.end(), s_.src().size(), s_.budget_ref())) {
                    return s_.fail(err, ErrorCode::InputTooLarge, s_.pos(), "YAML merge expansion budget exceeded");
                }
            } else {
                const size_t saved = s_.pos();
                s_.set_pos(m.inline_pos);
                YamlNodeProps p{};
                const bool ok = s_.parse_properties(p, true, err) &&
                                parse_flow_mapping_entries(map_idx, guard, true, depth + 1u, p, err);
                s_.set_pos(saved);
                if (!ok) return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool parse_flow_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t soff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t arr_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, arr_idx, soff, -1, true, true) : 0xFFFFFFFFu;
        s_.set_pos(soff + 1u);
        s_.skip_flow_ws();
        if (s_.peek() == ']') {
            s_.set_pos(s_.pos() + 1u);
            emit_.close_container(arr_idx);
            if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
            return true;
        }
        for (;;) {
            if (!s_.charge(1u, soff, err)) return false;
            s_.skip_flow_ws();
            if (s_.eof()) return s_.fail(err, ErrorCode::UnexpectedEof, s_.pos(), "unclosed YAML '['");
            if (s_.peek() == ':') {
                const uint32_t mp = emit_.emit_container(NodeKind::Object, arr_idx, 0u, 0u, false);
                const size_t cpos = s_.pos();
                s_.set_pos(cpos + 1u); s_.skip_flow_ws();
                if (s_.peek() == ',' || s_.peek() == ']') {
                    (void)emit_.emit_leaf(NodeKind::Null, mp, static_cast<uint32_t>(cpos), 0u, false, static_cast<uint32_t>(s_.pos()), 0u, false, false);
                } else if (!parse_flow_node(mp, static_cast<uint32_t>(cpos), 0u, false, depth + 1u, false, err)) {
                    return false;
                }
                emit_.close_container(mp);
            } else {
                // Peek whether this flow sequence element is a compact single-pair mapping `[ k: v ]`
                const size_t elem_start = s_.pos();
                bool is_compact_pair = false;
                if (s_.peek() != '[' && s_.peek() != '{' && s_.peek() != '*') {
                    size_t p = elem_start;
                    const char c0 = s_.src()[p];
                    if (c0 == '"' || c0 == '\'') {
                        const char q = s_.src()[p++];
                        while (p < s_.src().size() && s_.src()[p] != '\n' && s_.src()[p] != '\r') {
                            if (s_.src()[p] == '\\' && q == '"' && p + 1u < s_.src().size()) { p += 2u; continue; }
                            if (s_.src()[p] == '\'' && q == '\'' && p + 1u < s_.src().size() && s_.src()[p + 1u] == '\'') { p += 2u; continue; }
                            if (s_.src()[p] == q) {
                                ++p;
                                while (p < s_.src().size() && yaml_ws(s_.src()[p])) ++p;
                                is_compact_pair = (p < s_.src().size() && s_.src()[p] == ':' &&
                                                   (p + 1u == s_.src().size() || yaml_ws(s_.src()[p + 1u]) ||
                                                    s_.src()[p + 1u] == ',' || s_.src()[p + 1u] == ']' ||
                                                    s_.src()[p + 1u] == '\n' || s_.src()[p + 1u] == '\r'));
                                break;
                            }
                            ++p;
                        }
                    } else {
                        while (p < s_.src().size() && s_.src()[p] != ',' && s_.src()[p] != ']' &&
                               s_.src()[p] != '[' && s_.src()[p] != '{' && s_.src()[p] != '}' &&
                               s_.src()[p] != '\n' && s_.src()[p] != '\r') {
                            if (s_.src()[p] == '#' && p > elem_start && yaml_ws(s_.src()[p - 1u])) break;
                            if (s_.src()[p] == ':' && (p + 1u == s_.src().size() || yaml_ws(s_.src()[p + 1u]) ||
                                                       s_.src()[p + 1u] == ',' || s_.src()[p + 1u] == ']' ||
                                                       s_.src()[p + 1u] == '\n' || s_.src()[p + 1u] == '\r')) {
                                is_compact_pair = true;
                                break;
                            }
                            ++p;
                        }
                    }
                }
                if (is_compact_pair) {
                    const uint32_t mp = emit_.emit_container(NodeKind::Object, arr_idx, 0u, 0u, false);
                    YamlScalarTok ktok{};
                    if (!parse_tape_key_scalar(0, true, ktok, err)) return false;
                    s_.skip_flow_ws();
                    if (s_.peek() != ':') return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ':'");
                    s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws();
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    if (s_.peek() == ',' || s_.peek() == ']') {
                        (void)emit_.emit_leaf(NodeKind::Null, mp, mk_off, mk_len, mk_arena, static_cast<uint32_t>(s_.pos()), 0u, false, false);
                    } else if (!parse_flow_node(mp, mk_off, mk_len, mk_arena, depth + 1u, false, err)) {
                        return false;
                    }
                    emit_.close_container(mp);
                } else {
                    if (!parse_flow_node(arr_idx, 0u, 0u, false, depth + 1u, false, err)) return false;
                }
            }
            s_.skip_flow_ws();
            if (s_.peek() == ']') { s_.set_pos(s_.pos() + 1u); break; }
            if (s_.peek() == ',') {
                s_.set_pos(s_.pos() + 1u);
                s_.skip_flow_ws();
                if (s_.peek() == ']') { s_.set_pos(s_.pos() + 1u); break; }
                continue;
            }
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ',' or ']' in YAML flow sequence");
        }
        emit_.close_container(arr_idx);
        if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool parse_flow_mapping_entries(
        uint32_t map_idx, core::ScopeKeyGuard& guard, bool is_merge_replay,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t moff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        s_.set_pos(moff + 1u);
        s_.skip_flow_ws();

        std::array<TapeMergeItem, 16> merges;
        size_t nmerges = 0;

        if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); return true; }
        for (;;) {
            if (!s_.charge(1u, moff, err)) return false;
            s_.skip_flow_ws();
            if (s_.eof()) return s_.fail(err, ErrorCode::UnexpectedEof, s_.pos(), "unclosed YAML '{'");
            if (s_.peek() == '?' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws();
            }
            YamlScalarTok ktok{};
            if (s_.peek() == ':') {
                ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + s_.pos()};
            } else {
                if (!parse_tape_key_scalar(0, true, ktok, err)) return false;
            }
            s_.skip_flow_ws();
            const bool has_colon = (s_.peek() == ':');
            if (has_colon) { s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws(); }

            if (ktok.is_merge_key && has_colon) {
                if (!collect_tape_merge_value(-1, true, depth + 1u, merges, nmerges, err)) return false;
            } else {
                uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                const char* kptr = mk_arena ? (tb_.arena().base() + mk_off) : (s_.base() + mk_off);
                const char* kend = mk_arena ? (tb_.arena().base() + tb_.arena().size()) : s_.end();
                bool skip_this = false;
                if (is_merge_replay) {
                    skip_this = guard.contains(kptr, mk_len, kend, dedup_) &&
                                (mk_len <= 8u || emit_.has_open_child_key(map_idx, std::string_view(kptr, mk_len), s_.base()));
                }
                if (skip_this) {
                    if (has_colon && s_.peek() != ',' && s_.peek() != '}') {
                        dialect::ValidateSink vs{};
                        YamlDirectDriver skip_drv(s_, tb_.arena(), dedup_);
                        (void)vs; (void)skip_drv;
                        // Skip flow value cleanly:
                        if (!skip_one_flow_val(err)) return false;
                    }
                } else {
                    if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err))
                        return false;
                    if (!has_colon || s_.peek() == ',' || s_.peek() == '}') {
                        (void)emit_.emit_leaf(NodeKind::Null, map_idx, mk_off, mk_len, mk_arena, static_cast<uint32_t>(s_.pos()), 0u, false, false);
                    } else if (!parse_flow_node(map_idx, mk_off, mk_len, mk_arena, depth + 1u, false, err)) {
                        return false;
                    }
                }
            }
            s_.skip_flow_ws();
            if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); break; }
            if (s_.peek() == ',') {
                s_.set_pos(s_.pos() + 1u);
                s_.skip_flow_ws();
                if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); break; }
                continue;
            }
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ',' or '}' in YAML flow mapping");
        }
        return apply_tape_merges(map_idx, guard, merges, nmerges, depth, err);
    }

    [[nodiscard]] bool skip_one_flow_val(Error& err) {
        s_.skip_flow_ws();
        if (s_.peek() == '{' || s_.peek() == '[') return skip_flow_braces(err);
        if (s_.peek() == '"' || s_.peek() == '\'') {
            YamlScalarTok dummy{};
            return s_.parse_quoted_scalar(s_.peek(), 0, true, dummy, err);
        }
        while (!s_.eof() && s_.peek() != ',' && s_.peek() != '}' && s_.peek() != ']') {
            if (s_.peek() == '#' && yaml_ws(s_.src()[s_.pos() - 1u])) { s_.skip_to_eol(); continue; }
            s_.set_pos(s_.pos() + 1u);
        }
        return true;
    }

    [[nodiscard]] bool parse_flow_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        const size_t moff = s_.pos();
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, map_idx, moff, -1, true, true) : 0xFFFFFFFFu;
        core::ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        const bool ok = parse_flow_mapping_entries(map_idx, guard, false, depth, props, err);
        emit_.close_container(map_idx);
        if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
        return ok;
    }

    [[nodiscard]] bool parse_flow_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, bool is_key, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        s_.skip_flow_ws();
        if (s_.peek() == '*') return emit_alias_clone(parent_idx, koff, klen, karena, err);

        const size_t foff = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, true, err)) return false;
        s_.skip_flow_ws();
        if (s_.peek() == '[') return parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err);
        if (s_.peek() == '{') return parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);

        YamlScalarTok tok{};
        if (s_.eof() || s_.peek() == ',' || s_.peek() == ']' || s_.peek() == '}' || (is_key && s_.peek() == ':')) {
            tok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + foff};
        } else {
            const bool ok = (s_.peek() == '"' || s_.peek() == '\'')
                ? s_.parse_quoted_scalar(s_.peek(), 0, true, tok, err)
                : s_.parse_plain_scalar(0, true, is_key, tok, err);
            if (!ok) return false;
        }
        if (!s_.apply_scalar_tag(tok, props.tag, foff, err)) return false;
        const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, tok);
        if (!props.anchor.empty()) (void)s_.register_anchor(props.anchor, lidx, foff, -1, true, false);
        return true;
    }

    [[nodiscard]] bool parse_block_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int seq_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t soff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t seq_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, seq_idx, soff, seq_indent, false, true) : 0xFFFFFFFFu;

        while (!s_.eof()) {
            int col = -1;
            if (!s_.advance_to_block_token(col, err, seq_indent - 1)) return false;
            if (col < seq_indent) break;
            if (col == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker())) break;
            if (col != seq_indent || s_.peek() != '-' ||
                !(s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                if (col > seq_indent) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "unexpected indentation in YAML block sequence");
                break;
            }

            if (try_exec_or_learn_seq_shape(seq_idx, seq_indent)) {
                continue;
            }

            if (!s_.charge(1u, s_.pos(), err)) return false;
            const size_t doff = s_.pos();
            s_.set_pos(doff + 1u);
            s_.skip_inline_ws();
            if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
                if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                (void)s_.consume_newline();
                int cc = -1;
                if (!s_.advance_to_block_token(cc, err, seq_indent)) return false;
                if (cc <= seq_indent || (cc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                    (void)emit_.emit_leaf(NodeKind::Null, seq_idx, 0u, 0u, false, static_cast<uint32_t>(doff), 0u, false, false);
                } else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) {
                    return false;
                }
            } else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) {
                return false;
            }
        }
        emit_.close_container(seq_idx);
        if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool parse_block_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t moff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, map_idx, moff, map_indent, false, true) : 0xFFFFFFFFu;

        core::ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        std::array<TapeMergeItem, 16> merges;
        size_t nmerges = 0;

        bool first = true;
        while (!s_.eof()) {
            bool drained = false;
            if (!try_drain_clean_map_chunks(map_idx, map_indent, guard, drained, err)) return false;
            if (drained) first = false;
            if (s_.eof()) break;

            int col = map_indent;
            if (!first) {
                if (!s_.advance_to_block_token(col, err, map_indent - 1)) return false;
                if (col < map_indent) break;
                if (col == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker())) break;
                if (col != map_indent) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "bad indentation in YAML block mapping");
                bool drained2 = false;
                if (!try_drain_clean_map_chunks(map_idx, map_indent, guard, drained2, err)) return false;
                if (drained2) continue;
            }
            first = false;
            if (!s_.charge(1u, s_.pos(), err)) return false;

            YamlScalarTok ktok{};
            if (s_.peek() == '?' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                const size_t qoff = s_.pos();
                s_.set_pos(qoff + 1u);
                s_.skip_inline_ws();
                if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
                    if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                    (void)s_.consume_newline();
                    int kc = -1;
                    if (!s_.advance_to_block_token(kc, err, map_indent - 1)) return false;
                    if (kc > map_indent) {
                        if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                        s_.skip_inline_ws();
                        if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                        (void)s_.consume_newline();
                    } else {
                        ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + qoff};
                    }
                } else {
                    if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                    s_.skip_inline_ws();
                    if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                    (void)s_.consume_newline();
                }
                int vc = -1;
                if (!s_.advance_to_block_token(vc, err, map_indent - 1)) return false;
                if (vc == map_indent && s_.peek() == ':' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    s_.set_pos(s_.pos() + 1u);
                } else {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err)) return false;
                    (void)emit_.emit_leaf(NodeKind::Null, map_idx, mk_off, mk_len, mk_arena, static_cast<uint32_t>(qoff), 0u, false, false);
                    continue;
                }
            } else {
                if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                s_.skip_inline_ws();
                if (s_.peek() != ':' || !(s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r'))
                    return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ':' after YAML mapping key");
                s_.set_pos(s_.pos() + 1u);
            }

            if (ktok.is_merge_key) {
                if (!collect_tape_merge_value(map_indent, false, depth + 1u, merges, nmerges, err)) return false;
            } else {
                uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err)) return false;
                if (!parse_mapping_value_after_colon(map_idx, mk_off, mk_len, mk_arena, map_indent, depth + 1u, err)) return false;
            }
        }

        if (!apply_tape_merges(map_idx, guard, merges, nmerges, depth, err)) return false;
        emit_.close_container(map_idx);
        if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool parse_mapping_value_after_colon(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, Error& err) {
        s_.skip_inline_ws();
        const size_t val_off = s_.pos();
        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int vc = -1;
            if (!s_.advance_to_block_token(vc, err, map_indent - 1)) return false;
            if (vc < 0 || vc < map_indent || (vc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                (void)emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(val_off), 0u, false, false);
                return true;
            }
            if (vc == map_indent) {
                if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r'))
                    return parse_block_node(parent_idx, koff, klen, karena, map_indent, true, depth, err);
                (void)emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(val_off), 0u, false, false);
                return true;
            }
            return parse_block_node(parent_idx, koff, klen, karena, map_indent, true, depth, err);
        }
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, map_indent, depth, err);
    }

    [[nodiscard]] bool parse_inline_or_nested_value(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, size_t depth, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        s_.skip_inline_ws();
        if (s_.peek() == '*') {
            if (!emit_alias_clone(parent_idx, koff, klen, karena, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline())
                return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML alias");
            return true;
        }

        const size_t poff = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, false, err)) return false;
        s_.skip_inline_ws();

        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int nc = -1;
            if (!s_.advance_to_block_token(nc, err, parent_indent)) return false;
            if (nc < 0 || nc <= parent_indent || (nc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                if (nc == parent_indent && s_.peek() == '-' &&
                    (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    return parse_block_sequence(parent_idx, koff, klen, karena, nc, depth, props, err);
                }
                YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, s_.bom() + poff};
                if (!s_.apply_scalar_tag(ntok, props.tag, poff, err)) return false;
                const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, ntok);
                if (!props.anchor.empty()) (void)s_.register_anchor(props.anchor, lidx, poff, parent_indent, false, false);
                return true;
            }
            return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, true, depth, props, poff, err);
        }

        if (s_.peek() == '[' || s_.peek() == '{') {
            const bool ok = (s_.peek() == '[')
                ? parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err)
                : parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);
            if (!ok) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline())
                return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML flow collection");
            return true;
        }

        if (s_.peek() == '|' || s_.peek() == '>') {
            YamlScalarTok btok{};
            if (!s_.parse_block_scalar(parent_indent, btok, err) ||
                !s_.apply_scalar_tag(btok, props.tag, poff, err)) return false;
            const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, btok);
            if (!props.anchor.empty()) (void)s_.register_anchor(props.anchor, lidx, poff, parent_indent, false, false);
            return true;
        }

        YamlScalarTok stok{};
        const char qc = s_.peek();
        if (qc == '"' || qc == '\'') {
            if (!s_.parse_quoted_scalar(qc, parent_indent + 1, false, stok, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline())
                return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML quoted value");
        } else {
            if (!s_.parse_plain_scalar(parent_indent + 1, false, false, stok, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline())
                return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "invalid ':' or trailing token in YAML scalar");
        }
        if (!s_.apply_scalar_tag(stok, props.tag, poff, err)) return false;
        const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, stok);
        if (!props.anchor.empty()) (void)s_.register_anchor(props.anchor, lidx, poff, parent_indent, false, false);
        return true;
    }

    [[nodiscard]] bool parse_block_node_with_props(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        const int col = s_.current_column();
        if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            if (col > parent_indent || (allow_indentless_seq && col == parent_indent)) {
                return parse_block_sequence(parent_idx, koff, klen, karena, col, depth, props, err);
            }
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "under-indented YAML block sequence");
        }
        if (s_.starts_block_mapping_at_pos()) {
            return (col > parent_indent)
                ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, props, err)
                : s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "under-indented YAML block mapping");
        }
        s_.set_pos(poff);
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    [[nodiscard]] bool parse_block_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth, Error& err) {
        if (depth > 256u) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        int col = -1;
        if (!s_.advance_to_block_token(col, err, parent_indent)) return false;
        if (col < 0 || s_.at_doc_start_marker() || s_.at_doc_end_marker()) {
            (void)emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(s_.pos()), 0u, false, false);
            return true;
        }
        if (s_.starts_block_mapping_at_pos()) {
            return (col > parent_indent)
                ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, YamlNodeProps{}, err)
                : s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "under-indented YAML block mapping");
        }
        if (s_.peek() == '*') {
            const size_t aoff = s_.pos();
            std::string_view aname{}; size_t dummy = 0;
            if (!s_.parse_alias_name(aname, dummy, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == ':' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                s_.set_pos(aoff);
                return (col > parent_indent)
                    ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, YamlNodeProps{}, err)
                    : s_.fail(err, ErrorCode::InvalidSyntax, aoff, "under-indented YAML block mapping");
            }
            s_.set_pos(aoff);
            if (!emit_alias_clone(parent_idx, koff, klen, karena, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            return true;
        }

        const size_t saved = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, false, err)) return false;
        if (props.anchor.empty() && props.tag.empty()) {
            return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        }
        s_.skip_inline_ws();
        if (!s_.eof() && s_.peek() == ':' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            s_.set_pos(saved);
            return (col > parent_indent)
                ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, YamlNodeProps{}, err)
                : s_.fail(err, ErrorCode::InvalidSyntax, saved, "under-indented YAML block mapping");
        }
        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int nc = -1;
            if (!s_.advance_to_block_token(nc, err, parent_indent)) return false;
            if (nc < 0 || nc <= parent_indent || (nc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                if (nc == parent_indent && allow_indentless_seq && s_.peek() == '-' &&
                    (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    return parse_block_sequence(parent_idx, koff, klen, karena, nc, depth, props, err);
                }
                YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, s_.bom() + saved};
                if (!s_.apply_scalar_tag(ntok, props.tag, saved, err)) return false;
                const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, ntok);
                if (!props.anchor.empty()) (void)s_.register_anchor(props.anchor, lidx, saved, parent_indent, false, false);
                return true;
            }
            return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        }
        if (s_.starts_block_mapping_at_pos()) {
            s_.set_pos(saved);
            return (col > parent_indent)
                ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, YamlNodeProps{}, err)
                : s_.fail(err, ErrorCode::InvalidSyntax, saved, "under-indented YAML block mapping");
        }
        if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || yaml_ws(s_.peek(1)) || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            return (col > parent_indent || (allow_indentless_seq && col == parent_indent))
                ? parse_block_sequence(parent_idx, koff, klen, karena, col, depth, props, err)
                : s_.fail(err, ErrorCode::InvalidSyntax, saved, "under-indented YAML block sequence");
        }
        s_.set_pos(saved);
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    YamlLexSession& s_;
    TapeBuilder& tb_;
    core::RawTapeEmitter emit_;
    core::FastKeyDedupTable& dedup_;
    core::DepthShape seq_shape_{};
    core::ShapeFieldPred seq_next_f0_{};
    int seq_shape_indent_ = -99;
    uint32_t next_scope_id_ = 0;
    bool has_seq_next_f0_ = false;
    bool dedup_init_ = false;
};

void write_yaml_dom_scalar(flexser::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) {
        sink.put_raw("null", 4);
        return;
    }
    switch (n.kind()) {
        case NodeKind::Bool: sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
        case NodeKind::Float:
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime: sink.put_sv(n.text()); break;
        default: put_yaml_scalar(sink, n.text()); break;
    }
}

void write_dom_yaml_kv(flexser::detail::ByteSink& sink, Node c, size_t indent, bool omit_leading_spaces);

void write_dom_yaml(flexser::detail::ByteSink& sink, Node node, size_t indent) {
    if (!node.first_child()) {
        sink.put_spaces(indent);
        if (node.is_object() || node.is_element()) sink.put_sv("{}");
        else if (node.is_array()) sink.put_sv("[]");
        else write_yaml_dom_scalar(sink, node);
        sink.put_char('\n');
        return;
    }
    if (node.is_object() || node.is_element()) {
        for (Node child : node.all_children()) write_dom_yaml_kv(sink, child, indent, false);
        return;
    }
    if (node.is_array()) {
        for (Node child : node.all_children()) {
            sink.put_spaces(indent);
            sink.put_char('-');
            if (child.is_container() && child.first_child()) {
                sink.put_char('\n');
                write_dom_yaml(sink, child, indent + 2u);
            } else {
                sink.put_char(' ');
                write_dom_yaml(sink, child, 0u);
            }
        }
    }
}

void write_dom_yaml_kv(flexser::detail::ByteSink& sink, Node c, size_t indent, bool omit_leading_spaces) {
    if (!omit_leading_spaces) sink.put_spaces(indent);
    put_yaml_scalar(sink, c.name());
    if (c.is_null()) {
        sink.put_raw(": null\n", 7);
    } else if (c.is_container()) {
        if (!c.first_child()) sink.put_raw(c.is_array() ? ": []\n" : ": {}\n", 5);
        else { sink.put_2chars(':', '\n'); write_dom_yaml(sink, c, indent + 2u); }
    } else {
        sink.put_2chars(':', ' ');
        write_yaml_dom_scalar(sink, c);
        sink.put_char('\n');
    }
}

} // namespace

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;

    std::string_view sv = raw_input;
    const size_t bom_preview = (sv.size() >= 3u &&
                                static_cast<uint8_t>(sv[0]) == 0xEFu &&
                                static_cast<uint8_t>(sv[1]) == 0xBBu &&
                                static_cast<uint8_t>(sv[2]) == 0xBFu) ? 3u : 0u;
    const std::string_view body_sv = sv.substr(bom_preview);

    TapeBuilder tape(doc, Format::Yaml, body_sv.data(), body_sv.size(), (body_sv.size() / 3u) + 32u);
    YamlLexSession session(raw_input, validate_utf8, tape.arena());
    if (!session.check_bom_and_prolog(err)) {
        dedup.release_if_huge(262144u);
        return session.normalize_error(err);
    }

    YamlTapeEngine eng(session, tape, dedup);
    if (!eng.run(err) || !session.finish_stream(err)) {
        dedup.release_if_huge(262144u);
        return session.normalize_error(err);
    }
    dedup.release_if_huge(262144u);
    return {};
}

} // namespace detail

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    detail::write_dom_yaml(sink, doc.root(), 0u);
    return sink.to_string();
}

} // namespace flexser::yaml
