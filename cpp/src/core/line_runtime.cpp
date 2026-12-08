// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/section_engine.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace flexser::core::section {

HWY_BEFORE_NAMESPACE();

HWY_ATTR bool skip_toml_comment_simd(const char*& cur, const char* end, bool& saw_non_ascii) noexcept {
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_09 = hn::Set(d, uint8_t('\t'));
    const auto v_0a = hn::Set(d, uint8_t('\n'));
    const auto v_0d = hn::Set(d, uint8_t('\r'));
    const auto v_20 = hn::Set(d, 0x20u);
    const auto v_7f = hn::Set(d, 0x7Fu);
    const auto v_80 = hn::Set(d, 0x80u);
    while (static_cast<size_t>(end - cur) >= N) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(cur));
        if (!hn::AllFalse(d, hn::Ge(v, v_80))) saw_non_ascii = true;
        const auto eol = hn::Or(hn::Eq(v, v_0a), hn::Eq(v, v_0d));
        const auto bad = hn::Or(hn::Eq(v, v_7f), hn::AndNot(hn::Or(eol, hn::Eq(v, v_09)), hn::Lt(v, v_20)));
        const auto stop = hn::Or(eol, bad);
        if (!hn::AllFalse(d, stop)) {
            const size_t idx = hn::FindKnownFirstTrue(d, stop);
            cur += idx;
            return *cur == '\n' || *cur == '\r';
        }
        cur += N;
    }
#endif
    for (; cur < end && *cur != '\n' && *cur != '\r'; ++cur) {
        if (static_cast<uint8_t>(*cur) >= 0x80u) saw_non_ascii = true;
        else if (toml_forbidden_ctrl(*cur)) return false;
    }
    return true;
}

HWY_AFTER_NAMESPACE();

namespace {

class TomlDomStagingParser {
public:
    TomlDomStagingParser(const char* base, const char* end, CoreStagingTree& tree, bool& saw_non_ascii) noexcept
        : base_(base), cur_(base), end_(end), tree_(tree), saw_non_ascii_(saw_non_ascii) {}

    [[nodiscard]] Result<void> parse(size_t bom) {
        TomlLexer lx{base_, cur_, end_, tree_.arena(), saw_non_ascii_};
        for (;;) {
            if (!lx.skip_lines()) return err_at(bom);
            if (cur_ == end_) break;
            if (*cur_ == '[') {
                ++cur_;
                const bool is_aot = (cur_ < end_ && *cur_ == '[') && (++cur_, true);
                if (!open_header(lx, is_aot)) return err_at(bom);
            } else if (!assignment(lx, current_, 0u)) {
                return err_at(bom);
            }
            if (!lx.end_statement()) return err_at(bom);
        }
        return {};
    }

private:
    [[nodiscard]] Error err_at(size_t bom) const noexcept {
        return Error{err_code_, bom + static_cast<size_t>(cur_ - base_), "invalid TOML 1.0 syntax or table definition"};
    }
    [[nodiscard]] bool fail_depth() noexcept { err_code_ = ErrorCode::DepthLimitExceeded; return false; }

    template <TomlTableState Intermediate>
    [[nodiscard]] bool walk_dotted(TomlLexer& lx, uint32_t& parent, StagingToken& key, size_t& depth1) {
        if (depth1 > 256u) return fail_depth();
        if (!lx.read_key(key)) return false;
        while (lx.take('.')) {
            if (++depth1 > 256u) return fail_depth();
            parent = open_toml_state_table<Intermediate>(tree_, parent, key);
            if (!parent) return false;
            lx.spaces();
            if (!lx.read_key(key)) return false;
        }
        return true;
    }

