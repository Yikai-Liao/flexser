// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/cfg_writers.hpp>
#include <flexser/formats/env.hpp>
#include <flexser/formats/ini.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/utf8_dfa.hpp>

namespace flexser::ini {
namespace detail {

namespace {
[[nodiscard]] Result<core::StagingToken> resolve_ini_key(
    core::CoreStagingTree& tree, const char* base, std::string_view key, char quote) {
    if (quote == '"' && key.find('\\') != std::string_view::npos) {
        uint32_t offset = 0;
        char* dst = tree.arena().alloc_raw(key.size(), offset);
        size_t len = 0;
        if (!escape::unescape_backslash_into(key.data(), key.size(), dst, len, true))
            return Error{ErrorCode::InvalidEscape, static_cast<size_t>(key.data() - base), "invalid quoted INI key escape"};
        tree.arena().commit_used(offset, len);
        return core::StagingToken{offset, static_cast<uint32_t>(len), true};
    }
    return core::StagingToken{static_cast<uint32_t>(key.data() - base), static_cast<uint32_t>(key.size()), false};
}
} // namespace

Result<void> build_ini_tree(
    std::string_view sv, size_t bom_off, core::CoreStagingTree& tree, bool validate_utf8) {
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
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if ((c == ';' || c == '#') && i > 0u && (line[i - 1u] == ' ' || line[i - 1u] == '\t')) {
                line = num::trim_ascii(line.substr(0, i));
                break;
            } else if (sep == std::string_view::npos && (c == '=' || c == ':')) {
                sep = i;
            }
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
                    sq = seg.front();
                    seg = seg.substr(1u, seg.size() - 2u);
                }
                if (seg.empty()) return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(path.data() - base), "empty INI section segment"};
                if (++depth > 256u) return Error{ErrorCode::DepthLimitExceeded, static_cast<size_t>(path.data() - base), "INI section depth exceeded"};
                auto tok = resolve_ini_key(tree, base, seg, sq);
                if (!tok) return tok.error();
                auto probe = tree.probe_key(parent, *tok);
                if (probe.child != 0u) {
                    if (tree.nodes()[probe.child].kind != NodeKind::Object)
                        return Error{ErrorCode::InvalidSyntax, bom_off + begin, "INI section collides with scalar key"};
                    parent = probe.child;
                } else {
                    parent = tree.append_child(parent, *tok, NodeKind::Object);
                }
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
        auto tok = qk ? resolve_ini_key(tree, base, key.substr(1u, key.size() - 2u), key.front())
                      : resolve_ini_key(tree, base, key, '\0');
        if (!tok) return tok.error();

        auto value = num::trim_ascii(line.substr(sep + 1u));
        NodeKind kind = NodeKind::String;
        bool in_arena = false;
        uint32_t voff = value.empty() ? 0u : static_cast<uint32_t>(value.data() - base);
        if (value.size() >= 2u && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
            const char vq = value.front();
            value = value.substr(1u, value.size() - 2u);
            ++voff;
            if (vq == '"' && value.find('\\') != std::string_view::npos) {
                char* dst = tree.arena().alloc_raw(value.size() + 4u, voff);
                size_t decoded = 0;
                if (!escape::unescape_backslash_into(value.data(), value.size(), dst, decoded, false))
                    return Error{ErrorCode::InvalidEscape, static_cast<size_t>(value.data() - base) - 1u, "invalid INI escape"};
                tree.arena().commit_used(voff, decoded);
                value = tree.arena().view(voff, static_cast<uint32_t>(decoded));
                in_arena = true;
            }
        } else if (!value.empty()) {
            kind = flexser::detail::cfg::bare_config_kind(value);
        }
        auto probe = tree.probe_key(cur_sec, *tok);
        const uint32_t id = probe.child ? probe.child : tree.append_child(cur_sec, *tok, kind);
        auto& n = tree.nodes()[id];
        n.kind = kind;
        n.value = voff;
        n.value_size = static_cast<uint32_t>(value.size());
        if (in_arena) n.flags |= core::StagingNode::ValueInArena;
        else n.flags &= static_cast<uint8_t>(~core::StagingNode::ValueInArena);
    }
    return {};
}

} // namespace detail

Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    TapeBuilder tb(doc, Format::Ini, sv.data(), sv.size(), (sv.size() / 24u) + 32u);
    auto& scratch = core::CoreStagingTree::tls_scratch();
    core::CoreStagingTree tree(sv, tb.arena(), scratch, NodeKind::Object);
    auto r = detail::build_ini_tree(sv, bom, tree, validate_utf8);
    if (r) tree.emit_tape(tb, 0u);
    scratch.trim_if_huge();
    return r;
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_ini(sink, doc.root(), "");
    return sink.to_string();
}

} // namespace flexser::ini
