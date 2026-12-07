// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/yaml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/utf8_dfa.hpp>
#include <stria/stria.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace flexser::yaml {
namespace detail {

namespace {

[[nodiscard]] constexpr bool yaml_ws(char c) noexcept { return c == ' ' || c == '\t'; }
[[nodiscard]] constexpr bool yaml_eol(char c) noexcept { return c == '\n' || c == '\r'; }
[[nodiscard]] constexpr bool is_yaml_true_sv(std::string_view s) noexcept {
    return s.size() == 4u && (s[0] == 't' || s[0] == 'T');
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
            (u == ".inf" || u == ".Inf" || u == ".INF" || s == ".nan" || s == ".NaN" || s == ".NAN"))
            return NodeKind::Float;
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

constexpr auto kYamlEscLut = []() consteval {
    std::array<uint8_t, 128> t{};
    t.fill(0xFFu);
    t['0'] = '\0'; t['a'] = 0x07u; t['b'] = '\b'; t['t'] = '\t'; t['\t'] = '\t';
    t['n'] = '\n'; t['v'] = 0x0Bu; t['f'] = '\f'; t['r'] = '\r'; t['e'] = 0x1Bu;
    t[' '] = ' ';  t['"'] = '"';   t['/'] = '/';  t['\\'] = '\\';
    return t;
}();

[[nodiscard]] inline bool decode_yaml_dq_escape(
    std::string_view s, size_t& i, std::string& out, bool& escaped_newline) {
    escaped_newline = false;
    if (i >= s.size()) return false;
    const auto c = static_cast<uint8_t>(s[i++]);
    if (c == '\n' || c == '\r') {
        if (c == '\r' && i < s.size() && s[i] == '\n') ++i;
        while (i < s.size() && yaml_ws(s[i])) ++i;
        return escaped_newline = true;
    }
    if (c < 128u && kYamlEscLut[c] != 0xFFu) {
        out.push_back(static_cast<char>(kYamlEscLut[c]));
        return true;
    }
    if (c == 'N' || c == '_') { out.append(c == 'N' ? "\xC2\x85" : "\xC2\xA0", 2u); return true; }
    if (c == 'L' || c == 'P') { out.append(c == 'L' ? "\xE2\x80\xA8" : "\xE2\x80\xA9", 3u); return true; }
    if (c == 'u') {
        char u8[4]; char* ep = u8;
        if (!escape::detail::decode_u16_escape(s.data(), s.size(), i, ep)) return false;
        out.append(u8, static_cast<size_t>(ep - u8));
        return true;
    }
    if (c == 'x' || c == 'U') {
        const size_t digits = (c == 'x') ? 2u : 8u;
        uint32_t cp = 0;
        if (i + digits > s.size() || !escape::detail::parse_fixed_hex(s.data() + i, digits, cp)) return false;
        i += digits;
        char u8[4]; char* ep = u8;
        if (!escape::append_u32_utf8_checked(ep, cp)) return false;
        out.append(u8, static_cast<size_t>(ep - u8));
        return true;
    }
    return false;
}

struct YamlTagRef {
    std::string_view direct{};
    uint32_t arena_off = 0, arena_len = 0;
    [[nodiscard]] constexpr bool empty() const noexcept { return direct.empty() && arena_len == 0u; }
};

struct YamlNodeProps {
    std::string_view anchor{};
    YamlTagRef tag{};
};

struct YamlScalarTok {
    std::string_view sv{};
    NodeKind kind = NodeKind::Null;
    bool in_arena = false, plain_style = false, is_merge_key = false, bool_val = false;
    size_t src_off = 0;
};

class YamlParser {
public:
    struct AnchorRec { uint32_t dom_tape_idx = 0; bool open = false; };
    struct BLine { uint32_t off = 0, len = 0; int sp = 0; bool blank = false, more = false; };
    struct TagHandle { std::string_view handle{}, prefix{}; };
    struct TapeMergeItem { uint32_t closed_tape_idx = 0; size_t inline_pos = 0; };

    YamlParser(std::string_view raw_input, std::string_view body_sv, size_t bom,
               bool validate_utf8, TapeBuilder& tb, core::FastKeyDedupTable& dedup)
        : raw_input_(raw_input), src_(body_sv), bom_(bom),
          budget_(body_sv.size() + std::min<size_t>(body_sv.size(), 131072u) * 64u + 1048576u),
          validate_utf8_(validate_utf8), tb_(tb), emit_(tb, (body_sv.size() / 3u) + 32u), dedup_(dedup) {
        tag_handles_[0] = {"!", "!"};
        tag_handles_[1] = {"!!", "tag:yaml.org,2002:"};
    }

    [[nodiscard]] Error normalize_error(Error e) const noexcept {
        size_t bad = 0;
        if (validate_utf8_ && !src_.empty() && !utf8::validate(src_, &bad))
            return Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in YAML"};
        return e;
    }

    [[nodiscard]] Result<void> parse_stream() {
        Error err{};
        if (!check_prolog(err) || !run_root(err) || !finish_stream(err)) return normalize_error(err);
        return {};
    }

private:
    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] char peek(size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }
    [[nodiscard]] bool fail(Error& err, ErrorCode c, size_t off, const char* msg) const noexcept {
        err = Error{c, bom_ + off, msg};
        return false;
    }
    [[nodiscard]] bool charge(size_t bytes, size_t off, Error& err) noexcept {
        if (bytes > budget_) return fail(err, ErrorCode::InputTooLarge, off, "YAML expansion budget exceeded");
        budget_ -= bytes;
        return true;
    }
    [[nodiscard]] int current_column() const noexcept {
        size_t p = pos_;
        while (p > 0 && !yaml_eol(src_[p - 1u])) --p;
        return static_cast<int>(pos_ - p);
    }
    [[nodiscard]] bool at_line_start() const noexcept { return pos_ == 0 || yaml_eol(src_[pos_ - 1u]); }
    [[nodiscard]] bool at_doc_marker(char m) const noexcept {
        return at_line_start() && pos_ + 3u <= src_.size() &&
               src_[pos_] == m && src_[pos_ + 1u] == m && src_[pos_ + 2u] == m &&
               (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || yaml_eol(src_[pos_ + 3u]));
    }
    [[nodiscard]] bool at_doc_end_or_start() const noexcept { return at_doc_marker('-') || at_doc_marker('.'); }
    [[nodiscard]] bool at_indicator(char c, bool in_flow = false) const noexcept {
        if (peek() != c) return false;
        if (pos_ + 1u >= src_.size()) return true;
        const char nx = src_[pos_ + 1u];
        return yaml_ws(nx) || yaml_eol(nx) || (in_flow && (nx == ',' || nx == '}' || nx == ']'));
    }