    [[nodiscard]] bool open_header(TomlLexer& lx, bool is_aot) {
        lx.spaces();
        StagingToken key{};
        uint32_t parent = 0u;
        size_t depth1 = 1u;
        if (!walk_dotted<TomlTableState::Implicit>(lx, parent, key, depth1)) return false;
        if (!lx.take(']') || (is_aot && !lx.take(']'))) return false;
        if (is_aot) {
            const uint32_t child = open_toml_state_table<TomlTableState::ArrayOfTables>(tree_, parent, key);
            if (!child) return false;
            current_ = tree_.append_child(child, {}, NodeKind::Object, static_cast<uint8_t>(TomlTableState::Header));
            return true;
        }
        current_ = open_toml_state_table<TomlTableState::Header>(tree_, parent, key);
        return current_ != 0u;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t attach(
        uint32_t parent, StagingToken key, NodeKind kind, TomlTableState st, size_t hint_slot, uint64_t hint_hash) {
        if (tree_.nodes()[parent].kind == NodeKind::Object && hint_slot != CoreStagingTree::kUnprobed) {
            const uint32_t id = tree_.link_raw(parent, key, kind, static_cast<uint8_t>(st));
            tree_.register_indexed_child(parent, id, hint_slot, hint_hash);
            return id;
        }
        return tree_.append_child(parent, key, kind, static_cast<uint8_t>(st));
    }

    [[nodiscard]] bool assignment(TomlLexer& lx, uint32_t parent, size_t depth) {
        StagingToken key{};
        size_t depth1 = depth + 1u;
        if (!walk_dotted<TomlTableState::Dotted>(lx, parent, key, depth1) || !lx.take('=')) return false;
        const auto pr = tree_.probe_key(parent, key);
        return pr.child == 0u && value(lx, parent, key, depth1, pr.slot, pr.hash);
    }

    [[nodiscard]] bool value(
        TomlLexer& lx, uint32_t parent, StagingToken key, size_t depth,
        size_t hint_slot = CoreStagingTree::kUnprobed, uint64_t hint_hash = 0) {
        if (depth > 256u) return fail_depth();
        lx.spaces();
        if (cur_ == end_) { err_code_ = ErrorCode::UnexpectedEof; return false; }
        const char ch = *cur_;
        if (ch == '"' || ch == '\'') {
            StagingToken text{};
            if (!lx.read_string(text, true)) return false;
            const uint32_t id = attach(parent, key, NodeKind::String, TomlTableState::Value, hint_slot, hint_hash);
            auto& child = tree_.nodes()[id];
            child.value = text.offset; child.value_size = text.size;
            if (text.arena) child.flags |= StagingNode::ValueInArena;
            return true;
        }
        if (ch == '[') {
            ++cur_;
            const uint32_t arr = attach(parent, key, NodeKind::Array, TomlTableState::Value, hint_slot, hint_hash);
            if (!lx.skip_lines()) return false;
            while (!lx.take(']')) {
                if (!value(lx, arr, {}, depth + 1u) || !lx.skip_lines()) return false;
                if (lx.take(']')) return true;
                if (!lx.take(',') || !lx.skip_lines()) return false;
            }
            return true;
        }
        if (ch == '{') {
            ++cur_;
            const uint32_t tbl = attach(parent, key, NodeKind::Object, TomlTableState::Inline, hint_slot, hint_hash);
            lx.spaces();
            if (lx.take('}')) return true;
            for (;;) {
                if (!assignment(lx, tbl, depth)) return false;
                lx.spaces();
                if (lx.take('}')) return true;
                if (!lx.take(',')) return false;
                lx.spaces();
            }
        }
        StagingToken text{};
        NodeKind kind = NodeKind::Null;
        if (!lx.read_unquoted_scalar(text, kind)) return false;
        const uint32_t id = attach(parent, key, kind, TomlTableState::Value, hint_slot, hint_hash);
        auto& child = tree_.nodes()[id];
        child.value = text.offset; child.value_size = text.size;
        return true;
    }

    const char* const base_;
    const char* cur_;
    const char* const end_;
    CoreStagingTree& tree_;
    uint32_t current_ = 0u;
    ErrorCode err_code_ = ErrorCode::InvalidSyntax;
    bool& saw_non_ascii_;
};

void write_toml_dom_val(flexser::detail::ByteSink& sink, Node node) {
    if (!node.is_container()) {
        if (!node || node.is_null()) return;
        if (node.kind() == NodeKind::Bool) sink.put_bool(node.as<bool>());
        else if (node.kind() == NodeKind::String) flexser::detail::cfg::put_toml_quoted(sink, node.text());
        else sink.put_sv(node.text());
        return;
    }
    const bool table = node.is_object() || node.is_element();
    sink.put_char(table ? '{' : '[');
    bool first = true;
    for (Node child : node.all_children()) {
        if (child.is_null()) continue;
        if (!first) sink.put_2chars(',', ' ');
        first = false;
        if (table) {
            flexser::detail::cfg::put_toml_key(sink, child.name());
            sink.put_sv(" = ");
        }
        write_toml_dom_val(sink, child);
    }
    sink.put_char(table ? '}' : ']');
}

void write_toml_dom_obj(flexser::detail::ByteSink& sink, Node obj, const flexser::detail::cfg::SectionPath& path) {
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object() || c.is_null()) continue;
        flexser::detail::cfg::put_toml_key(sink, c.name());
        sink.put_sv(" = ");
        write_toml_dom_val(sink, c);
        sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (!c.is_object()) continue;
        const auto sub = path.child(c.name());
        sub.put_header<flexser::detail::cfg::put_toml_key>(sink);
        write_toml_dom_obj(sink, c, sub);
    }
}

} // namespace

