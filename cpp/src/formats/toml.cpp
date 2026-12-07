// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/toml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace flexser::toml::detail {

namespace {

enum class TableState : uint8_t {
    Value = 0,
    Implicit = 1,
    Header = 2,
    Dotted = 3,
    Inline = 4,
    ArrayOfTables = 5,
};

[[nodiscard]] constexpr int parse_fixed_digits(std::string_view s) noexcept {
    int n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return -1;
        n = n * 10 + (c - '0');
    }
    return n;
}

[[nodiscard]] constexpr bool is_valid_ymd_date(std::string_view s) noexcept {
    if (s.size() < 10u || s[4] != '-' || s[7] != '-') return false;
    const int y = parse_fixed_digits(s.substr(0, 4));
    const int m = parse_fixed_digits(s.substr(5, 2));
    const int d = parse_fixed_digits(s.substr(8, 2));
    constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
    return y >= 0 && m >= 1 && m <= 12 && d >= 1 && d <= kDays[m - 1] + (m == 2 && leap);
}

[[nodiscard]] constexpr size_t match_hms_time_prefix(std::string_view s) noexcept {
    if (s.size() < 8u || s[2] != ':' || s[5] != ':') return 0u;
    const int h = parse_fixed_digits(s.substr(0, 2));
    const int m = parse_fixed_digits(s.substr(3, 2));
    const int sec = parse_fixed_digits(s.substr(6, 2));
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return 0u;
    size_t len = 8u;
    if (len < s.size() && s[len] == '.') {
        ++len;
        while (len < s.size() && s[len] >= '0' && s[len] <= '9') ++len;
        if (len == 9u) return 0u;
    }
    return len;
}

[[nodiscard]] constexpr NodeKind classify_rfc3339_temporal(std::string_view s) noexcept {
    if (!is_valid_ymd_date(s))
        return (match_hms_time_prefix(s) == s.size() && !s.empty()) ? NodeKind::Time : NodeKind::Null;
    if (s.size() == 10u) return NodeKind::Date;
    if (s[10] != ' ' && s[10] != 't' && s[10] != 'T') return NodeKind::Null;
    s.remove_prefix(11u);
    const size_t tlen = match_hms_time_prefix(s);
    if (!tlen) return NodeKind::Null;
    s.remove_prefix(tlen);
    if (s.empty()) return NodeKind::LocalDateTime;
    if (s == "Z" || s == "z") return NodeKind::OffsetDateTime;
    if (s.size() != 6u || (s[0] != '+' && s[0] != '-') || s[3] != ':') return NodeKind::Null;
    const int h = parse_fixed_digits(s.substr(1, 2));
    const int m = parse_fixed_digits(s.substr(4, 2));
    return (h >= 0 && h <= 23 && m >= 0 && m <= 59) ? NodeKind::OffsetDateTime : NodeKind::Null;
}

[[nodiscard]] inline NodeKind classify_radix_or_relaxed_number(std::string_view s) noexcept {
    auto mag = s;
    if (mag.front() == '+' || mag.front() == '-') mag.remove_prefix(1u);
    if (mag == "nan" || mag == "inf") return NodeKind::Float;
    if (mag.empty()) return NodeKind::Null;
    if (s.size() > 2u && s.front() == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
        const int base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
        bool prev_d = false;
        for (const char c : s.substr(2u)) {
            if (c == '_' && prev_d) {
                prev_d = false;
                continue;
            }
            const int d = escape::hex_nibble(c);
            if (d < 0 || d >= base) return NodeKind::Null;
            prev_d = true;
        }
        const auto u = num::parse_u64(s);
        return (prev_d && u && *u <= static_cast<uint64_t>(INT64_MAX)) ? NodeKind::Int : NodeKind::Null;
    }
    if (mag.size() > 1u && mag[0] == '0' && (mag[1] == '_' || (mag[1] >= '0' && mag[1] <= '9')))
        return NodeKind::Null;
    switch (num::classify_relaxed_number(s)) {
        case num::NumLexKind::Int:   return num::parse_i64(s) ? NodeKind::Int : NodeKind::Null;
        case num::NumLexKind::Float: return NodeKind::Float;
        default:                     return NodeKind::Null;
    }
}

