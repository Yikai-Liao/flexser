// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/yaml.hpp>

#include <flexser/core/escape.hpp>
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

namespace flexser::yaml {
namespace detail {

namespace {

[[nodiscard]] constexpr bool yaml_ws(char c) noexcept {
    return c == ' ' || c == '\t';
}

[[nodiscard]] constexpr bool yaml_forbidden_ctrl(uint8_t b) noexcept {
    return (b < 0x20u && b != '\t' && b != '\n' && b != '\r') || b == 0x7Fu;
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
        case 'a':  out.push_back('\x07'); return true;
        case 'b':  out.push_back('\b'); return true;
        case 't': case '\t': out.push_back('\t'); return true;
        case 'n':  out.push_back('\n'); return true;
        case 'v':  out.push_back('\x0B'); return true;
        case 'f':  out.push_back('\f'); return true;
        case 'r':  out.push_back('\r'); return true;
        case 'e':  out.push_back('\x1B'); return true;
        case ' ':  out.push_back(' '); return true;
        case '"':  out.push_back('"'); return true;
        case '/':  out.push_back('/'); return true;
        case '\\': out.push_back('\\'); return true;
        case 'N':  out.append("\xC2\x85", 2); return true;
        case '_':  out.append("\xC2\xA0", 2); return true;
        case 'L':  out.append("\xE2\x80\xA8", 3); return true;
        case 'P':  out.append("\xE2\x80\xA9", 3); return true;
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

class YamlGraphEngine {
public:
    YamlGraphEngine(std::string_view src, TapeBuilder& tb)
        : src_(src), tb_(tb),
          budget_(src.size() + std::min<size_t>(src.size(), 128u * 1024u) * 64u + 1024u * 1024u) {
        tag_handles_["!"] = "!";
        tag_handles_["!!"] = "tag:yaml.org,2002:";
    }

    [[nodiscard]] Result<void> parse_into_tape(size_t bom_off) {
        for (size_t i = 0; i < src_.size(); ++i) {
            if (yaml_forbidden_ctrl(static_cast<uint8_t>(src_[i]))) {
                return Error{ErrorCode::InvalidSyntax, bom_off + i, "forbidden control byte in YAML"};
            }
        }
        if (!parse_prolog_and_directives()) { err_.offset += bom_off; return err_; }

        skip_blank_and_comments();
        if (eof() || at_doc_end_marker()) {
            if (at_doc_end_marker()) {
                pos_ += 3u;
                if (!consume_trailing_stream()) { err_.offset += bom_off; return err_; }
            }
            tb_.emit_leaf(NodeKind::Null, 0u, 0u, 0u, false, 0u, 0u, false);
            tb_.finish();
            return {};
        }

        uint32_t root_id = 0;
        if (!parse_block_node(-1, true, 0u, root_id)) { err_.offset += bom_off; return err_; }

        skip_blank_and_comments();
        if (!eof()) {
            if (at_doc_end_marker()) {
                pos_ += 3u;
                if (!consume_trailing_stream()) { err_.offset += bom_off; return err_; }
            } else {
                return Error{ErrorCode::InvalidSyntax, bom_off + pos_, "unexpected trailing content or multi-doc YAML"};
            }
        }

        if (!emit_node(0u, 0u, 0u, false, root_id, 0u)) {
            err_.offset += bom_off;
            return err_;
        }
        tb_.finish();
        return {};
    }

private:
    struct GraphNode {
        NodeKind kind = NodeKind::Null;
        std::string scalar;
        std::vector<uint32_t> children;
        size_t offset = 0;
        bool borrowed = false;
        bool merge_key = false;
        bool open = false;
    };

    struct NodeProps { std::string anchor; std::string resolved_tag; };

    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] char peek(size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }
    bool fail(ErrorCode c, size_t off, const char* msg) noexcept {
        if (err_.code == ErrorCode::Ok) err_ = Error{c, off, msg};
        return false;
    }
    bool charge(size_t bytes, size_t off) noexcept {
        if (bytes > budget_) return fail(ErrorCode::InputTooLarge, off, "YAML expansion budget exceeded");
        budget_ -= bytes;
        return true;
    }
    [[nodiscard]] int current_column() const noexcept {
        size_t p = pos_;
        while (p > 0 && src_[p - 1u] != '\n' && src_[p - 1u] != '\r') --p;
        return static_cast<int>(pos_ - p);
    }
    [[nodiscard]] bool at_line_start() const noexcept {
        return pos_ == 0 || src_[pos_ - 1u] == '\n' || src_[pos_ - 1u] == '\r';
    }
    [[nodiscard]] bool at_marker(const char* m3) const noexcept {
        return at_line_start() && pos_ + 3u <= src_.size() && std::memcmp(src_.data() + pos_, m3, 3) == 0 &&
               (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || src_[pos_ + 3u] == '\n' || src_[pos_ + 3u] == '\r');
    }
    [[nodiscard]] bool at_doc_start_marker() const noexcept { return at_marker("---"); }
    [[nodiscard]] bool at_doc_end_marker() const noexcept { return at_marker("..."); }

    void skip_inline_ws() noexcept { while (!eof() && yaml_ws(src_[pos_])) ++pos_; }
    void skip_to_eol() noexcept { while (!eof() && src_[pos_] != '\n' && src_[pos_] != '\r') ++pos_; }

    bool consume_newline() noexcept {
        if (eof()) return false;
        if (src_[pos_] == '\r') { ++pos_; if (!eof() && src_[pos_] == '\n') ++pos_; return true; }
        if (src_[pos_] == '\n') { ++pos_; return true; }
        return false;
    }

    void skip_blank_and_comments() noexcept {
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

    bool advance_to_block_token(int& out_col, int min_tab_free_indent = 0) {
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
                        return fail(ErrorCode::InvalidSyntax, pos_, "tabs cannot be used for YAML block indentation");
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

    bool parse_prolog_and_directives() {
        bool saw_yaml = false, saw_any = false;
        for (;;) {
            skip_blank_and_comments();
            if (eof()) return !saw_any || fail(ErrorCode::InvalidSyntax, pos_, "YAML directives require '---'");
            if (at_doc_start_marker()) {
                pos_ += 3u; skip_inline_ws();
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
                    if (saw_yaml) return fail(ErrorCode::InvalidSyntax, doff, "duplicate %YAML directive");
                    saw_yaml = true;
                    skip_inline_ws();
                    const size_t vs = pos_;
                    while (!eof() && ((peek() >= '0' && peek() <= '9') || peek() == '.')) ++pos_;
                    const std::string_view ver = src_.substr(vs, pos_ - vs);
                    if (ver.size() < 3u || ver[0] != '1' || ver[1] != '.') return fail(ErrorCode::InvalidSyntax, vs, "unsupported %YAML version");
                    skip_inline_ws();
                    if (!eof() && peek() == '#') skip_to_eol();
                    if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "trailing garbage on %YAML");
                } else if (dn == "TAG") {
                    skip_inline_ws();
                    const size_t hs = pos_;
                    if (peek() != '!') return fail(ErrorCode::InvalidSyntax, pos_, "invalid %TAG handle");
                    ++pos_;
                    while (!eof() && !yaml_ws(peek()) && peek() != '!' && peek() != '\n' && peek() != '\r') ++pos_;
                    if (peek() == '!') ++pos_;
                    const std::string_view handle = src_.substr(hs, pos_ - hs);
                    skip_inline_ws();
                    const size_t ps = pos_;
                    while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                    const std::string_view prefix = src_.substr(ps, pos_ - ps);
                    if (prefix.empty()) return fail(ErrorCode::InvalidSyntax, ps, "missing %TAG prefix");
                    tag_handles_[std::string(handle)] = std::string(prefix);
                    skip_inline_ws();
                    if (!eof() && peek() == '#') skip_to_eol();
                    if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "trailing garbage on %TAG");
                } else {
                    skip_to_eol();
                    (void)consume_newline();
                }
                continue;
            }
            return !saw_any || fail(ErrorCode::InvalidSyntax, pos_, "expected '---' after YAML directives");
        }
    }