    void skip_inline_ws() noexcept { while (!eof() && yaml_ws(src_[pos_])) ++pos_; }
    void skip_to_eol() noexcept {
        for (; pos_ < src_.size() && !yaml_eol(src_[pos_]); ++pos_)
            if (static_cast<uint8_t>(src_[pos_]) >= 0x80u) saw_non_ascii_ = true;
    }
    bool consume_newline() noexcept {
        if (eof() || !yaml_eol(src_[pos_])) return false;
        if (src_[pos_++] == '\r' && !eof() && src_[pos_] == '\n') ++pos_;
        return true;
    }
    void consume_line_tail() noexcept {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        (void)consume_newline();
    }
    [[nodiscard]] bool finish_line(Error& err, const char* msg) noexcept {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        return eof() || consume_newline() || fail(err, ErrorCode::InvalidSyntax, pos_, msg);
    }
    void skip_blank_and_comments() noexcept {
        for (;;) {
            const size_t lh = pos_;
            skip_inline_ws();
            if (eof()) return;
            if (src_[pos_] == '#') { skip_to_eol(); if (!consume_newline()) return; continue; }
            if (yaml_eol(src_[pos_])) { (void)consume_newline(); continue; }
            if (lh == 0 || yaml_eol(src_[lh - 1u])) pos_ = lh;
            return;
        }
    }
    void skip_flow_ws() noexcept {
        for (;;) {
            while (!eof() && (yaml_ws(src_[pos_]) || yaml_eol(src_[pos_]))) ++pos_;
            if (!eof() && src_[pos_] == '#') { skip_to_eol(); continue; }
            return;
        }
    }