[[nodiscard]] constexpr bool toml_forbidden_ctrl(char c) noexcept {
    const auto b = static_cast<unsigned char>(c);
    return (b < 0x20u && c != '\t') || b == 0x7fu;
}

[[nodiscard]] constexpr bool toml_value_delimiter(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '#' || c == ',' || c == ']' || c == '}';
}

struct TomlLexCursor {
    const char* base = nullptr;
    const char*& cur;
    const char* end = nullptr;
    StringArena& arena;
    bool& saw_non_ascii;

    [[nodiscard]] FLEXSER_AINLINE uint32_t off_of(const char* p) const noexcept {
        return static_cast<uint32_t>(p - base);
    }

    FLEXSER_AINLINE void spaces() noexcept {
        while (cur < end && (*cur == ' ' || *cur == '\t')) ++cur;
    }

    FLEXSER_AINLINE bool take(char c) noexcept {
        if (cur >= end || *cur != c) return false;
        ++cur;
        return true;
    }

    FLEXSER_AINLINE bool newline() noexcept {
        if (cur < end && *cur == '\n') {
            ++cur;
            return true;
        }
        if (cur + 1 < end && cur[0] == '\r' && cur[1] == '\n') {
            cur += 2;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool comment() noexcept {
        if (!take('#')) return true;
        constexpr uint64_t kOnes = 0x0101010101010101ULL;
        constexpr uint64_t kHi   = 0x8080808080808080ULL;
        for (; end - cur >= 8; cur += 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur);
            if ((w & kHi) != 0) saw_non_ascii = true;
            const uint64_t x7f = w ^ (kOnes * 0x7fu);
            if ((((w - kOnes * 0x20u) & ~w) | ((x7f - kOnes) & ~x7f)) & kHi) break;
        }
        for (; cur < end && *cur != '\n' && *cur != '\r'; ++cur) {
            if (static_cast<uint8_t>(*cur) >= 0x80u) saw_non_ascii = true;
            else if (toml_forbidden_ctrl(*cur)) return false;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool skip_lines() noexcept {
        while (cur < end) {
            const char c = *cur;
            if (c == ' ' || c == '\t' || c == '\n') {
                ++cur;
                continue;
            }
            if (c == '#') {
                if (!comment()) return false;
                continue;
            }
            if (c == '\r' && newline()) continue;
            break;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool end_statement() noexcept {
        if (newline()) return true;
        spaces();
        return comment() && (cur == end || newline());
    }

    [[nodiscard]] bool read_escape(std::string& out, bool multiline) {
        if (multiline && cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r')) {
            spaces();
            if (!newline()) return false;
            do { spaces(); } while (newline());
            return true;
        }
        if (cur == end) return false;
        const char c = *cur++;
        if (c == 'u' || c == 'U') {
            const size_t digits = (c == 'u') ? 4u : 8u;
            uint32_t cp = 0;
            if (static_cast<size_t>(end - cur) < digits || !escape::detail::parse_fixed_hex(cur, digits, cp))
                return false;
            char bytes[4];
            char* last = bytes;
            if (!escape::append_u32_utf8_checked(last, cp)) return false;
            cur += digits;
            out.append(bytes, static_cast<size_t>(last - bytes));
            return true;
        }
        if (c == '/') return false;
        const char simple = escape::detail::kStandardBackslashLut[static_cast<uint8_t>(c)];
        if (!simple) return false;
        out.push_back(simple);
        return true;
    }

    [[nodiscard]] bool read_string(core::StagingToken& tok, bool allow_multiline) {
        const char quote = *cur++;
        const bool multiline = allow_multiline && (end - cur >= 2) && cur[0] == quote && cur[1] == quote;
        if (multiline) {
            cur += 2;
            newline();
        }
        const char* const first = cur;
        const char* chunk = first;
        std::string decoded;
        bool changed = false;
        const bool basic = (quote == '"');
        constexpr uint64_t kOnes = 0x0101010101010101ULL;
        constexpr uint64_t kHi   = 0x8080808080808080ULL;
        const uint64_t qbytes = kOnes * static_cast<uint8_t>(quote);
        auto has_zero = [](uint64_t w) noexcept { return (w - kOnes) & ~w & kHi; };

        while (cur < end) {
            for (; end - cur >= 8; cur += 8) {
                const uint64_t w = flexser::detail::load_u64_le(cur);
                if ((w & kHi) != 0) saw_non_ascii = true;
                uint64_t ctrl = (w - kOnes * 0x20u) & ~w & kHi & ~has_zero(w ^ (kOnes * '\t'));
                if (multiline) ctrl &= ~has_zero(w ^ (kOnes * '\n'));
                uint64_t stop = ctrl | has_zero(w ^ qbytes) | has_zero(w ^ (kOnes * 0x7fu));
                if (basic) stop |= has_zero(w ^ (kOnes * '\\'));
                if (stop) {
                    cur += static_cast<size_t>(std::countr_zero(stop) >> 3);
                    break;
                }
            }
            if (cur >= end) break;
            const char c = *cur;
            if (c == quote) {
                if (!multiline || (end - cur >= 3 && cur[1] == quote && cur[2] == quote)) {
                    size_t extra = 0;
                    while (multiline && extra < 2u && static_cast<size_t>(end - cur) > 3u + extra &&
                           cur[3u + extra] == quote) ++extra;
                    const char* const content_end = cur + extra;
                    if (changed) {
                        decoded.append(chunk, static_cast<size_t>(content_end - chunk));
                        tok = core::StagingToken{arena.append(decoded), static_cast<uint32_t>(decoded.size()), true};
                    } else {
                        tok = core::StagingToken{off_of(first), static_cast<uint32_t>(content_end - first), false};
                    }
                    cur = content_end + (multiline ? 3 : 1);
                    return true;
                }
                ++cur;
                continue;
            }
            if (c == '\\' && basic) {
                decoded.append(chunk, static_cast<size_t>(cur++ - chunk));
                if (!read_escape(decoded, multiline)) return false;
                chunk = cur;
                changed = true;
                continue;
            }
            if (c == '\r' && multiline && cur + 1 < end && cur[1] == '\n') {
                decoded.append(chunk, static_cast<size_t>(cur - chunk));
                decoded.push_back('\n');
                cur += 2;
                chunk = cur;
                changed = true;
                continue;
            }
            if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii = true;
            else if (toml_forbidden_ctrl(c) && !(multiline && c == '\n')) return false;
            ++cur;
        }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_key(core::StagingToken& key) {
        if (cur == end) return false;
        if (*cur == '"' || *cur == '\'') {
            if (!read_string(key, false)) return false;
        } else {
            const char* const start = cur;
            while (cur < end && core::kIdentByteLut[static_cast<uint8_t>(*cur)]) ++cur;
            if (cur == start) return false;
            key = core::StagingToken{off_of(start), static_cast<uint32_t>(cur - start), false};
        }
        spaces();
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_unquoted_scalar(core::StagingToken& tok, NodeKind& kind) noexcept {
        const char* const start = cur;
        if (start == end) return false;
        const char* const digit = start + (*start == '+' || *start == '-');
        const char* digit_end = digit;
        while (digit_end < end && static_cast<uint8_t>(*digit_end - '0') <= 9u) ++digit_end;
        const auto digit_count = static_cast<size_t>(digit_end - digit);
        if (digit_count > 0u && digit_count <= 18u && (digit_count == 1u || *digit != '0') &&
            (digit_end == end || toml_value_delimiter(*digit_end))) [[likely]] {
            tok = core::StagingToken{off_of(start), static_cast<uint32_t>(digit_end - start), false};
            cur = digit_end;
            kind = NodeKind::Int;
            return true;
        }
        while (cur < end && !toml_value_delimiter(*cur)) ++cur;
        if (cur - start == 10 && end - cur >= 4 && cur[0] == ' ' && cur[3] == ':' &&
            is_valid_ymd_date(std::string_view(start, 10u))) {
            ++cur;
            while (cur < end && !toml_value_delimiter(*cur)) ++cur;
        }
        if (start == cur) return false;
        tok = core::StagingToken{off_of(start), static_cast<uint32_t>(cur - start), false};
        const std::string_view raw(start, static_cast<size_t>(cur - start));
        kind = (raw == "true" || raw == "false") ? NodeKind::Bool : classify_rfc3339_temporal(raw);
        if (kind == NodeKind::Null) kind = classify_radix_or_relaxed_number(raw);
        return kind != NodeKind::Null;
    }
};

template <TableState Requested>
[[nodiscard]] FLEXSER_AINLINE uint32_t open_state_table(
    core::CoreStagingTree& tree, uint32_t parent, core::StagingToken key) {
    constexpr NodeKind kind = (Requested == TableState::ArrayOfTables) ? NodeKind::Array : NodeKind::Object;
    auto probe = tree.probe_key(parent, key);
    if (!probe.child) {
        if (probe.slot == core::CoreStagingTree::kUnprobed)
            return tree.append_child(parent, key, kind, static_cast<uint8_t>(Requested));
        const uint32_t child = tree.link_raw(parent, key, kind, static_cast<uint8_t>(Requested));
        tree.register_indexed_child(parent, child, probe.slot, probe.hash);
        return child;
    }
    auto& node = tree.nodes()[probe.child];
    const auto cur_state = static_cast<TableState>(node.state);
    if constexpr (Requested == TableState::Implicit) {
        if (cur_state == TableState::ArrayOfTables) return node.last;
        return (node.kind == NodeKind::Object && cur_state != TableState::Inline) ? probe.child : 0u;
    } else if constexpr (Requested == TableState::ArrayOfTables) {
        return (cur_state == Requested) ? probe.child : 0u;
    } else if (cur_state == TableState::Implicit) {
        node.state = static_cast<uint8_t>(Requested);
        return probe.child;
    } else {
        return (Requested == TableState::Dotted && cur_state == Requested) ? probe.child : 0u;
    }
}

class TomlStagingParser {
public:
    using Token = core::StagingToken;

    TomlStagingParser(
        const char* base, const char* end, core::CoreStagingTree& tree, bool& saw_non_ascii) noexcept
        : base_(base), cur_(base), end_(end), tree_(tree), saw_non_ascii_(saw_non_ascii) {}

    [[nodiscard]] Result<void> parse(size_t bom) {
        TomlLexCursor lx{base_, cur_, end_, tree_.arena(), saw_non_ascii_};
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
        return Error{err_code_, bom + static_cast<size_t>(cur_ - base_),
                     "invalid TOML 1.0 syntax or table definition"};
    }

    [[nodiscard]] bool fail_depth() noexcept {
        err_code_ = ErrorCode::DepthLimitExceeded;
        return false;
    }

    template <TableState Intermediate>
    [[nodiscard]] bool walk_dotted(TomlLexCursor& lx, uint32_t& parent, Token& key, size_t& depth1) {
        if (depth1 > 256u) return fail_depth();
        if (!lx.read_key(key)) return false;
        while (lx.take('.')) {
            if (++depth1 > 256u) return fail_depth();
            parent = open_state_table<Intermediate>(tree_, parent, key);
            if (!parent) return false;
            lx.spaces();
            if (!lx.read_key(key)) return false;
        }
        return true;
    }

    [[nodiscard]] bool open_header(TomlLexCursor& lx, bool is_aot) {
        lx.spaces();
        Token key{};
        uint32_t parent = 0u;
        size_t depth1 = 1u;
        if (!walk_dotted<TableState::Implicit>(lx, parent, key, depth1)) return false;
        if (!lx.take(']') || (is_aot && !lx.take(']'))) return false;
        if (is_aot) {
            const uint32_t child = open_state_table<TableState::ArrayOfTables>(tree_, parent, key);
            if (!child) return false;
            current_ = tree_.append_child(child, {}, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
            return true;
        }
        current_ = open_state_table<TableState::Header>(tree_, parent, key);
        return current_ != 0u;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t attach(
        uint32_t parent, Token key, NodeKind kind, TableState st,
        size_t hint_slot, uint64_t hint_hash) {
        if (tree_.nodes()[parent].kind == NodeKind::Object && hint_slot != core::CoreStagingTree::kUnprobed) {
            const uint32_t id = tree_.link_raw(parent, key, kind, static_cast<uint8_t>(st));
            tree_.register_indexed_child(parent, id, hint_slot, hint_hash);
            return id;
        }
        return tree_.append_child(parent, key, kind, static_cast<uint8_t>(st));
    }

    [[nodiscard]] bool assignment(TomlLexCursor& lx, uint32_t parent, size_t depth) {
        Token key{};
        size_t depth1 = depth + 1u;
        if (!walk_dotted<TableState::Dotted>(lx, parent, key, depth1) || !lx.take('=')) return false;
        const auto pr = tree_.probe_key(parent, key);
        return pr.child == 0u && value(lx, parent, key, depth1, pr.slot, pr.hash);
    }

    [[nodiscard]] bool value(
        TomlLexCursor& lx, uint32_t parent, Token key, size_t depth,
        size_t hint_slot = core::CoreStagingTree::kUnprobed, uint64_t hint_hash = 0) {
        if (depth > 256u) return fail_depth();
        lx.spaces();
        if (cur_ == end_) {
            err_code_ = ErrorCode::UnexpectedEof;
            return false;
        }
        const char ch = *cur_;
        if (ch == '"' || ch == '\'') {
            Token text{};
            if (!lx.read_string(text, true)) return false;
            const uint32_t id = attach(parent, key, NodeKind::String, TableState::Value, hint_slot, hint_hash);
            auto& child = tree_.nodes()[id];
            child.value = text.offset;
            child.value_size = text.size;
            if (text.arena) child.flags |= core::StagingNode::ValueInArena;
            return true;
        }
        if (ch == '[') {
            ++cur_;
            const uint32_t arr = attach(parent, key, NodeKind::Array, TableState::Value, hint_slot, hint_hash);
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
            const uint32_t tbl = attach(parent, key, NodeKind::Object, TableState::Inline, hint_slot, hint_hash);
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
        Token text{};
        NodeKind kind = NodeKind::Null;
        if (!lx.read_unquoted_scalar(text, kind)) return false;
        const uint32_t id = attach(parent, key, kind, TableState::Value, hint_slot, hint_hash);
        auto& child = tree_.nodes()[id];
        child.value = text.offset;
        child.value_size = text.size;
        return true;
    }

    const char* const base_;
    const char* cur_;
    const char* const end_;
    core::CoreStagingTree& tree_;
    uint32_t current_ = 0u;
    ErrorCode err_code_ = ErrorCode::InvalidSyntax;
    bool& saw_non_ascii_;
};

void write_toml_dom_value(flexser::detail::ByteSink& sink, Node node) {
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
        write_toml_dom_value(sink, child);
    }
    sink.put_char(table ? '}' : ']');
}

void write_dom_toml_impl(flexser::detail::ByteSink& sink, Node obj, const flexser::detail::cfg::SectionPath& path) {
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object() || c.is_null()) continue;
        flexser::detail::cfg::put_toml_key(sink, c.name());
        sink.put_sv(" = ");
        write_toml_dom_value(sink, c);
        sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (!c.is_object()) continue;
        const auto sub = path.child(c.name());
        sub.put_header<flexser::detail::cfg::put_toml_key>(sink);
        write_dom_toml_impl(sink, c, sub);
    }
}

} // namespace

bool check_toml_utf8(std::string_view sv, size_t bom, Error& err) noexcept {
    size_t bad = 0;
    if (!utf8::validate(sv, &bad)) {
        err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
        return false;
    }
    return true;
}

Result<void> parse_toml_staging(
    std::string_view sv, size_t bom, bool validate_utf8, core::CoreStagingTree& tree) {
    bool saw_non_ascii = false;
    TomlStagingParser parser(sv.data(), sv.data() + sv.size(), tree, saw_non_ascii);
    auto res = parser.parse(bom);
    if (!res) return res;
    Error uerr{};
    if (validate_utf8 && saw_non_ascii && !check_toml_utf8(sv, bom, uerr)) return uerr;
    return {};
}

Result<void> validate_toml(std::string_view raw_input, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    StringArena arena{};
    auto& scratch = core::CoreStagingTree::tls_scratch();
    core::CoreStagingTree tree(sv, arena, scratch, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
    auto res = parse_toml_staging(sv, bom, validate_utf8, tree);
    scratch.trim_if_huge();
    return res;
}

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    TapeBuilder tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 4u) + 32u);
    core::CoreStagingTree tree(sv, tape.arena(), scratch, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
    auto res = parse_toml_staging(sv, bom, validate_utf8, tree);
    if (res) tree.emit_tape(tape, 0u);
    scratch.trim_if_huge();
    return res;
}

void write_dom_toml_doc(flexser::detail::ByteSink& sink, const Document& doc) {
    write_dom_toml_impl(sink, doc.root(), {});
}

} // namespace flexser::toml::detail