    bool consume_trailing_stream() {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "invalid characters after '...'");
        for (;;) {
            skip_blank_and_comments();
            if (eof()) return true;
            if (at_doc_end_marker()) {
                pos_ += 3u; skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                if (!eof() && !consume_newline()) return fail(ErrorCode::InvalidSyntax, pos_, "bad '...'");
                continue;
            }
            return fail(ErrorCode::InvalidSyntax, pos_, "Document holds one YAML document");
        }
    }

    uint32_t alloc_node(NodeKind k, size_t off) {
        const auto id = static_cast<uint32_t>(nodes_.size());
        GraphNode n{}; n.kind = k; n.offset = off;
        nodes_.push_back(std::move(n));
        return id;
    }

    bool parse_properties(NodeProps& props, bool in_flow) {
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
                if (pos_ == st) return fail(ErrorCode::InvalidSyntax, aoff, "empty YAML anchor name");
                props.anchor.assign(src_.substr(st, pos_ - st));
                continue;
            }
            if (peek() == '!' && props.resolved_tag.empty()) {
                const size_t toff = pos_++;
                if (peek() == '<') {
                    ++pos_;
                    const size_t us = pos_;
                    while (!eof() && peek() != '>' && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r') ++pos_;
                    if (peek() != '>' || pos_ == us) return fail(ErrorCode::InvalidSyntax, toff, "malformed verbatim tag");
                    props.resolved_tag.assign(src_.substr(us, pos_ - us));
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
                    if (rest.empty()) props.resolved_tag = "!";
                    else if (rest.front() == '!') {
                        auto it = tag_handles_.find("!!");
                        props.resolved_tag = (it != tag_handles_.end() ? it->second : "tag:yaml.org,2002:") + std::string(rest.substr(1u));
                    } else {
                        const size_t b2 = rest.find('!');
                        if (b2 != std::string_view::npos) {
                            auto it = tag_handles_.find("!" + std::string(rest.substr(0, b2 + 1u)));
                            if (it == tag_handles_.end()) return fail(ErrorCode::InvalidSyntax, toff, "undeclared YAML %TAG handle");
                            props.resolved_tag = it->second + std::string(rest.substr(b2 + 1u));
                        } else {
                            props.resolved_tag = "!" + std::string(rest);
                        }
                    }
                }
                continue;
            }
            break;
        }
        return true;
    }