    [[nodiscard]] bool check_prolog(Error& err) {
        if (raw_input_.size() >= 2u) {
            const auto b0 = static_cast<uint8_t>(raw_input_[0]), b1 = static_cast<uint8_t>(raw_input_[1]);
            if ((b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu)) {
                err = Error{ErrorCode::InvalidUtf8, 0u, "UTF-16 BOM unsupported"};
                return false;
            }
        }
        const size_t bad_ctrl = simd::find_forbidden_block_ctrl(src_.data(), src_.size());
        if (bad_ctrl < src_.size()) return fail(err, ErrorCode::InvalidSyntax, bad_ctrl, "forbidden control byte");

        bool saw_yaml = false, saw_any = false;
        for (;;) {
            skip_blank_and_comments();
            if (eof()) return !saw_any || fail(err, ErrorCode::InvalidSyntax, pos_, "YAML directives require '---'");
            if (at_doc_marker('-')) {
                pos_ += 3u;
                skip_inline_ws();
                if (!eof() && peek() == '#') skip_to_eol();
                return true;
            }
            if (!at_line_start() || peek() != '%')
                return !saw_any || fail(err, ErrorCode::InvalidSyntax, pos_, "expected '---' after directives");
            saw_any = true;
            const size_t doff = pos_++, ns = pos_;
            while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
            const std::string_view dn = src_.substr(ns, pos_ - ns);
            if (dn == "YAML") {
                if (saw_yaml) return fail(err, ErrorCode::InvalidSyntax, doff, "duplicate %YAML");
                saw_yaml = true;
                skip_inline_ws();
                const size_t vs = pos_;
                while (!eof() && (static_cast<uint8_t>(peek() - '0') <= 9u || peek() == '.')) ++pos_;
                const std::string_view ver = src_.substr(vs, pos_ - vs);
                if (ver.size() < 3u || ver[0] != '1' || ver[1] != '.' || !finish_line(err, "bad %YAML"))
                    return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, vs, "unsupported %YAML") : false;
            } else if (dn == "TAG") {
                skip_inline_ws();
                const size_t hs = pos_;
                if (peek() != '!') return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid %TAG handle");
                for (++pos_; !eof() && !yaml_ws(peek()) && peek() != '!' && !yaml_eol(peek());) ++pos_;
                if (peek() == '!') ++pos_;
                const std::string_view handle = src_.substr(hs, pos_ - hs);
                skip_inline_ws();
                const size_t ps = pos_;
                while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
                const std::string_view prefix = src_.substr(ps, pos_ - ps);
                if (prefix.empty() || !finish_line(err, "bad %TAG"))
                    return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, ps, "missing %TAG prefix") : false;
                size_t ti = 0;
                while (ti < num_tag_handles_ && tag_handles_[ti].handle != handle) ++ti;
                if (ti < num_tag_handles_) tag_handles_[ti].prefix = prefix;
                else if (num_tag_handles_ < tag_handles_.size()) tag_handles_[num_tag_handles_++] = {handle, prefix};
            } else {
                skip_to_eol();
                (void)consume_newline();
            }
        }
    }

    [[nodiscard]] bool finish_stream(Error& err) {
        while (!eof()) {
            if (at_doc_marker('.')) {
                pos_ += 3u;
                if (!finish_line(err, "bad '...'")) return false;
            }
            skip_blank_and_comments();
            if (!eof() && !at_doc_marker('.'))
                return fail(err, ErrorCode::InvalidSyntax, pos_, "unexpected trailing content or multi-doc");
        }
        return !validate_utf8_ || !saw_non_ascii_ || check_yaml_utf8(src_, bom_, err);
    }

    [[nodiscard]] bool advance_to_block_token(int& out_col, Error& err, int min_tab_free = 0) {
        skip_blank_and_comments();
        if (eof()) { out_col = -1; return true; }
        if (!at_line_start()) { skip_inline_ws(); out_col = current_column(); return true; }
        const size_t ls = pos_;
        while (!eof() && src_[pos_] == ' ') ++pos_;
        if (!eof() && src_[pos_] == '\t') {
            const int sp = static_cast<int>(pos_ - ls);
            size_t p = pos_;
            while (p < src_.size() && yaml_ws(src_[p])) ++p;
            if (p < src_.size() && !yaml_eol(src_[p]) && src_[p] != '#' &&
                (sp <= min_tab_free || src_[p] == '-' || src_[p] == '?' || src_[p] == ':'))
                return fail(err, ErrorCode::InvalidSyntax, pos_, "tabs forbidden for YAML indentation");
        }
        out_col = static_cast<int>(pos_ - ls);
        return true;
    }

    [[nodiscard]] bool has_key_colon_ahead(bool in_flow) const noexcept {
        if (eof()) return false;
        const char c0 = src_[pos_];
        if (!in_flow && at_indicator('-')) return false;
        if (!in_flow && at_indicator('?')) return true;
        if (c0 == '[' || c0 == '{' || (!in_flow && (c0 == '|' || c0 == '>')) || (in_flow && c0 == '*')) return false;
        size_t p = pos_;
        if (c0 == '"' || c0 == '\'') {
            const char q = src_[p++];
            while (p < src_.size() && !yaml_eol(src_[p])) {
                if (src_[p] == '\\' && q == '"' && p + 1u < src_.size()) { p += 2u; continue; }
                if (src_[p] == '\'' && q == '\'' && p + 1u < src_.size() && src_[p + 1u] == '\'') { p += 2u; continue; }
                if (src_[p++] == q) {
                    while (p < src_.size() && yaml_ws(src_[p])) ++p;
                    return p < src_.size() && src_[p] == ':' &&
                           (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || yaml_eol(src_[p + 1u]) ||
                            (in_flow && (src_[p + 1u] == ',' || src_[p + 1u] == ']')));
                }
            }
            return false;
        }
        for (; p < src_.size() && !yaml_eol(src_[p]); ++p) {
            const char c = src_[p];
            if (in_flow && (c == ',' || c == ']' || c == '[' || c == '{' || c == '}')) return false;
            if (c == '#' && p > pos_ && yaml_ws(src_[p - 1u])) return false;
            if (c == ':' && (p + 1u == src_.size() || yaml_ws(src_[p + 1u]) || yaml_eol(src_[p + 1u]) ||
                             (in_flow && (src_[p + 1u] == ',' || src_[p + 1u] == ']'))))
                return true;
        }
        return false;
    }

    [[nodiscard]] bool parse_properties(YamlNodeProps& props, bool in_flow, Error& err) {
        for (int iter = 0; iter < 2; ++iter) {
            if (in_flow) skip_flow_ws();
            else skip_inline_ws();
            if (peek() == '&' && props.anchor.empty()) {
                const size_t aoff = pos_++, st = pos_;
                while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
                       peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}') ++pos_;
                if (pos_ == st) return fail(err, ErrorCode::InvalidSyntax, aoff, "empty YAML anchor");
                props.anchor = src_.substr(st, pos_ - st);
                saw_non_ascii_ = true;
            } else if (peek() == '!' && props.tag.empty()) {
                const size_t toff = pos_++;
                saw_non_ascii_ = true;
                auto store_tag = [&](std::string_view pfx, std::string_view sfx) {
                    scratch_str_.assign(pfx); scratch_str_.append(sfx);
                    return YamlTagRef{{}, tb_.arena().append(scratch_str_), static_cast<uint32_t>(scratch_str_.size())};
                };
                if (peek() == '<') {
                    const size_t us = ++pos_;
                    while (!eof() && peek() != '>' && !yaml_ws(peek()) && !yaml_eol(peek())) ++pos_;
                    if (peek() != '>' || pos_ == us) return fail(err, ErrorCode::InvalidSyntax, toff, "bad verbatim tag");
                    props.tag = YamlTagRef{src_.substr(us, pos_++ - us), 0u, 0u};
                } else {
                    const size_t ts = pos_;
                    while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
                           peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}' &&
                           !at_indicator(':')) ++pos_;
                    const std::string_view rest = src_.substr(ts, pos_ - ts);
                    if (rest.empty()) props.tag = YamlTagRef{"!", 0u, 0u};
                    else if (rest.front() == '!') {
                        std::string_view pfx = "tag:yaml.org,2002:";
                        for (size_t ti = 0; ti < num_tag_handles_; ++ti)
                            if (tag_handles_[ti].handle == "!!") { pfx = tag_handles_[ti].prefix; break; }
                        props.tag = store_tag(pfx, rest.substr(1u));
                    } else if (const size_t b2 = rest.find('!'); b2 != std::string_view::npos) {
                        const std::string_view hname = src_.substr(toff, b2 + 2u);
                        size_t ti = 0;
                        while (ti < num_tag_handles_ && tag_handles_[ti].handle != hname) ++ti;
                        if (ti == num_tag_handles_) return fail(err, ErrorCode::InvalidSyntax, toff, "undeclared %TAG");
                        props.tag = store_tag(tag_handles_[ti].prefix, rest.substr(b2 + 1u));
                    } else {
                        props.tag = YamlTagRef{src_.substr(toff, pos_ - toff), 0u, 0u};
                    }
                }
            } else break;
        }
        return true;
    }

    [[nodiscard]] bool parse_alias_name(std::string_view& out_name, size_t& out_off, Error& err) {
        out_off = pos_++;
        const size_t st = pos_;
        while (!eof() && !yaml_ws(peek()) && !yaml_eol(peek()) &&
               peek() != ',' && peek() != '[' && peek() != ']' && peek() != '{' && peek() != '}' &&
               !at_indicator(':', true)) ++pos_;
        out_name = src_.substr(st, pos_ - st);
        return !out_name.empty() || fail(err, ErrorCode::InvalidSyntax, out_off, "empty YAML alias");
    }

    [[nodiscard]] uint32_t register_anchor(std::string_view name, uint32_t idx, bool open) {
        auto [it, ins] = anchor_map_.try_emplace(name, static_cast<uint32_t>(anchors_.size()));
        if (ins) { anchors_.push_back({idx, open}); return static_cast<uint32_t>(anchors_.size() - 1u); }
        anchors_[it->second] = {idx, open};
        return it->second;
    }
    void close_anchor(uint32_t id) noexcept { if (id < anchors_.size()) anchors_[id].open = false; }
    [[nodiscard]] const AnchorRec* find_anchor(std::string_view name) const noexcept {
        auto it = anchor_map_.find(name);
        return (it == anchor_map_.end()) ? nullptr : &anchors_[it->second];
    }

    [[nodiscard]] bool apply_scalar_tag(YamlScalarTok& tok, const YamlTagRef& tr, size_t off, Error& err) const noexcept {
        if (tr.empty()) [[likely]] {
            tok.kind = tok.plain_style ? classify_yaml_core_scalar(tok.sv) : NodeKind::String;
            tok.is_merge_key = tok.plain_style && (tok.sv == "<<");
            tok.bool_val = (tok.kind == NodeKind::Bool) && is_yaml_true_sv(tok.sv);
            return true;
        }
        const std::string_view tag = tr.arena_len ? tb_.arena().view(tr.arena_off, tr.arena_len) : tr.direct;
        if (tag == "!" || tag == "tag:yaml.org,2002:str") { tok.kind = NodeKind::String; tok.is_merge_key = false; return true; }
        if (tag == "tag:yaml.org,2002:merge") { tok.kind = NodeKind::String; tok.is_merge_key = (tok.sv == "<<"); return true; }
        if (!tag.starts_with("tag:yaml.org,2002:")) { tok.kind = NodeKind::String; return true; }
        const std::string_view sfx = tag.substr(18u);
        const NodeKind inf = classify_yaml_core_scalar(tok.sv);
        if (sfx == "null" && inf == NodeKind::Null) { tok.kind = NodeKind::Null; return true; }
        if (sfx == "bool" && inf == NodeKind::Bool) { tok.kind = NodeKind::Bool; tok.bool_val = is_yaml_true_sv(tok.sv); return true; }
        if (sfx == "int" && inf == NodeKind::Int) { tok.kind = NodeKind::Int; return true; }
        if (sfx == "float" && (inf == NodeKind::Int || inf == NodeKind::Float)) { tok.kind = NodeKind::Float; return true; }
        return fail(err, ErrorCode::InvalidSyntax, off, "invalid or unsupported YAML core tag");
    }

    [[nodiscard]] bool validate_container_tag(NodeKind kind, const YamlTagRef& tr, size_t off, Error& err) const noexcept {
        if (tr.empty()) [[likely]] return true;
        const std::string_view tag = tr.arena_len ? tb_.arena().view(tr.arena_off, tr.arena_len) : tr.direct;
        if (tag == "!" || !tag.starts_with("tag:yaml.org,2002:") ||
            (kind == NodeKind::Array && tag == "tag:yaml.org,2002:seq") ||
            (kind == NodeKind::Object && tag == "tag:yaml.org,2002:map")) return true;
        return fail(err, ErrorCode::InvalidSyntax, off, "mismatched YAML container tag");
    }

    [[nodiscard]] bool parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, YamlScalarTok& out, Error& err) {
        const size_t q_open = pos_++, raw_start = pos_;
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
                out = multi_or_esc ? make_arena_tok(raw_start, false)
                                   : YamlScalarTok{src_.substr(raw_start, qc - raw_start), NodeKind::String, false, false, false, false, bom_ + raw_start};
                return true;
            }
            if (c == '\\' && q == '"') {
                if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                ++pos_;
                bool esc_nl = false;
                if (!decode_yaml_dq_escape(src_, pos_, scratch_str_, esc_nl))
                    return fail(err, ErrorCode::InvalidEscape, q_open, "invalid escape in YAML string");
                if (esc_nl && !in_flow && at_doc_end_or_start())
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "document marker inside quoted string");
                continue;
            }
            if (yaml_eol(c)) {
                if (!multi_or_esc) { scratch_str_.assign(src_.substr(raw_start, pos_ - raw_start)); multi_or_esc = true; }
                while (!scratch_str_.empty() && yaml_ws(scratch_str_.back())) scratch_str_.pop_back();
                size_t empty_lines = 0;
                (void)consume_newline();
                for (;;) {
                    const size_t ls = pos_;
                    skip_inline_ws();
                    if (pos_ == ls && at_doc_end_or_start())
                        return fail(err, ErrorCode::UnclosedQuote, q_open, "document marker inside unclosed quote");
                    if (!eof() && yaml_eol(src_[pos_])) { ++empty_lines; (void)consume_newline(); continue; }
                    if (!in_flow && min_cont_indent > 0 && static_cast<int>(pos_ - ls) < min_cont_indent)
                        return fail(err, ErrorCode::InvalidSyntax, pos_, "under-indented multiline quoted scalar");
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

    [[nodiscard]] bool parse_block_scalar(int parent_indent, YamlScalarTok& out, Error& err) {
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
        if (!eof() && !yaml_eol(peek()) && peek() != '#')
            return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid YAML block scalar header");
        if (!eof() && peek() == '#') {
            if (pos_ > hdr_off + 1u && !yaml_ws(src_[pos_ - 1u]))
                return fail(err, ErrorCode::InvalidSyntax, pos_, "missing space before '#' in block header");
            skip_to_eol();
        }
        (void)consume_newline();

        const int min_ind = (exp_ind > 0) ? (std::max(0, parent_indent) + exp_ind) : (parent_indent + 1);
        int content_ind = (exp_ind > 0) ? min_ind : -1, max_lead_sp = 0;
        blines_.clear();
        while (!eof()) {
            const size_t ls = pos_;
            while (!eof() && src_[pos_] == ' ') ++pos_;
            const int sp = static_cast<int>(pos_ - ls);
            if (sp == 0 && at_doc_end_or_start()) { pos_ = ls; break; }
            if (eof() || yaml_eol(src_[pos_])) {
                (void)consume_newline();
                if (content_ind < 0 && sp > max_lead_sp) max_lead_sp = sp;
                blines_.push_back({0u, 0u, sp, true, false});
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
            (void)consume_newline();
            blines_.push_back({static_cast<uint32_t>(cb), sl_len, sp, false, (sp > content_ind) || (sl_len > 0u && src_[cb] == '\t')});
        }

        size_t last = blines_.size();
        while (last > 0 && blines_[last - 1u].blank) --last;
        scratch_str_.clear();
        if (last > 0) {
            if (!folded) {
                for (size_t i = 0; i < last; ++i) {
                    if (!blines_[i].blank) scratch_str_.append(src_.data() + blines_[i].off, blines_[i].len);
                    else if (content_ind > 0 && blines_[i].sp > content_ind)
                        scratch_str_.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
                    if (i + 1u < last) scratch_str_.push_back('\n');
                }
            } else {
                for (size_t i = 0; i < last;) {
                    if (blines_[i].blank) { scratch_str_.push_back('\n'); ++i; continue; }
                    scratch_str_.append(src_.data() + blines_[i].off, blines_[i].len);
                    size_t j = i + 1u, bcnt = 0;
                    if (j >= last) break;
                    while (j < last && blines_[j].blank && !(content_ind > 0 && blines_[j].sp > content_ind)) { ++bcnt; ++j; }
                    if (blines_[i].more || (j < last && (blines_[j].more || blines_[j].blank))) scratch_str_.append(bcnt + 1u, '\n');
                    else if (bcnt == 0) scratch_str_.push_back(' ');
                    else scratch_str_.append(bcnt, '\n');
                    i = j;
                }
            }
            if (chomp >= 0) scratch_str_.push_back('\n');
        }
        if (chomp == 1) {
            for (size_t i = last; i < blines_.size(); ++i) {
                if (!folded && content_ind > 0 && blines_[i].sp > content_ind)
                    scratch_str_.append(static_cast<size_t>(blines_[i].sp - content_ind), ' ');
                scratch_str_.push_back('\n');
            }
        }
        out = make_arena_tok(hdr_off, false);
        return true;
    }

    [[nodiscard]] bool parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, YamlScalarTok& out, Error& err) {
        const size_t start = pos_;
        const char c0 = peek();
        if (c0 == '@' || c0 == '`' || c0 == ',' || c0 == '[' || c0 == ']' || c0 == '{' || c0 == '}')
            return fail(err, ErrorCode::InvalidSyntax, start, "invalid starting char for YAML plain scalar");

        auto scan_seg = [&](size_t& seg_end, bool& hit_colon) noexcept {
            hit_colon = false;
            const size_t seg_start = pos_;
            for (; !eof(); ++pos_) {
                const char c = src_[pos_];
                if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
                if (yaml_eol(c)) break;
                if (c == '#' && pos_ > seg_start && yaml_ws(src_[pos_ - 1u])) break;
                if (in_flow && (c == ',' || c == '[' || c == ']' || c == '{' || c == '}')) break;
                if (at_indicator(':', in_flow)) { hit_colon = true; break; }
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
            out = {first_seg, NodeKind::String, false, true, false, false, bom_ + start};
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
                    if (p < src_.size() && !yaml_eol(src_[p]) && src_[p] != '#') {
                        if (!in_flow && sp < min_cont_indent)
                            return fail(err, ErrorCode::InvalidSyntax, pos_, "tab indent in multiline scalar");
                        skip_inline_ws();
                    }
                }
                if ((sp == 0 && at_doc_end_or_start()) || eof() || src_[pos_] == '#') { pos_ = saved; next_col = -1; break; }
                if (yaml_eol(src_[pos_])) { ++empty_lines; (void)consume_newline(); continue; }
                next_col = sp;
                break;
            }
            if (next_col < 0 || (!in_flow && next_col < min_cont_indent) ||
                (in_flow && (peek() == ',' || peek() == '[' || peek() == ']' || peek() == '{' || peek() == '}')) ||
                (!in_flow && (at_indicator('-') || at_indicator('?') || at_indicator(':')))) {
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

        out = is_multi ? make_arena_tok(start, true)
                       : YamlScalarTok{first_seg, NodeKind::String, false, true, false, false, bom_ + start};
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool try_lex_fast_bare_key(bool in_flow, YamlScalarTok& out) noexcept {
        const size_t n = src_.size();
        if (pos_ + 2u >= n) return false;
        const char* const b = src_.data();
        if (b[pos_] == '<' && b[pos_ + 1u] == '<' && b[pos_ + 2u] == ':') {
            const char nx = (pos_ + 3u < n) ? b[pos_ + 3u] : ' ';
            if (!yaml_ws(nx) && !yaml_eol(nx) && !(in_flow && (nx == ',' || nx == '}'))) return false;
            out = {std::string_view(b + pos_, 2u), NodeKind::String, false, true, true, false, bom_ + pos_};
            pos_ += 2u;
            return true;
        }
        if ((static_cast<uint8_t>((b[pos_] | 0x20) - 'a') > 25u) && b[pos_] != '_') return false;
        size_t p = pos_ + 1u;
        while (p < n && core::kIdentByteLut[static_cast<uint8_t>(b[p])]) ++p;
        if (p >= n || b[p] != ':') return false;
        const char nx = (p + 1u < n) ? b[p + 1u] : ' ';
        if (!yaml_ws(nx) && !yaml_eol(nx) && !(in_flow && (nx == ',' || nx == '}'))) return false;
        out = {std::string_view(b + pos_, p - pos_), NodeKind::String, false, true, false, false, bom_ + pos_};
        pos_ = p;
        return true;
    }

    [[nodiscard]] YamlScalarTok make_arena_tok(size_t off, bool plain) {
        const uint32_t aoff = tb_.arena().append(scratch_str_);
        return {tb_.arena().view(aoff, static_cast<uint32_t>(scratch_str_.size())),
                NodeKind::String, true, plain, false, false, bom_ + off};
    }

    void emit_null(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, size_t off) {
        (void)emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena, static_cast<uint32_t>(off), 0u, false, false);
    }

    [[nodiscard]] bool parse_quoted_or_plain(int ind, bool in_flow, bool stop_colon, YamlScalarTok& tok, Error& err) {
        return (peek() == '"' || peek() == '\'')
            ? parse_quoted_scalar(peek(), ind, in_flow, tok, err)
            : parse_plain_scalar(ind, in_flow, stop_colon, tok, err);
    }

    [[nodiscard]] bool emit_tagged_scalar(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        YamlScalarTok& tok, const YamlNodeProps& props, size_t poff, Error& err) {
        if (!apply_scalar_tag(tok, props.tag, poff, err)) return false;
        const uint32_t lidx = emit_scalar_tok(parent_idx, koff, klen, karena, tok);
        if (!props.anchor.empty()) (void)register_anchor(props.anchor, lidx, false);
        return true;
    }

    [[nodiscard]] bool run_root(Error& err) {
        int col = -1;
        if (!advance_to_block_token(col, err)) return false;
        if (eof() || at_doc_marker('.')) emit_null(0u, 0u, 0u, false, pos_);
        else if (!parse_block_node(0u, 0u, 0u, false, -1, true, 0u, err)) return false;
        emit_.finish();
        return true;
    }

    [[nodiscard]] bool check_and_insert_map_key(
        uint32_t open_map_idx, core::ScopeKeyGuard& guard,
        uint32_t koff, uint32_t klen, bool karena, size_t err_off, Error& err) {
        const char* kptr = karena ? (tb_.arena().base() + koff) : (src_.data() + koff);
        const char* kend = karena ? (tb_.arena().base() + tb_.arena().size()) : (src_.data() + src_.size());
        const auto res = guard.insert_unique(kptr, klen, kend, dedup_, dedup_init_, src_.size());
        if (res == core::KeyCheckResult::DuplicateExact ||
            (res == core::KeyCheckResult::PossibleLongDuplicate &&
             emit_.has_open_child_key(open_map_idx, std::string_view(kptr, klen), src_.data()))) {
            err = Error{ErrorCode::InvalidSyntax, err_off, "duplicate YAML mapping key"};
            return false;
        }
        return true;
    }

    void resolve_tok_span(const YamlScalarTok& tok, uint32_t& out_off, uint32_t& out_len, bool& out_arena) const noexcept {
        out_len = static_cast<uint32_t>(tok.sv.size());
        out_arena = tok.in_arena;
        out_off = (out_len == 0u) ? static_cast<uint32_t>(tok.src_off - bom_)
                : static_cast<uint32_t>(tok.sv.data() - (tok.in_arena ? tb_.arena().base() : src_.data()));
    }

    uint32_t emit_scalar_tok(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, const YamlScalarTok& tok) {
        if (tok.kind == NodeKind::Null)
            return emit_.emit_leaf(NodeKind::Null, parent_idx, koff, klen, karena,
                                   static_cast<uint32_t>(tok.src_off - bom_), 0u, false, false);
        uint32_t voff = 0, vlen = 0; bool varena = false;
        resolve_tok_span(tok, voff, vlen, varena);
        return emit_.emit_leaf(tok.kind, parent_idx, koff, klen, karena, voff, vlen, varena, tok.bool_val);
    }

    [[nodiscard]] bool emit_alias_clone(uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena, Error& err) {
        std::string_view aname{}; size_t aoff = 0;
        if (!parse_alias_name(aname, aoff, err)) return false;
        const auto* rec = find_anchor(aname);
        if (!rec || rec->open || rec->dom_tape_idx == 0u)
            return fail(err, ErrorCode::InvalidSyntax, aoff, "invalid or cyclic YAML alias");
        return emit_.clone_subtree(rec->dom_tape_idx, parent_idx, koff, klen, karena, budget_) ||
               fail(err, ErrorCode::InputTooLarge, aoff, "YAML expansion budget exceeded");
    }

    [[nodiscard]] bool parse_tape_key_scalar(int map_indent, bool in_flow, YamlScalarTok& ktok, Error& err) {
        if (try_lex_fast_bare_key(in_flow, ktok)) [[likely]] return true;
        if (peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!parse_alias_name(aname, aoff, err)) return false;
            const auto* rec = find_anchor(aname);
            if (!rec || rec->open || rec->dom_tape_idx == 0u)
                return fail(err, ErrorCode::InvalidSyntax, aoff, "invalid YAML alias key");
            const TapeNode& kn = emit_.tape_base[rec->dom_tape_idx];
            if (kn.is_container()) return fail(err, ErrorCode::InvalidSyntax, aoff, "YAML mapping key must be scalar");
            const uint32_t vlen = emit_.resolve_val_len(rec->dom_tape_idx);
            const bool varena = kn.has_val_in_arena();
            const std::string_view sv = (kn.kind() == NodeKind::Null) ? std::string_view{}
                : (varena ? tb_.arena().view(kn.val_or_end, vlen) : std::string_view(src_.data() + kn.val_or_end, vlen));
            ktok = {sv, kn.kind(), varena, false, false, kn.bool_val(), bom_ + aoff};
            return true;
        }
        const size_t koff = pos_;
        YamlNodeProps kprops{};
        if (!parse_properties(kprops, in_flow, err)) return false;
        if (in_flow) skip_flow_ws(); else skip_inline_ws();

        if (eof() || (!in_flow && (yaml_eol(peek()) || peek() == '#')) ||
            (in_flow && (peek() == ':' || peek() == ',' || peek() == '}'))) {
            ktok = {"", NodeKind::Null, false, true, false, false, bom_ + koff};
        } else if (peek() == '[' || peek() == '{') {
            return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML mapping key must be scalar");
        } else {
            if (!parse_quoted_or_plain(in_flow ? 0 : (map_indent + 1), in_flow, true, ktok, err)) return false;
        }
        return apply_scalar_tag(ktok, kprops.tag, koff, err);
    }

    [[nodiscard]] bool skip_flow_braces(Error& err) {
        int d = 0;
        while (!eof()) {
            const char c = peek();
            if (c == '"' || c == '\'') {
                YamlScalarTok dummy{};
                if (!parse_quoted_scalar(c, 0, true, dummy, err)) return false;
                continue;
            }
            if (c == '#') { skip_to_eol(); continue; }
            ++pos_;
            if (c == '{' || c == '[') ++d;
            else if ((c == '}' || c == ']') && --d == 0) return true;
        }
        return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed '{' in YAML merge");
    }

    [[nodiscard]] bool skip_one_flow_val(Error& err) {
        skip_flow_ws();
        if (peek() == '{' || peek() == '[') return skip_flow_braces(err);
        if (peek() == '"' || peek() == '\'') {
            YamlScalarTok dummy{};
            return parse_quoted_scalar(peek(), 0, true, dummy, err);
        }
        while (!eof() && peek() != ',' && peek() != '}' && peek() != ']') {
            if (peek() == '#' && yaml_ws(src_[pos_ - 1u])) { skip_to_eol(); continue; }
            ++pos_;
        }
        return true;
    }

    [[nodiscard]] bool collect_tape_merge_value(
        int map_indent, bool in_flow, size_t depth,
        std::array<TapeMergeItem, 16>& merges, size_t& nmerges, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML merge depth exceeded");
        if (in_flow) skip_flow_ws(); else skip_inline_ws();

        auto push_alias = [&](Error& e) -> bool {
            std::string_view aname{}; size_t aoff = 0;
            if (!parse_alias_name(aname, aoff, e)) return false;
            const auto* rec = find_anchor(aname);
            if (!rec || rec->open || rec->dom_tape_idx == 0u || emit_.tape_base[rec->dom_tape_idx].kind() != NodeKind::Object)
                return fail(e, ErrorCode::InvalidSyntax, aoff, "invalid YAML merge target");
            if (nmerges < merges.size()) merges[nmerges++] = {rec->dom_tape_idx, 0u};
            return true;
        };

        if (!in_flow && (eof() || yaml_eol(peek()) || peek() == '#')) {
            consume_line_tail();
            int col = -1;
            if (!advance_to_block_token(col, err, map_indent)) return false;
            if (col < 0) return fail(err, ErrorCode::InvalidSyntax, pos_, "empty YAML merge value");
            if (at_indicator('-')) {
                const int seq_ind = col;
                while (!eof()) {
                    int ic = -1;
                    if (!advance_to_block_token(ic, err, seq_ind - 1)) return false;
                    if (ic != seq_ind || at_doc_end_or_start() || peek() != '-') break;
                    ++pos_; skip_inline_ws();
                    if (peek() != '*' || !push_alias(err))
                        return err.code == ErrorCode::Ok ? fail(err, ErrorCode::InvalidSyntax, pos_, "expected alias in block merge") : false;
                    consume_line_tail();
                }
                return true;
            }
        }
        if (peek() == '*') return push_alias(err);
        if (peek() == '[') {
            ++pos_; skip_flow_ws();
            while (!eof() && peek() != ']') {
                if (peek() == '*') { if (!push_alias(err)) return false; }
                else if (peek() == '{') {
                    if (nmerges < merges.size()) merges[nmerges++] = {0u, pos_};
                    if (!skip_flow_braces(err)) return false;
                } else return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML merge sequence item must be mapping");
                skip_flow_ws();
                if (peek() == ',') { ++pos_; skip_flow_ws(); }
            }
            return (peek() == ']') ? (++pos_, true) : fail(err, ErrorCode::InvalidSyntax, pos_, "unclosed '[' in YAML merge");
        }
        if (peek() == '{') {
            if (nmerges < merges.size()) merges[nmerges++] = {0u, pos_};
            return skip_flow_braces(err);
        }
        return fail(err, ErrorCode::InvalidSyntax, pos_, "YAML merge target must be mapping or alias");
    }

    [[nodiscard]] bool apply_tape_merges(
        uint32_t map_idx, core::ScopeKeyGuard& guard,
        const std::array<TapeMergeItem, 16>& merges, size_t nmerges, size_t depth, Error& err) {
        for (size_t i = 0; i < nmerges; ++i) {
            if (merges[i].closed_tape_idx != 0u) {
                if (!emit_.merge_object_children(merges[i].closed_tape_idx, map_idx, guard, dedup_, dedup_init_,
                                                 src_.data(), src_.data() + src_.size(), src_.size(), budget_))
                    return fail(err, ErrorCode::InputTooLarge, pos_, "YAML merge expansion budget exceeded");
            } else {
                const size_t saved = pos_;
                pos_ = merges[i].inline_pos;
                YamlNodeProps p{};
                const bool ok = parse_properties(p, true, err) && parse_flow_mapping_entries(map_idx, guard, true, depth + 1u, p, err);
                pos_ = saved;
                if (!ok) return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool parse_flow_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t arr_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? register_anchor(props.anchor, arr_idx, true) : 0xFFFFFFFFu;
        pos_ = soff + 1u;
        skip_flow_ws();
        if (peek() != ']') {
            for (;;) {
                if (!charge(1u, soff, err)) return false;
                skip_flow_ws();
                if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '['");
                if (peek() == ':' || has_key_colon_ahead(true)) {
                    const uint32_t mp = emit_.emit_container(NodeKind::Object, arr_idx, 0u, 0u, false);
                    uint32_t mk_off = static_cast<uint32_t>(pos_);
                    uint32_t mk_len = 0;
                    bool mk_arena = false;
                    if (peek() != ':') {
                        YamlScalarTok ktok{};
                        if (!parse_tape_key_scalar(0, true, ktok, err)) return false;
                        skip_flow_ws();
                        if (peek() != ':') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':'");
                        resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    }
                    ++pos_;
                    skip_flow_ws();
                    if (peek() == ',' || peek() == ']') emit_null(mp, mk_off, mk_len, mk_arena, pos_);
                    else if (!parse_flow_node(mp, mk_off, mk_len, mk_arena, depth + 1u, false, err)) return false;
                    emit_.close_container(mp);
                } else if (!parse_flow_node(arr_idx, 0u, 0u, false, depth + 1u, false, err)) {
                    return false;
                }

                skip_flow_ws();
                if (peek() == ']') break;
                if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
                ++pos_; skip_flow_ws();
                if (peek() == ']') break;
            }
        }
        ++pos_;
        emit_.close_container(arr_idx);
        if (aid != 0xFFFFFFFFu) close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool parse_flow_mapping_entries(
        uint32_t map_idx, core::ScopeKeyGuard& guard, bool is_merge_replay,
        size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t moff = pos_;
        if (!validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        pos_ = moff + 1u;
        skip_flow_ws();
        std::array<TapeMergeItem, 16> merges;
        size_t nmerges = 0;
        if (peek() != '}') {
            for (;;) {
                if (!charge(1u, moff, err)) return false;
                skip_flow_ws();
                if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '{'");
                if (at_indicator('?')) { ++pos_; skip_flow_ws(); }
                YamlScalarTok ktok{};
                if (peek() == ':') ktok = {"", NodeKind::Null, false, true, false, false, bom_ + pos_};
                else if (!parse_tape_key_scalar(0, true, ktok, err)) return false;
                skip_flow_ws();
                const bool has_colon = (peek() == ':');
                if (has_colon) { ++pos_; skip_flow_ws(); }

                if (ktok.is_merge_key && has_colon) {
                    if (!collect_tape_merge_value(-1, true, depth + 1u, merges, nmerges, err)) return false;
                } else {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    const char* kptr = mk_arena ? (tb_.arena().base() + mk_off) : (src_.data() + mk_off);
                    const char* kend = mk_arena ? (tb_.arena().base() + tb_.arena().size()) : (src_.data() + src_.size());
                    if (is_merge_replay && guard.contains(kptr, mk_len, kend, dedup_) &&
                        (mk_len <= 8u || emit_.has_open_child_key(map_idx, std::string_view(kptr, mk_len), src_.data()))) {
                        if (has_colon && peek() != ',' && peek() != '}' && !skip_one_flow_val(err)) return false;
                    } else {
                        if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err)) return false;
                        if (!has_colon || peek() == ',' || peek() == '}')
                            emit_null(map_idx, mk_off, mk_len, mk_arena, pos_);
                        else if (!parse_flow_node(map_idx, mk_off, mk_len, mk_arena, depth + 1u, false, err)) return false;
                    }
                }
                skip_flow_ws();
                if (peek() == '}') break;
                if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or '}' in YAML flow mapping");
                ++pos_; skip_flow_ws();
                if (peek() == '}') break;
            }
        }
        ++pos_;
        return apply_tape_merges(map_idx, guard, merges, nmerges, depth, err);
    }

    [[nodiscard]] bool parse_flow_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, const YamlNodeProps& props, Error& err) {
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? register_anchor(props.anchor, map_idx, true) : 0xFFFFFFFFu;
        core::ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        const bool ok = parse_flow_mapping_entries(map_idx, guard, false, depth, props, err);
        emit_.close_container(map_idx);
        if (aid != 0xFFFFFFFFu) close_anchor(aid);
        return ok;
    }

    [[nodiscard]] bool parse_flow_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        size_t depth, bool is_key, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_flow_ws();
        if (peek() == '*') return emit_alias_clone(parent_idx, koff, klen, karena, err);
        const size_t foff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, true, err)) return false;
        skip_flow_ws();
        if (peek() == '[') return parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err);
        if (peek() == '{') return parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);

        YamlScalarTok tok{"", NodeKind::Null, false, true, false, false, bom_ + foff};
        if (!eof() && peek() != ',' && peek() != ']' && peek() != '}' && !(is_key && peek() == ':')) {
            if (!parse_quoted_or_plain(0, true, is_key, tok, err)) return false;
        }
        return emit_tagged_scalar(parent_idx, koff, klen, karena, tok, props, foff, err);
    }

    [[nodiscard]] bool parse_block_sequence(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int seq_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        const uint32_t seq_idx = emit_.emit_container(NodeKind::Array, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? register_anchor(props.anchor, seq_idx, true) : 0xFFFFFFFFu;

        while (!eof()) {
            int col = -1;
            if (!advance_to_block_token(col, err, seq_indent - 1)) return false;
            if (col < seq_indent || (col == 0 && at_doc_end_or_start())) break;
            if (col != seq_indent || !at_indicator('-')) {
                if (col > seq_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "unexpected indentation in YAML block sequence");
                break;
            }
            if (!charge(1u, pos_, err)) return false;
            const size_t doff = pos_++;
            skip_inline_ws();
            if (eof() || yaml_eol(peek()) || peek() == '#') {
                consume_line_tail();
                int cc = -1;
                if (!advance_to_block_token(cc, err, seq_indent)) return false;
                if (cc <= seq_indent || (cc == 0 && at_doc_end_or_start()))
                    emit_null(seq_idx, 0u, 0u, false, doff);
                else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) return false;
            } else if (!parse_block_node(seq_idx, 0u, 0u, false, seq_indent, false, depth + 1u, err)) return false;
        }
        emit_.close_container(seq_idx);
        if (aid != 0xFFFFFFFFu) close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool parse_block_mapping(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t moff = pos_;
        if (!validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        const uint32_t map_idx = emit_.emit_container(NodeKind::Object, parent_idx, koff, klen, karena);
        const uint32_t aid = !props.anchor.empty() ? register_anchor(props.anchor, map_idx, true) : 0xFFFFFFFFu;

        core::ScopeKeyGuard guard{};
        guard.init(++next_scope_id_);
        std::array<TapeMergeItem, 16> merges;
        size_t nmerges = 0;

        bool first = true;
        while (!eof()) {
            int col = map_indent;
            if (!first) {
                if (!advance_to_block_token(col, err, map_indent - 1)) return false;
                if (col < map_indent || (col == 0 && at_doc_end_or_start())) break;
                if (col != map_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "bad indentation in YAML block mapping");
            }
            first = false;
            if (!charge(1u, pos_, err)) return false;

            YamlScalarTok ktok{};
            if (at_indicator('?')) {
                const size_t qoff = pos_++;
                skip_inline_ws();
                if (eof() || yaml_eol(peek()) || peek() == '#') {
                    consume_line_tail();
                    int kc = -1;
                    if (!advance_to_block_token(kc, err, map_indent - 1)) return false;
                    if (kc > map_indent) {
                        if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                        consume_line_tail();
                    } else ktok = {"", NodeKind::Null, false, true, false, false, bom_ + qoff};
                } else {
                    if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                    consume_line_tail();
                }
                int vc = -1;
                if (!advance_to_block_token(vc, err, map_indent - 1)) return false;
                if (vc == map_indent && at_indicator(':')) {
                    ++pos_;
                } else {
                    uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                    resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                    if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err)) return false;
                    emit_null(map_idx, mk_off, mk_len, mk_arena, qoff);
                    continue;
                }
            } else {
                if (!parse_tape_key_scalar(map_indent, false, ktok, err)) return false;
                skip_inline_ws();
                if (!at_indicator(':')) return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':' after YAML mapping key");
                ++pos_;
            }

            if (ktok.is_merge_key) {
                if (!collect_tape_merge_value(map_indent, false, depth + 1u, merges, nmerges, err)) return false;
            } else {
                uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
                resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
                if (!check_and_insert_map_key(map_idx, guard, mk_off, mk_len, mk_arena, ktok.src_off, err) ||
                    !parse_mapping_value_after_colon(map_idx, mk_off, mk_len, mk_arena, map_indent, depth + 1u, err)) return false;
            }
        }
        if (!apply_tape_merges(map_idx, guard, merges, nmerges, depth, err)) return false;
        emit_.close_container(map_idx);
        if (aid != 0xFFFFFFFFu) close_anchor(aid);
        return true;
    }

    [[nodiscard]] bool enter_block_map_at(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, int col, size_t depth, const YamlNodeProps& props, size_t eoff, Error& err) {
        return (col > parent_indent)
            ? parse_block_mapping(parent_idx, koff, klen, karena, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block mapping");
    }

    [[nodiscard]] bool enter_block_seq_at(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, int col, size_t depth,
        const YamlNodeProps& props, size_t eoff, Error& err) {
        return (col > parent_indent || (allow_indentless_seq && col == parent_indent))
            ? parse_block_sequence(parent_idx, koff, klen, karena, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block sequence");
    }

    [[nodiscard]] bool parse_mapping_value_after_colon(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int map_indent, size_t depth, Error& err) {
        skip_inline_ws();
        const size_t val_off = pos_;
        if (eof() || yaml_eol(peek()) || peek() == '#') {
            consume_line_tail();
            int vc = -1;
            if (!advance_to_block_token(vc, err, map_indent - 1)) return false;
            if (vc < 0 || vc < map_indent || (vc == 0 && at_doc_end_or_start()) ||
                (vc == map_indent && !at_indicator('-'))) {
                emit_null(parent_idx, koff, klen, karena, val_off);
                return true;
            }
            return parse_block_node(parent_idx, koff, klen, karena, map_indent, true, depth, err);
        }
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, map_indent, depth, err);
    }

    [[nodiscard]] bool parse_after_newline_props(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        consume_line_tail();
        int nc = -1;
        if (!advance_to_block_token(nc, err, parent_indent)) return false;
        if (nc < 0 || nc <= parent_indent || (nc == 0 && at_doc_end_or_start())) {
            if (nc == parent_indent && allow_indentless_seq && at_indicator('-'))
                return parse_block_sequence(parent_idx, koff, klen, karena, nc, depth, props, err);
            YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, bom_ + poff};
            return emit_tagged_scalar(parent_idx, koff, klen, karena, ntok, props, poff, err);
        }
        return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, poff, err);
    }

    [[nodiscard]] bool parse_inline_or_nested_value(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_inline_ws();
        if (peek() == '*')
            return emit_alias_clone(parent_idx, koff, klen, karena, err) && finish_line(err, "trailing chars after YAML alias");
        const size_t poff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        skip_inline_ws();
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(parent_idx, koff, klen, karena, parent_indent, true, depth, props, poff, err);
        if (peek() == '[' || peek() == '{') {
            const bool ok = (peek() == '[')
                ? parse_flow_sequence(parent_idx, koff, klen, karena, depth, props, err)
                : parse_flow_mapping(parent_idx, koff, klen, karena, depth, props, err);
            return ok && finish_line(err, "trailing chars after YAML flow collection");
        }
        YamlScalarTok stok{};
        if (peek() == '|' || peek() == '>') {
            if (!parse_block_scalar(parent_indent, stok, err)) return false;
        } else if (!parse_quoted_or_plain(parent_indent + 1, false, false, stok, err) ||
                   !finish_line(err, "trailing token in YAML scalar")) {
            return false;
        }
        return emit_tagged_scalar(parent_idx, koff, klen, karena, stok, props, poff, err);
    }

    [[nodiscard]] bool parse_block_node_with_props(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        const int col = current_column();
        if (at_indicator('-'))
            return enter_block_seq_at(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, col, depth, props, pos_, err);
        if (has_key_colon_ahead(false))
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, props, pos_, err);
        pos_ = poff;
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    [[nodiscard]] bool parse_block_node(
        uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena,
        int parent_indent, bool allow_indentless_seq, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        int col = -1;
        if (!advance_to_block_token(col, err, parent_indent)) return false;
        if (col < 0 || at_doc_end_or_start()) {
            emit_null(parent_idx, koff, klen, karena, pos_);
            return true;
        }
        if (has_key_colon_ahead(false))
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, pos_, err);
        if (peek() == '*') {
            const size_t aoff = pos_;
            std::string_view aname{};
            size_t dummy = 0;
            if (!parse_alias_name(aname, dummy, err)) return false;
            skip_inline_ws();
            pos_ = aoff;
            if (at_indicator(':'))
                return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, aoff, err);
            if (!emit_alias_clone(parent_idx, koff, klen, karena, err)) return false;
            consume_line_tail();
            return true;
        }
        const size_t saved = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        if (props.anchor.empty() && props.tag.empty())
            return parse_block_node_with_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        skip_inline_ws();
        if (at_indicator(':') || has_key_colon_ahead(false)) {
            pos_ = saved;
            return enter_block_map_at(parent_idx, koff, klen, karena, parent_indent, col, depth, {}, saved, err);
        }
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, depth, props, saved, err);
        if (at_indicator('-'))
            return enter_block_seq_at(parent_idx, koff, klen, karena, parent_indent, allow_indentless_seq, col, depth, props, saved, err);
        pos_ = saved;
        return parse_inline_or_nested_value(parent_idx, koff, klen, karena, parent_indent, depth, err);
    }

    std::string_view raw_input_{};
    std::string_view src_{};
    size_t bom_ = 0, pos_ = 0, budget_ = 0;
    bool validate_utf8_ = true, saw_non_ascii_ = false, dedup_init_ = false;
    TapeBuilder& tb_;
    core::RawTapeEmitter emit_;
    core::FastKeyDedupTable& dedup_;
    uint32_t next_scope_id_ = 0;
    std::string scratch_str_{};
    PodBuffer<BLine> blines_{};
    std::vector<AnchorRec> anchors_{};
    stria::flat_map<std::string_view, uint32_t> anchor_map_{};
    std::array<TagHandle, 16> tag_handles_{};
    size_t num_tag_handles_ = 2u;
};