Result<void> validate_toml_core(std::string_view raw_input, bool validate_utf8) {
    SkipSectionTarget skip{};
    return read_toml_direct(raw_input, skip, false, validate_utf8);
}

Result<void> parse_toml_dom_core(Document& doc, std::string_view raw_input, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    TapeBuilder tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 16u) + 32u);
    auto& scratch = CoreStagingTree::tls_scratch();
    CoreStagingTree tree(sv, tape.arena(), scratch, NodeKind::Object, static_cast<uint8_t>(TomlTableState::Header));
    bool saw_non_ascii = false;
    TomlDomStagingParser parser(sv.data(), sv.data() + sv.size(), tree, saw_non_ascii);
    auto res = parser.parse(bom);
    if (res && validate_utf8 && saw_non_ascii) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) res = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
    }
    if (res) tree.emit_tape(tape, 0u);
    scratch.trim_if_huge();
    return res;
}

void write_toml_dom_core(flexser::detail::ByteSink& sink, const Document& doc) {
    write_toml_dom_obj(sink, doc.root(), flexser::detail::cfg::SectionPath{});
}

Result<void> validate_ini_core(std::string_view raw_input, bool validate_utf8) {
    SkipSectionTarget skip{};
    return read_ini_direct(raw_input, skip, false, validate_utf8);
}

} // namespace flexser::core::section