    bool apply_scalar_tag(GraphNode& n, bool plain_style, const std::string& tag, size_t off) {
        if (tag == "!") { n.kind = NodeKind::String; return true; }
        if (tag.empty()) {
            n.kind = plain_style ? core::classify_yaml_core_scalar(n.scalar) : NodeKind::String;
            n.merge_key = plain_style && (n.scalar == "<<");
            return true;
        }
        if (tag == "tag:yaml.org,2002:str") { n.kind = NodeKind::String; return true; }
        if (tag == "tag:yaml.org,2002:merge") { n.kind = NodeKind::String; n.merge_key = (n.scalar == "<<"); return true; }
        const NodeKind inf = core::classify_yaml_core_scalar(n.scalar);
        if (tag == "tag:yaml.org,2002:null")  return inf == NodeKind::Null ? (n.kind = NodeKind::Null, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!null");
        if (tag == "tag:yaml.org,2002:bool")  return inf == NodeKind::Bool ? (n.kind = NodeKind::Bool, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!bool");
        if (tag == "tag:yaml.org,2002:int")   return inf == NodeKind::Int ? (n.kind = NodeKind::Int, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!int");
        if (tag == "tag:yaml.org,2002:float") return (inf == NodeKind::Int || inf == NodeKind::Float) ? (n.kind = NodeKind::Float, true) : fail(ErrorCode::InvalidSyntax, off, "invalid !!float");
        if (tag.starts_with("tag:yaml.org,2002:")) return fail(ErrorCode::InvalidSyntax, off, "unsupported YAML core tag");
        n.kind = NodeKind::String;
        return true;
    }

    bool parse_alias_node(uint32_t& out_id) {
        const size_t aoff = pos_++, st = pos_;
        while (!eof() && !yaml_ws(peek()) && peek() != '\n' && peek() != '\r' &&
               peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') {
            if (peek() == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                                  src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == '}')) break;
            ++pos_;
        }
        const std::string_view name = src_.substr(st, pos_ - st);
        if (name.empty()) return fail(ErrorCode::InvalidSyntax, aoff, "empty YAML alias");
        const auto it = anchors_.find(std::string(name));
        if (it == anchors_.end()) return fail(ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
        if (nodes_[it->second].open) return fail(ErrorCode::InvalidSyntax, aoff, "cyclic YAML alias");
        out_id = it->second;
        return true;
    }

    bool parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, GraphNode& node) {
        const size_t q_open = pos_++, raw_start = pos_;
        std::string out;
        bool multi_or_esc = false;
        while (!eof()) {
            const char c = src_[pos_];
            if (c == q) {
                if (q == '\'' && pos_ + 1u < src_.size() && src_[pos_ + 1u] == '\'') {
                    if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                    out.push_back('\''); pos_ += 2u; continue;
                }
                const size_t qc = pos_++;
                if (!multi_or_esc) {
                    node.scalar.assign(src_.substr(raw_start, qc - raw_start));
                    node.borrowed = true; node.offset = raw_start;
                } else {
                    node.scalar = std::move(out); node.borrowed = false;
                }
                return true;
            }
            if (c == '\\' && q == '"') {
                if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                ++pos_;
                bool esc_nl = false;
                if (!decode_yaml_dq_escape(src_, pos_, out, esc_nl)) return fail(ErrorCode::InvalidEscape, q_open, "invalid escape in YAML string");
                if (esc_nl && !in_flow && (at_doc_start_marker() || at_doc_end_marker()))
                    return fail(ErrorCode::InvalidSyntax, pos_, "document marker inside quoted string");
                continue;
            }
            if (c == '\n' || c == '\r') {
                if (!multi_or_esc) { out.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                while (!out.empty() && yaml_ws(out.back())) out.pop_back();
                size_t empty_lines = 0;
                (void)consume_newline();
                for (;;) {
                    const size_t ls = pos_;
                    while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                    if (pos_ == ls && (at_doc_start_marker() || at_doc_end_marker()))
                        return fail(ErrorCode::UnclosedQuote, q_open, "document marker inside unclosed quote");
                    if (!eof() && (src_[pos_] == '\n' || src_[pos_] == '\r')) { ++empty_lines; (void)consume_newline(); continue; }
                    if (!in_flow && min_cont_indent > 0 && static_cast<int>(pos_ - ls) < min_cont_indent)
                        return fail(ErrorCode::InvalidSyntax, pos_, "under-indented multiline YAML quoted scalar");
                    break;
                }
                if (empty_lines == 0) out.push_back(' '); else out.append(empty_lines, '\n');
                continue;
            }
            if (multi_or_esc) out.push_back(c);
            ++pos_;
        }
        return fail(ErrorCode::UnclosedQuote, q_open, "unclosed YAML quoted scalar");
    }

    bool parse_block_scalar(int parent_indent, GraphNode& node) {
        const size_t hdr_off = pos_;
        const bool folded = (src_[pos_++] == '>');
        int chomp = 0, exp_ind = 0;
        for (int k = 0; k < 2 && !eof(); ++k) {
            const char c = peek();
            if ((c == '-' || c == '+') && chomp == 0) { chomp = (c == '-') ? -1 : 1; ++pos_; }
            else if (c >= '1' && c <= '9' && exp_ind == 0) { exp_ind = c - '0'; ++pos_; }
            else break;
        }
        skip_inline_ws();
        if (!eof() && peek() != '\n' && peek() != '\r' && peek() != '#')
            return fail(ErrorCode::InvalidSyntax, pos_, "invalid YAML block scalar header");
        if (!eof() && peek() == '#') {
            if (pos_ > hdr_off + 1u && !yaml_ws(src_[pos_ - 1u]))
                return fail(ErrorCode::InvalidSyntax, pos_, "missing space before '#' in block header");
            skip_to_eol();
        }
        (void)consume_newline();

        const int base_ind = (parent_indent < 0) ? 0 : parent_indent;
        const int min_ind = (exp_ind > 0) ? (base_ind + exp_ind) : (parent_indent + 1);
        int content_ind = (exp_ind > 0) ? min_ind : -1, max_lead_sp = 0;
        struct BLine { std::string_view text; int sp = 0; bool blank = false, more = false; };
        std::vector<BLine> lines;

        while (!eof()) {
            const size_t ls = pos_;
            while (!eof() && src_[pos_] == ' ') ++pos_;
            const int sp = static_cast<int>(pos_ - ls);
            if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = ls; break; }
            if (eof() || src_[pos_] == '\n' || src_[pos_] == '\r') {
                (void)consume_newline();
                if (content_ind < 0 && sp > max_lead_sp) max_lead_sp = sp;
                lines.push_back(BLine{{}, sp, true, false});
                continue;
            }
            if (sp < min_ind || (content_ind >= 0 && sp < content_ind)) {
                if (src_[pos_] == '\t' && sp < min_ind) return fail(ErrorCode::InvalidSyntax, pos_, "tab indent in block scalar");
                pos_ = ls; break;
            }
            if (content_ind < 0) {
                content_ind = sp;
                if (max_lead_sp > content_ind) return fail(ErrorCode::InvalidSyntax, ls, "leading blank exceeds block scalar indent");
            }
            const size_t cb = ls + static_cast<size_t>(content_ind);
            skip_to_eol();
            const std::string_view sl = src_.substr(cb, pos_ - cb);
            (void)consume_newline();
            lines.push_back(BLine{sl, sp, false, (sp > content_ind) || (!sl.empty() && sl.front() == '\t')});
        }

        size_t last = lines.size();
        while (last > 0 && lines[last - 1u].blank) --last;
        std::string out;
        if (last == 0) {
            if (chomp == 1) out.append(lines.size(), '\n');
        } else if (!folded) {
            for (size_t i = 0; i < last; ++i) {
                if (lines[i].blank) {
                    if (content_ind > 0 && lines[i].sp > content_ind) out.append(static_cast<size_t>(lines[i].sp - content_ind), ' ');
                } else out.append(lines[i].text);
                if (i + 1u < last) out.push_back('\n');
            }
            if (chomp >= 0) out.push_back('\n');
            if (chomp == 1) {
                for (size_t i = last; i < lines.size(); ++i) {
                    if (content_ind > 0 && lines[i].sp > content_ind) out.append(static_cast<size_t>(lines[i].sp - content_ind), ' ');
                    out.push_back('\n');
                }
            }
        } else {
            for (size_t i = 0; i < last;) {
                if (lines[i].blank) { out.push_back('\n'); ++i; continue; }
                out.append(lines[i].text);
                const bool pm = lines[i].more;
                size_t j = i + 1u, bcnt = 0;
                if (j >= last) break;
                while (j < last && lines[j].blank && !(content_ind > 0 && lines[j].sp > content_ind)) { ++bcnt; ++j; }
                const bool nm = (j < last) && (lines[j].more || lines[j].blank);
                if (pm || nm) out.append(bcnt + 1u, '\n');
                else if (bcnt == 0) out.push_back(' ');
                else out.append(bcnt, '\n');
                i = j;
            }
            if (chomp >= 0) out.push_back('\n');
            if (chomp == 1) out.append(lines.size() - last, '\n');
        }
        node.scalar = std::move(out);
        node.borrowed = false;
        return true;
    }

    bool parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, GraphNode& node) {
        const size_t start = pos_;
        const char c0 = peek();
        if (c0 == '@' || c0 == '`' || c0 == ',' || c0 == '[' || c0 == ']' || c0 == '{' || c0 == '}')
            return fail(ErrorCode::InvalidSyntax, start, "invalid starting character for YAML plain scalar");

        auto scan_seg = [&](size_t& seg_end, bool& hit_colon) noexcept {
            hit_colon = false;
            const size_t seg_start = pos_;
            while (!eof()) {
                const char c = src_[pos_];
                if (c == '\n' || c == '\r') break;
                if (c == '#' && pos_ > seg_start && yaml_ws(src_[pos_ - 1u])) break;
                if (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}')) break;
                if (c == ':' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                 src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r' ||
                                 (in_flow && (src_[pos_ + 1u] == ',' || src_[pos_ + 1u] == ']' || src_[pos_ + 1u] == '}')))) {
                    hit_colon = true; break;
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
            return fail(ErrorCode::InvalidSyntax, start, "invalid empty or '-' YAML plain scalar");
        if (stop_at_colon || hit_colon) {
            node.scalar.assign(first_seg); node.borrowed = true; node.offset = start; return true;
        }

        std::string folded;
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
                        if (!in_flow && sp < min_cont_indent) return fail(ErrorCode::InvalidSyntax, pos_, "tab indent in multiline scalar");
                        while (!eof() && yaml_ws(src_[pos_])) ++pos_;
                    }
                }
                if (sp == 0 && (at_doc_start_marker() || at_doc_end_marker())) { pos_ = saved; next_col = -1; break; }
                if (eof()) { pos_ = saved; next_col = -1; break; }
                if (src_[pos_] == '\n' || src_[pos_] == '\r') { ++empty_lines; (void)consume_newline(); continue; }
                if (src_[pos_] == '#') { pos_ = saved; next_col = -1; break; }
                next_col = sp; break;
            }
            if (next_col < 0 || (!in_flow && next_col < min_cont_indent)) { pos_ = saved; break; }
            if (in_flow && (peek() == ',' || peek() == '[' || peek() == ']' || peek() == '{' || peek() == '}')) { pos_ = saved; break; }
            if (!in_flow && (peek() == '-' || peek() == '?' || peek() == ':') &&
                (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                pos_ = saved; break;
            }
            const size_t cs = pos_;
            size_t ce = cs;
            bool cc = false;
            scan_seg(ce, cc);
            if (cc || ce == cs) { pos_ = saved; break; }
            if (!is_multi) { is_multi = true; folded.assign(first_seg); }
            if (empty_lines == 0) folded.push_back(' '); else folded.append(empty_lines, '\n');
            folded.append(src_.substr(cs, ce - cs));
        }

        if (!is_multi) { node.scalar.assign(first_seg); node.borrowed = true; node.offset = start; }
        else { node.scalar = std::move(folded); node.borrowed = false; }
        return true;
    }

