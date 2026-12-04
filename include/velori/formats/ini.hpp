// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/ini.hpp — Highway Pre-Indexed INI Parser & Direct `ByteSink` Writer
// ============================================================================

#include "../core/document.hpp"
#include "../core/small_stack.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::ini {

namespace detail {

class SectionStack {
public:
    explicit SectionStack(uint32_t root) noexcept : root_(root) {}

    [[nodiscard]] uint32_t parent() const noexcept { return stack_.empty() ? root_ : stack_.back().node_idx; }
    void close_all(TapeBuilder& tape) noexcept { close_from(tape, 0); }

    // Reuse any open prefix of a dotted INI section name.
    [[nodiscard]] Result<uint32_t> switch_to_dotted(
        TapeBuilder& tb, const char* base, std::string_view path) {
        velori::detail::SmallStack<std::string_view, 16> segs;
        size_t pos = 0;
        while (pos < path.size()) {
            size_t dot = path.find('.', pos);
            if (dot == std::string_view::npos) dot = path.size();
            std::string_view seg = num::trim_ascii(path.substr(pos, dot - pos));
            if (seg.size() >= 2u && (seg.front() == '"' || seg.front() == '\'') && seg.back() == seg.front()) {
                seg = seg.substr(1u, seg.size() - 2u);
            }
            if (seg.empty()) {
                return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(path.data() - base), "empty section segment"};
            }
            if (!segs.push_checked(seg, 256)) {
                return Error{ErrorCode::DepthLimitExceeded, static_cast<size_t>(path.data() - base), "section depth exceeded"};
            }
            pos = dot + 1u;
        }

        const size_t n_segs = segs.size();
        size_t common = 0;
        while (common < stack_.size() && common < n_segs &&
               velori::detail::fast_eq(stack_[common].name, segs[common])) {
            ++common;
        }
        close_from(tb, common);

        uint32_t cur_parent = parent();
        for (size_t i = common; i < n_segs; ++i) {
            const std::string_view sname = segs[i];
            const auto ko = static_cast<uint32_t>(sname.data() - base);
            const auto kl = static_cast<uint32_t>(sname.size());
            cur_parent = tb.open_container(NodeKind::Object, cur_parent, ko, kl);
            stack_.push_unchecked_within_cap(Entry{sname, cur_parent});
        }
        return cur_parent;
    }

private:
    struct Entry {
        std::string_view name;
        uint32_t node_idx;
    };

    void close_from(TapeBuilder& tape, size_t depth) noexcept {
        while (stack_.size() > depth) tape.close_container(stack_.pop().node_idx);
    }

    velori::detail::SmallStack<Entry, 32> stack_;
    uint32_t root_;
};

} // namespace detail

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom_off = velori::detail::strip_utf8_bom(sv);

    const char* const base = sv.data();
    TapeBuilder tb(doc, Format::Ini, base, sv.size(), (sv.size() / 24u) + 32u);
    const uint32_t root_obj = tb.open_container(NodeKind::Object, 0u);
    detail::SectionStack sec_stack(root_obj);

    size_t bad = 0;
    if (validate_utf8 && !utf8::validate(sv, &bad))
        return Error{ErrorCode::InvalidUtf8, bom_off + bad, "invalid UTF-8 in INI"};

    size_t cursor = 0;
    while (cursor < sv.size()) {
        const size_t begin = cursor;
        const auto end = sv.find('\n', cursor);
        cursor = end == std::string_view::npos ? sv.size() : end + 1;
        auto line = num::trim_ascii(sv.substr(begin, end == std::string_view::npos ? end : end - begin));
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.find('\0') != std::string_view::npos)
            return Error{ErrorCode::InvalidSyntax, bom_off + begin, "NUL in INI"};
        char quote = 0;
        size_t sep = std::string_view::npos;
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quote) {
                if (c == '\\' && quote == '"' && i + 1 < line.size()) ++i;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == ';' && i > 0 && (line[i - 1] == ' ' || line[i - 1] == '\t')) {
                line = num::trim_ascii(line.substr(0, i));
                break;
            } else if (sep == std::string_view::npos && (c == '=' || c == ':')) {
                sep = i;
            }
        }
        if (line.front() == '[') {
            const auto bracket = line.rfind(']');
            if (bracket == std::string_view::npos || bracket == 1)
                return Error{ErrorCode::InvalidSyntax, bom_off + begin, "invalid INI section"};
            const auto path = num::trim_ascii(line.substr(1, bracket - 1));
            if (path.empty()) return Error{ErrorCode::InvalidSyntax, bom_off + begin, "empty INI section"};
            if (auto result = sec_stack.switch_to_dotted(tb, base, path); !result) return result.error();
            continue;
        }
        if (quote || sep == std::string_view::npos)
            return Error{ErrorCode::InvalidSyntax, bom_off + begin, "invalid INI assignment"};
        auto key = num::trim_ascii(line.substr(0, sep));
        if (key.empty()) return Error{ErrorCode::InvalidSyntax, bom_off + begin, "empty INI key"};
        using namespace velori::detail::cfg;
        auto token = key.size() >= 2 && (key.front() == '"' || key.front() == '\'') && key.back() == key.front()
            ? config_key(tb, base, key.substr(1, key.size() - 2), key.front())
            : config_key(tb, base, key, '\0');
        if (!token) return token.error();
        auto r = emit_config_scalar(tb, base, sec_stack.parent(), *token, line.substr(sep + 1));
        if (!r) return r;
    }

    sec_stack.close_all(tb);
    tb.close_container(root_obj);
    tb.finish();
    return Result<void>{};
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return ini::parse_into(doc, input, validate_utf8);
    }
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

[[nodiscard]] inline std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    velori::detail::cfg::write_dom_ini(sink, doc.root(), "");
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_ini_obj(sink, val, "");
    return sink.to_string();
}

} // namespace velori::ini