namespace flexser::core::line_detail {

namespace {
[[nodiscard]] Result<StagingToken> resolve_ini_key_dom(
    CoreStagingTree& tree, const char* base, std::string_view key, char quote) {
    if (quote == '"' && key.find('\\') != std::string_view::npos) {
        uint32_t offset = 0;
        char* dst = tree.arena().alloc_raw(key.size(), offset);
        size_t len = 0;
        if (!escape::unescape_backslash_into(key.data(), key.size(), dst, len, true))
            return Error{ErrorCode::InvalidEscape, static_cast<size_t>(key.data() - base), "invalid quoted INI key escape"};
        tree.arena().commit_used(offset, len);
        return StagingToken{offset, static_cast<uint32_t>(len), true};
    }
    return StagingToken{static_cast<uint32_t>(key.data() - base), static_cast<uint32_t>(key.size()), false};
}
} // namespace

Result<void> build_ini_staging_tree(
    std::string_view sv, size_t bom_off, CoreStagingTree& tree, bool validate_utf8) {
    const char* const base = sv.data();
    uint32_t cur_sec = 0u;
    if (validate_utf8) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) return Error{ErrorCode::InvalidUtf8, bom_off + bad, "invalid UTF-8 in INI"};
    }
    size_t pos = 0;
    while (pos < sv.size()) {
        const size_t rel = simd::find_byte(base + pos, sv.size() - pos, '\n');
        const size_t line_end = pos + rel;
        auto line = num::trim_ascii(sv.substr(pos, rel));
        const size_t begin = pos;
        pos = (line_end < sv.size()) ? (line_end + 1u) : sv.size();
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.find('\0') != std::string_view::npos)
            return Error{ErrorCode::InvalidSyntax, bom_off + begin, "NUL in INI"};
        char quote = 0;
        size_t sep = std::string_view::npos;
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quote) {
                if (c == '\\' && quote == '"' && i + 1u < line.size()) ++i;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') quote = c;
            else if ((c == ';' || c == '#') && i > 0u && (line[i - 1u] == ' ' || line[i - 1u] == '\t')) {
                line = num::trim_ascii(line.substr(0, i)); break;
            } else if (sep == std::string_view::npos && (c == '=' || c == ':')) sep = i;
        }
        if (line.front() == '[') {
            const auto bracket = line.rfind(']');
            if (bracket == std::string_view::npos || bracket == 1u)
                return Error{ErrorCode::InvalidSyntax, bom_off + begin, "invalid INI section"};
            const auto path = num::trim_ascii(line.substr(1u, bracket - 1u));
            if (path.empty()) return Error{ErrorCode::InvalidSyntax, bom_off + begin, "empty INI section"};
            uint32_t parent = 0u;
            size_t p = 0, depth = 0;
            while (p < path.size()) {
                size_t dot = path.find('.', p);
                if (dot == std::string_view::npos) dot = path.size();
                std::string_view seg = num::trim_ascii(path.substr(p, dot - p));
                char sq = '\0';
                if (seg.size() >= 2u && (seg.front() == '"' || seg.front() == '\'') && seg.back() == seg.front()) {
                    sq = seg.front(); seg = seg.substr(1u, seg.size() - 2u);
                }
                if (seg.empty()) return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(path.data() - base), "empty INI section segment"};
                if (++depth > 256u) return Error{ErrorCode::DepthLimitExceeded, static_cast<size_t>(path.data() - base), "INI section depth exceeded"};
                auto tok = resolve_ini_key_dom(tree, base, seg, sq);
                if (!tok) return tok.error();
                auto probe = tree.probe_key(parent, *tok);
                if (probe.child != 0u) {
                    if (tree.nodes()[probe.child].kind != NodeKind::Object)
                        return Error{ErrorCode::InvalidSyntax, bom_off + begin, "INI section collides with scalar key"};
                    parent = probe.child;
                } else parent = tree.append_child(parent, *tok, NodeKind::Object);
                p = dot + 1u;
            }
            cur_sec = parent;
            continue;
        }
        if (quote || sep == std::string_view::npos)
            return Error{ErrorCode::InvalidSyntax, bom_off + begin, "invalid INI assignment"};
        auto key = num::trim_ascii(line.substr(0, sep));
        if (key.empty()) return Error{ErrorCode::InvalidSyntax, bom_off + begin, "empty INI key"};
        const bool qk = key.size() >= 2u && (key.front() == '"' || key.front() == '\'') && key.back() == key.front();
        auto tok = qk ? resolve_ini_key_dom(tree, base, key.substr(1u, key.size() - 2u), key.front())
                      : resolve_ini_key_dom(tree, base, key, '\0');
        if (!tok) return tok.error();
        auto value = num::trim_ascii(line.substr(sep + 1u));
        NodeKind kind = NodeKind::String;
        bool in_arena = false;
        uint32_t voff = value.empty() ? 0u : static_cast<uint32_t>(value.data() - base);
        if (value.size() >= 2u && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
            const char vq = value.front();
            value = value.substr(1u, value.size() - 2u); ++voff;
            if (vq == '"' && value.find('\\') != std::string_view::npos) {
                char* dst = tree.arena().alloc_raw(value.size() + 4u, voff);
                size_t decoded = 0;
                if (!escape::unescape_backslash_into(value.data(), value.size(), dst, decoded, false))
                    return Error{ErrorCode::InvalidEscape, static_cast<size_t>(value.data() - base) - 1u, "invalid INI escape"};
                tree.arena().commit_used(voff, decoded);
                value = tree.arena().view(voff, static_cast<uint32_t>(decoded));
                in_arena = true;
            }
        } else if (!value.empty()) kind = flexser::detail::cfg::bare_config_kind(value);
        auto probe = tree.probe_key(cur_sec, *tok);
        const uint32_t id = probe.child ? probe.child : tree.append_child(cur_sec, *tok, kind);
        auto& n = tree.nodes()[id];
        n.kind = kind; n.value = voff; n.value_size = static_cast<uint32_t>(value.size());
        if (in_arena) n.flags |= StagingNode::ValueInArena;
        else n.flags &= static_cast<uint8_t>(~StagingNode::ValueInArena);
    }
    return {};
}

Result<void> parse_ini_dom_compiled(Document& doc, std::string_view raw_input, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    TapeBuilder tb(doc, Format::Ini, sv.data(), sv.size(), (sv.size() / 24u) + 32u);
    auto& scratch = CoreStagingTree::tls_scratch();
    CoreStagingTree tree(sv, tb.arena(), scratch, NodeKind::Object);
    auto r = build_ini_staging_tree(sv, bom, tree, validate_utf8);
    if (r) tree.emit_tape(tb, 0u);
    scratch.trim_if_huge();
    return r;
}

} // namespace flexser::core::line_detail