void write_yaml_dom_scalar(flexser::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) sink.put_raw("null", 4);
    else if (n.kind() == NodeKind::Bool) sink.put_bool(n.as<bool>());
    else if (n.kind() == NodeKind::String) put_yaml_scalar(sink, n.text());
    else sink.put_sv(n.text());
}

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
        for (Node c : node.all_children()) {
            sink.put_spaces(indent);
            put_yaml_scalar(sink, c.name());
            if (c.is_null()) sink.put_raw(": null\n", 7);
            else if (c.is_container()) {
                if (!c.first_child()) sink.put_raw(c.is_array() ? ": []\n" : ": {}\n", 5);
                else { sink.put_2chars(':', '\n'); write_dom_yaml(sink, c, indent + 2u); }
            } else {
                sink.put_2chars(':', ' '); write_yaml_dom_scalar(sink, c); sink.put_char('\n');
            }
        }
        return;
    }
    for (Node child : node.all_children()) {
        sink.put_spaces(indent);
        sink.put_char('-');
        if (child.is_container() && child.first_child()) { sink.put_char('\n'); write_dom_yaml(sink, child, indent + 2u); }
        else { sink.put_char(' '); write_dom_yaml(sink, child, 0u); }
    }
}

} // namespace

NodeKind classify_yaml_core_scalar(std::string_view s) noexcept {
    if (s.empty()) return NodeKind::Null;
    if (static_cast<uint8_t>(s.front() - '0') <= 9u) {
        size_t i = 1u;
        while (i < s.size() && static_cast<uint8_t>(s[i] - '0') <= 9u) ++i;
        return (i == s.size()) ? NodeKind::Int : classify_yaml_number_kind(s);
    }
    const char c0 = s.front();
    if (c0 == 'n' || c0 == 'N') return (s.size() == 4u && (s == "null" || s == "Null" || s == "NULL")) ? NodeKind::Null : NodeKind::String;
    if (c0 == 't' || c0 == 'T') return (s.size() == 4u && (s == "true" || s == "True" || s == "TRUE")) ? NodeKind::Bool : NodeKind::String;
    if (c0 == 'f' || c0 == 'F') return (s.size() == 5u && (s == "false" || s == "False" || s == "FALSE")) ? NodeKind::Bool : NodeKind::String;
    if (c0 == '~') return (s.size() == 1u) ? NodeKind::Null : NodeKind::String;
    if (c0 == '+' || c0 == '-' || c0 == '.') return classify_yaml_number_kind(s);
    return NodeKind::String;
}

Document& tls_yaml_doc() noexcept {
    thread_local Document doc;
    return doc;
}

bool check_yaml_utf8(std::string_view sv, size_t bom, Error& err) noexcept {
    size_t bad = 0;
    if (!utf8::validate(sv, &bad)) {
        err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in YAML"};
        return false;
    }
    return true;
}

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view body_sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(body_sv);
    TapeBuilder tape(doc, Format::Yaml, body_sv.data(), body_sv.size(), (body_sv.size() / 3u) + 32u);
    YamlParser parser(raw_input, body_sv, bom, validate_utf8, tape, dedup);
    auto res = parser.parse_stream();
    dedup.release_if_huge(262144u);
    return res;
}

void write_dom_yaml_doc(flexser::detail::ByteSink& sink, const Document& doc) {
    write_dom_yaml(sink, doc.root(), 0u);
}

} // namespace detail
} // namespace flexser::yaml