    void skip_flow_ws() noexcept {
        for (;;) {
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!consume_newline()) break;
        }
    }

    bool parse_flow_sequence(size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML flow depth exceeded");
        const size_t ooff = pos_++;
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:seq" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, ooff, "tag mismatch on YAML sequence");
        const uint32_t id = alloc_node(NodeKind::Array, ooff);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        skip_flow_ws();
        if (peek() == ']') { ++pos_; nodes_[id].open = false; out_id = id; return true; }
        for (;;) {
            skip_flow_ws();
            if (eof()) return fail(ErrorCode::UnexpectedEof, ooff, "unclosed YAML '['");
            if (peek() == ']') { ++pos_; break; }
            if (peek() == ',') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected ',' in YAML flow sequence");
            uint32_t eid = 0;
            if (!parse_flow_node(depth + 1u, false, eid)) return false;
            skip_flow_ws();
            if (peek() == ':') {
                ++pos_; skip_flow_ws();
                uint32_t vid = (peek() == ',' || peek() == ']') ? alloc_node(NodeKind::Null, pos_) : 0u;
                if (vid == 0u && !parse_flow_node(depth + 1u, false, vid)) return false;
                const uint32_t pm = alloc_node(NodeKind::Object, nodes_[eid].offset);
                nodes_[pm].children.push_back(eid);
                nodes_[pm].children.push_back(vid);
                eid = pm;
                skip_flow_ws();
            }
            nodes_[id].children.push_back(eid);
            if (peek() == ',') { ++pos_; skip_flow_ws(); if (peek() == ']') { ++pos_; break; } continue; }
            if (peek() == ']') { ++pos_; break; }
            return fail(ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_flow_mapping(size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML flow depth exceeded");
        const size_t ooff = pos_++;
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:map" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, ooff, "tag mismatch on YAML mapping");
        const uint32_t id = alloc_node(NodeKind::Object, ooff);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        skip_flow_ws();
        if (peek() == '}') { ++pos_; nodes_[id].open = false; out_id = id; return true; }
        for (;;) {
            skip_flow_ws();
            if (eof()) return fail(ErrorCode::UnexpectedEof, ooff, "unclosed YAML '{'");
            if (peek() == '}') { ++pos_; break; }
            if (peek() == ',') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected ',' in YAML flow mapping");
            bool exp_q = false;
            if (peek() == '?' && (pos_ + 1u >= src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                exp_q = true; ++pos_; skip_flow_ws();
            }
            uint32_t kid = (peek() == ':') ? alloc_node(NodeKind::String, pos_) : 0u;
            if (kid == 0u && !parse_flow_node(depth + 1u, true, kid)) return false;
            skip_flow_ws();
            uint32_t vid = 0;
            if (peek() == ':') {
                ++pos_; skip_flow_ws();
                if (peek() == ',' || peek() == '}') vid = alloc_node(NodeKind::Null, pos_);
                else if (!parse_flow_node(depth + 1u, false, vid)) return false;
            } else if (exp_q || peek() == ',' || peek() == '}') {
                vid = alloc_node(NodeKind::Null, pos_);
            } else return fail(ErrorCode::InvalidSyntax, pos_, "expected ':' in YAML flow mapping");
            nodes_[id].children.push_back(kid);
            nodes_[id].children.push_back(vid);
            skip_flow_ws();
            if (peek() == ',') { ++pos_; skip_flow_ws(); if (peek() == '}') { ++pos_; break; } continue; }
            if (peek() == '}') { ++pos_; break; }
            return fail(ErrorCode::InvalidSyntax, pos_, "expected ',' or '}' in YAML flow mapping");
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_flow_node(size_t depth, bool is_key, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        skip_inline_ws();
        if (peek() == '*') return parse_alias_node(out_id);
        NodeProps props{};
        const size_t poff = pos_;
        if (!parse_properties(props, true)) return false;
        skip_inline_ws();
        if (peek() == '[') return parse_flow_sequence(depth, props, out_id);
        if (peek() == '{') return parse_flow_mapping(depth, props, out_id);
        const uint32_t id = alloc_node(NodeKind::Null, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), 0, true, nodes_[id])) return false;
        } else if (peek() != ',' && peek() != ']' && peek() != '}' && !(is_key && peek() == ':')) {
            if (!parse_plain_scalar(0, true, is_key, nodes_[id])) return false;
        }
        if (!apply_scalar_tag(nodes_[id], plain, props.resolved_tag, poff)) return false;
        out_id = id;
        return true;
    }

    [[nodiscard]] bool starts_block_mapping_at_pos() const noexcept {
        if (eof()) return false;
        const char c0 = src_[pos_];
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

    bool parse_block_sequence(int seq_indent, size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:seq" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, pos_, "tag mismatch on YAML block sequence");
        const uint32_t id = alloc_node(NodeKind::Array, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        for (;;) {
            int col = -1;
            if (!advance_to_block_token(col, seq_indent)) return false;
            if (col != seq_indent || eof() || at_doc_end_marker() || at_doc_start_marker()) break;
            if (peek() != '-' || !(pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                   src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) break;
            ++pos_;
            while (!eof() && yaml_ws(src_[pos_])) ++pos_;
            uint32_t eid = 0;
            if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                if (!eof() && peek() == '#') skip_to_eol();
                (void)consume_newline();
                int nc = -1;
                if (!advance_to_block_token(nc, seq_indent)) return false;
                if (nc <= seq_indent || eof() || at_doc_end_marker()) eid = alloc_node(NodeKind::Null, pos_);
                else if (!parse_block_node(seq_indent, false, depth + 1u, eid)) return false;
            } else if (!parse_block_node(seq_indent, false, depth + 1u, eid)) return false;
            nodes_[id].children.push_back(eid);
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_block_mapping(int map_indent, size_t depth, const NodeProps& props, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        if (!props.resolved_tag.empty() && props.resolved_tag != "!" &&
            props.resolved_tag != "tag:yaml.org,2002:map" && props.resolved_tag.starts_with("tag:yaml.org,2002:"))
            return fail(ErrorCode::InvalidSyntax, pos_, "tag mismatch on YAML block mapping");
        const uint32_t id = alloc_node(NodeKind::Object, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = id;
        nodes_[id].open = true;
        bool first = true;
        for (;;) {
            int col = map_indent;
            if (!first) {
                if (!advance_to_block_token(col, map_indent)) return false;
                if (col != map_indent || eof() || at_doc_end_marker() || at_doc_start_marker()) break;
            }
            first = false;
            if (!starts_block_mapping_at_pos()) break;

            uint32_t kid = 0, vid = 0;
            if (peek() == '?' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                  src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                ++pos_; skip_inline_ws();
                if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                    if (!eof() && peek() == '#') skip_to_eol();
                    (void)consume_newline();
                    int kc = -1;
                    if (!advance_to_block_token(kc, map_indent)) return false;
                    if (kc > map_indent) { if (!parse_block_node(map_indent, false, depth + 1u, kid)) return false; }
                    else kid = alloc_node(NodeKind::String, pos_);
                } else if (!parse_block_node(map_indent, false, depth + 1u, kid)) return false;
                int vc = -1;
                if (!advance_to_block_token(vc, map_indent)) return false;
                if (vc == map_indent && peek() == ':' &&
                    (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
                    ++pos_;
                    if (!parse_mapping_value_after_colon(map_indent, depth + 1u, vid)) return false;
                } else vid = alloc_node(NodeKind::Null, pos_);
            } else {
                if (!parse_inline_mapping_key(map_indent, kid)) return false;
                skip_inline_ws();
                if (peek() != ':') return fail(ErrorCode::InvalidSyntax, pos_, "expected ':' after YAML key");
                ++pos_;
                if (!parse_mapping_value_after_colon(map_indent, depth + 1u, vid)) return false;
            }
            nodes_[id].children.push_back(kid);
            nodes_[id].children.push_back(vid);
        }
        nodes_[id].open = false; out_id = id; return true;
    }

    bool parse_inline_mapping_key(int map_indent, uint32_t& out_key_id) {
        if (peek() == '*') return parse_alias_node(out_key_id);
        NodeProps kprops{};
        const size_t poff = pos_;
        if (!parse_properties(kprops, false)) return false;
        skip_inline_ws();
        if (peek() == '[' || peek() == '{') return fail(ErrorCode::InvalidSyntax, pos_, "YAML mapping key must be scalar");
        const uint32_t kid = alloc_node(NodeKind::String, pos_);
        if (!kprops.anchor.empty()) anchors_[kprops.anchor] = kid;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), map_indent + 1, false, nodes_[kid])) return false;
        } else if (peek() != ':') {
            if (!parse_plain_scalar(map_indent + 1, false, true, nodes_[kid])) return false;
        }
        if (!apply_scalar_tag(nodes_[kid], plain, kprops.resolved_tag, poff)) return false;
        out_key_id = kid;
        return true;
    }

    bool parse_mapping_value_after_colon(int map_indent, size_t depth, uint32_t& out_val_id) {
        skip_inline_ws();
        if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            int nc = -1;
            if (!advance_to_block_token(nc, map_indent)) return false;
            if (eof() || at_doc_end_marker() || at_doc_start_marker() || nc < map_indent) {
                out_val_id = alloc_node(NodeKind::Null, pos_); return true;
            }
            if (nc == map_indent) {
                if (peek() == '-' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                                      src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r'))
                    return parse_block_node(map_indent, true, depth, out_val_id);
                out_val_id = alloc_node(NodeKind::Null, pos_); return true;
            }
            return parse_block_node(map_indent, true, depth, out_val_id);
        }
        return parse_inline_or_nested_value(map_indent, depth, out_val_id);
    }

    bool parse_inline_or_nested_value(int parent_indent, size_t depth, uint32_t& out_id) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, pos_, "YAML nesting exceeds 256");
        skip_inline_ws();
        if (peek() == '*') {
            if (!parse_alias_node(out_id)) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "trailing text after alias");
            (void)consume_newline();
            return true;
        }
        NodeProps props{};
        const size_t poff = pos_;
        if (!parse_properties(props, false)) return false;
        skip_inline_ws();
        if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            int nc = -1;
            if (!advance_to_block_token(nc, parent_indent)) return false;
            if (!eof() && !at_doc_end_marker() && !at_doc_start_marker() &&
                (nc > parent_indent ||
                 (nc == parent_indent && peek() == '-' &&
                  (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) || src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')))) {
                return parse_block_node_with_props(parent_indent, true, depth, props, poff, out_id);
            }
            const uint32_t nid = alloc_node(NodeKind::Null, poff);
            if (!props.anchor.empty()) anchors_[props.anchor] = nid;
            if (!apply_scalar_tag(nodes_[nid], true, props.resolved_tag, poff)) return false;
            out_id = nid;
            return true;
        }
        return finish_inline_scalar_or_flow(parent_indent, depth, props, poff, out_id);
    }

    bool finish_inline_scalar_or_flow(int parent_indent, size_t depth, const NodeProps& props, size_t poff, uint32_t& out_id) {
        if (peek() == '[' || peek() == '{') {
            const bool ok = (peek() == '[') ? parse_flow_sequence(depth, props, out_id) : parse_flow_mapping(depth, props, out_id);
            if (!ok) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "trailing content after flow collection");
            (void)consume_newline();
            return true;
        }
        if (peek() == '|' || peek() == '>') {
            const uint32_t bid = alloc_node(NodeKind::String, pos_);
            if (!props.anchor.empty()) anchors_[props.anchor] = bid;
            if (!parse_block_scalar(parent_indent, nodes_[bid]) || !apply_scalar_tag(nodes_[bid], false, props.resolved_tag, poff)) return false;
            out_id = bid;
            return true;
        }
        const uint32_t sid = alloc_node(NodeKind::Null, pos_);
        if (!props.anchor.empty()) anchors_[props.anchor] = sid;
        bool plain = true;
        if (peek() == '"' || peek() == '\'') {
            plain = false;
            if (!parse_quoted_scalar(peek(), parent_indent + 1, false, nodes_[sid])) return false;
        } else if (!parse_plain_scalar(parent_indent + 1, false, false, nodes_[sid])) return false;
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        if (!eof() && peek() != '\n' && peek() != '\r') return fail(ErrorCode::InvalidSyntax, pos_, "unexpected trailing tokens after YAML scalar");
        (void)consume_newline();
        if (!apply_scalar_tag(nodes_[sid], plain, props.resolved_tag, poff)) return false;
        out_id = sid;
        return true;
    }

    bool parse_block_node(int parent_indent, bool allow_indentless_seq, size_t depth, uint32_t& out_id) {
        int col = -1;
        if (!advance_to_block_token(col, parent_indent < 0 ? 0 : parent_indent)) return false;
        if (eof()) { out_id = alloc_node(NodeKind::Null, pos_); return true; }
        if (peek() == '*') {
            if (starts_block_mapping_at_pos()) return parse_block_mapping(col, depth, {}, out_id);
            if (!parse_alias_node(out_id)) return false;
            skip_inline_ws();
            if (!eof() && peek() == '#') skip_to_eol();
            (void)consume_newline();
            return true;
        }
        NodeProps props{};
        const size_t poff = pos_;
        if (peek() == '&' || peek() == '!') {
            const size_t saved = pos_;
            if (!parse_properties(props, false)) return false;
            skip_inline_ws();
            if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') {
                if (!eof() && peek() == '#') skip_to_eol();
                (void)consume_newline();
                int nc = -1;
                if (!advance_to_block_token(nc, parent_indent < 0 ? 0 : parent_indent)) return false;
                if (eof() || (nc < col && !(allow_indentless_seq && nc == parent_indent))) {
                    const uint32_t nid = alloc_node(NodeKind::Null, poff);
                    if (!props.anchor.empty()) anchors_[props.anchor] = nid;
                    if (!apply_scalar_tag(nodes_[nid], true, props.resolved_tag, poff)) return false;
                    out_id = nid;
                    return true;
                }
                return parse_block_node_with_props(parent_indent, allow_indentless_seq, depth, props, poff, out_id);
            }
            if (starts_block_mapping_at_pos()) { pos_ = saved; return parse_block_mapping(col, depth, {}, out_id); }
        }
        return parse_block_node_with_props(parent_indent, allow_indentless_seq, depth, props, poff, out_id);
    }

    bool parse_block_node_with_props(
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const NodeProps& props, size_t poff, uint32_t& out_id) {
        const int col = current_column();
        if (peek() == '-' && (pos_ + 1u == src_.size() || yaml_ws(src_[pos_ + 1u]) ||
                              src_[pos_ + 1u] == '\n' || src_[pos_ + 1u] == '\r')) {
            if (col > parent_indent || (allow_indentless_seq && col == parent_indent))
                return parse_block_sequence(col, depth, props, out_id);
            return fail(ErrorCode::InvalidSyntax, pos_, "under-indented YAML block sequence");
        }
        if (starts_block_mapping_at_pos()) {
            return (col > parent_indent) ? parse_block_mapping(col, depth, props, out_id)
                                         : fail(ErrorCode::InvalidSyntax, pos_, "under-indented YAML block mapping");
        }
        return finish_inline_scalar_or_flow(parent_indent, depth, props, poff, out_id);
    }

    bool collect_merged_members(
        const GraphNode& map, std::vector<std::pair<uint32_t, uint32_t>>& out_pairs,
        std::unordered_set<std::string_view>& seen_names, size_t depth) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, map.offset, "YAML merge depth exceeded");
        if (map.kind != NodeKind::Object) return fail(ErrorCode::InvalidSyntax, map.offset, "YAML '<<' merge requires mapping");
        std::unordered_set<std::string_view> own_keys;
        for (size_t i = 0; i < map.children.size(); i += 2u) {
            if (!charge(1u, map.offset)) return false;
            const uint32_t kid = map.children[i];
            const GraphNode& kn = nodes_[kid];
            if (kn.kind == NodeKind::Object || kn.kind == NodeKind::Array)
                return fail(ErrorCode::InvalidSyntax, kn.offset, "YAML mapping key must be scalar");
            if (!own_keys.insert(kn.scalar).second)
                return fail(ErrorCode::InvalidSyntax, kn.offset, "duplicate YAML mapping key");
            if (!kn.merge_key && seen_names.insert(kn.scalar).second)
                out_pairs.emplace_back(kid, map.children[i + 1u]);
        }
        for (size_t i = 0; i < map.children.size(); i += 2u) {
            if (!nodes_[map.children[i]].merge_key) continue;
            const GraphNode& mv = nodes_[map.children[i + 1u]];
            if (mv.kind == NodeKind::Array) {
                for (uint32_t eid : mv.children)
                    if (!collect_merged_members(nodes_[eid], out_pairs, seen_names, depth + 1u)) return false;
            } else if (!collect_merged_members(mv, out_pairs, seen_names, depth + 1u)) return false;
        }
        return true;
    }

    void materialize_span(const GraphNode& n, uint32_t& out_off, uint32_t& out_len, bool& out_arena) {
        out_len = static_cast<uint32_t>(n.scalar.size());
        if (n.borrowed) { out_off = static_cast<uint32_t>(n.offset); out_arena = false; return; }
        out_arena = true;
        out_off = n.scalar.empty() ? static_cast<uint32_t>(tb_.arena().size()) : tb_.arena().append(n.scalar);
    }

    bool emit_node(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, uint32_t id, size_t depth) {
        if (depth > 256u) return fail(ErrorCode::DepthLimitExceeded, nodes_[id].offset, "YAML alias nesting exceeds 256");
        const GraphNode& n = nodes_[id];
        if (!charge(sizeof(TapeNode) + n.scalar.size(), n.offset)) return false;

        if (n.kind == NodeKind::Array) {
            const uint32_t cidx = tb_.open_container(NodeKind::Array, parent_idx, koff, klen, karena);
            for (uint32_t cid : n.children) {
                if (!emit_node(cidx, 0u, 0u, false, cid, depth + 1u)) return false;
            }
            tb_.close_container(cidx);
            return true;
        }
        if (n.kind == NodeKind::Object) {
            const uint32_t cidx = tb_.open_container(NodeKind::Object, parent_idx, koff, klen, karena);
            bool simple = (n.children.size() <= 16u);
            for (size_t i = 0; simple && i < n.children.size(); i += 2u) simple = !nodes_[n.children[i]].merge_key;
            if (simple) {
                for (size_t i = 0; i < n.children.size(); i += 2u) {
                    if (!charge(1u, n.offset)) return false;
                    const GraphNode& kn = nodes_[n.children[i]];
                    if (kn.kind == NodeKind::Object || kn.kind == NodeKind::Array)
                        return fail(ErrorCode::InvalidSyntax, kn.offset, "YAML mapping key must be scalar");
                    for (size_t j = 0; j < i; j += 2u) {
                        if (kn.scalar == nodes_[n.children[j]].scalar)
                            return fail(ErrorCode::InvalidSyntax, kn.offset, "duplicate YAML mapping key");
                    }
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    materialize_span(kn, mk_off, mk_len, mk_arena);
                    if (!emit_node(cidx, mk_off, mk_len, mk_arena, n.children[i + 1u], depth + 1u)) return false;
                }
            } else {
                std::vector<std::pair<uint32_t, uint32_t>> members;
                std::unordered_set<std::string_view> seen;
                if (!collect_merged_members(n, members, seen, 0u)) return false;
                for (const auto [kid, vid] : members) {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    materialize_span(nodes_[kid], mk_off, mk_len, mk_arena);
                    if (!emit_node(cidx, mk_off, mk_len, mk_arena, vid, depth + 1u)) return false;
                }
            }
            tb_.close_container(cidx);
            return true;
        }
        if (n.kind == NodeKind::Null) {
            tb_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(n.offset), 0u, false);
            return true;
        }
        uint32_t voff = 0, vlen = 0; bool varena = false;
        materialize_span(n, voff, vlen, varena);
        tb_.emit_leaf(n.kind, parent_idx, koff, klen, karena, voff, vlen, varena,
                      (n.kind == NodeKind::Bool) && (n.scalar.size() == 4u));
        return true;
    }

    std::string_view src_;
    TapeBuilder& tb_;
    size_t pos_ = 0;
    size_t budget_ = 0;
    std::vector<GraphNode> nodes_;
    std::unordered_map<std::string, uint32_t> anchors_;
    std::unordered_map<std::string, std::string> tag_handles_;
    Error err_{ErrorCode::Ok, 0, {}};
};

} // namespace

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    if (raw_input.starts_with("\xFF\xFE") || raw_input.starts_with("\xFE\xFF")) {
        return Error{ErrorCode::InvalidUtf8, 0, "UTF-16 BOM unsupported in YAML stream"};
    }

    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);

    {
        TapeBuilder tape(doc, Format::Yaml, sv.data(), sv.size(), (sv.size() / 2u) + 8u);
        bool saw_non_ascii = false;
        Error fast_err{};
        const auto st = core::try_parse_indented_block_tape(sv, tape, dedup, saw_non_ascii, fast_err);
        dedup.release_if_huge(262144u);
        if (st == core::FastBlockStatus::Ok) [[likely]] {
            if (validate_utf8 && saw_non_ascii) [[unlikely]] {
                size_t bad = 0;
                if (!utf8::validate(sv, &bad)) {
                    return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
                }
            }
            return {};
        }
        if (st == core::FastBlockStatus::HardError) {
            fast_err.offset += bom;
            return fast_err;
        }
    }

    if (validate_utf8) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
        }
    }
    TapeBuilder full_tape(doc, Format::Yaml, sv.data(), sv.size(), (sv.size() / 24u) + 32u);
    return YamlGraphEngine(sv, full_tape).parse_into_tape(bom);
}

} // namespace detail

Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8) {
    thread_local core::FastKeyDedupTable tls_dedup;
    return detail::parse_into_scratch(doc, raw_input, validate_utf8, tls_dedup);
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_yaml(sink, doc.root(), 0u);
    return sink.to_string();
}

} // namespace flexser::yaml
