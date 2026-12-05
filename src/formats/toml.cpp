// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/toml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/small_stack.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace flexser::toml {
namespace detail {

namespace {

enum class TableState : uint8_t {
    Value = 0,
    Implicit = 1,
    Header = 2,
    Dotted = 3,
    Inline = 4,
    ArrayOfTables = 5,
};

constexpr auto kBareKeyChars = []() consteval {
    std::array<bool, 256> chars{};
    for (size_t c = 0; c < 128; ++c) chars[c] = simd::is_ident_char(static_cast<char>(c));
    return chars;
}();

// Full TOML 1.0 Staging Engine for reopened tables, `[[aot]]`, inline `{...}`, and multiline strings.
class TomlStagingEngine {
public:
    using Token = core::StagingToken;

    TomlStagingEngine(std::string_view source, core::CoreStagingTree& tree)
        : base_(source.data()), cur_(source.data()), end_(source.data() + source.size()),
          tree_(tree) {}

    [[nodiscard]] bool saw_non_ascii() const noexcept { return saw_non_ascii_; }

    [[nodiscard]] Result<void> parse_into_tree(size_t bom) {
        uint32_t current = 0;
        for (;;) {
            if (!skip_lines()) return error(bom);
            if (cur_ == end_) break;
            if (*cur_ == '[') {
                ++cur_;
                const bool array = (cur_ < end_ && *cur_ == '[') ? (++cur_, true) : false;
                if (!open_table(array, current)) return error(bom);
            } else if (!assignment(current, 0)) {
                return error(bom);
            }
            if (!end_statement()) return error(bom);
        }
        return {};
    }

private:
    [[nodiscard]] Error error(size_t bom) const noexcept {
        return Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(cur_ - base_),
                     "invalid TOML 1.0 syntax or table definition"};
    }
    [[nodiscard]] FLEXSER_AINLINE size_t off_of(const char* p) const noexcept {
        return static_cast<size_t>(p - base_);
    }
    FLEXSER_AINLINE bool take(char c) noexcept {
        if (cur_ >= end_ || *cur_ != c) return false;
        ++cur_;
        return true;
    }
    FLEXSER_AINLINE void spaces() noexcept {
        while (cur_ < end_ && (*cur_ == ' ' || *cur_ == '\t')) ++cur_;
    }
    FLEXSER_AINLINE bool newline() noexcept {
        if (cur_ < end_) {
            if (*cur_ == '\n') { ++cur_; return true; }
            if (*cur_ == '\r' && cur_ + 1 < end_ && cur_[1] == '\n') { cur_ += 2; return true; }
        }
        return false;
    }
    static constexpr bool forbidden(char c) noexcept {
        const auto b = static_cast<unsigned char>(c);
        return (b < 0x20u && c != '\t') || b == 0x7fu;
    }

    bool comment() noexcept {
        if (!take('#')) return true;
        while (end_ - cur_ >= 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur_);
            constexpr uint64_t kOnes = 0x0101010101010101ULL;
            constexpr uint64_t kHi   = 0x8080808080808080ULL;
            if ((w & kHi) != 0) saw_non_ascii_ = true;
            const uint64_t lt20 = (w - kOnes * 0x20u) & ~w & kHi;
            const uint64_t eq7f = ((w ^ (kOnes * 0x7fu)) - kOnes) & ~(w ^ (kOnes * 0x7fu)) & kHi;
            if ((lt20 | eq7f) != 0) break;
            cur_ += 8;
        }
        while (cur_ < end_ && *cur_ != '\n' && *cur_ != '\r') {
            const auto b = static_cast<uint8_t>(*cur_);
            if (b >= 0x80u) saw_non_ascii_ = true;
            else if ((b < 0x20u && b != '\t') || b == 0x7fu) return false;
            ++cur_;
        }
        return true;
    }

    FLEXSER_AINLINE bool end_statement() noexcept {
        if (cur_ < end_ && *cur_ == '\n') { ++cur_; return true; }
        if (newline()) return true;
        spaces();
        return comment() && (cur_ == end_ || newline());
    }

    FLEXSER_AINLINE bool skip_lines() noexcept {
        while (cur_ < end_) {
            const char c = *cur_;
            if (c == ' ' || c == '\t' || c == '\n') { ++cur_; continue; }
            if (c == '#') { if (!comment()) return false; continue; }
            if (c == '\r') { if (!newline()) return true; continue; }
            return true;
        }
        return true;
    }

    bool read_escape(std::string& out, bool multiline) {
        if (multiline && cur_ < end_ && (*cur_ == ' ' || *cur_ == '\t' || *cur_ == '\n' || *cur_ == '\r')) {
            spaces();
            if (!newline()) return false;
            do { spaces(); } while (newline());
            return true;
        }
        if (cur_ == end_) return false;
        const char c = *cur_++;
        if (c == 'u' || c == 'U') {
            const size_t digits = c == 'u' ? 4u : 8u;
            uint32_t cp = 0;
            if (static_cast<size_t>(end_ - cur_) < digits ||
                !escape::detail::parse_fixed_hex(cur_, digits, cp)) return false;
            char bytes[4];
            char* last = bytes;
            if (!escape::append_u32_utf8_checked(last, cp)) return false;
            cur_ += digits;
            out.append(bytes, static_cast<size_t>(last - bytes));
            return true;
        }
        if (c == '/') return false;
        const char simple = escape::detail::kStandardBackslashLut[static_cast<uint8_t>(c)];
        if (!simple) return false;
        out.push_back(simple);
        return true;
    }

    FLEXSER_AINLINE bool string(Token& token, bool allow_multiline) {
        const char quote = *cur_++;
        const bool multiline = allow_multiline && (end_ - cur_ >= 2) && cur_[0] == quote && cur_[1] == quote;
        if (multiline) [[unlikely]] {
            cur_ += 2;
            newline();
        }
        const char* const first = cur_;
        if (!multiline) [[likely]] {
            const bool basic = (quote == '"');
            constexpr uint64_t ones = 0x0101010101010101ULL;
            constexpr uint64_t high = 0x8080808080808080ULL;
            const uint64_t quote_bytes = ones * static_cast<uint8_t>(quote);
            auto has_zero = [](uint64_t word) noexcept { return (word - ones) & ~word & high; };
            for (; end_ - cur_ >= 8; cur_ += 8) {
                const uint64_t word = flexser::detail::load_u64_le(cur_);
                if ((word & high) != 0) saw_non_ascii_ = true;
                const uint64_t control = (word - ones * 0x20u) & ~word & high;
                uint64_t stop = control | has_zero(word ^ quote_bytes) | has_zero(word ^ (ones * 0x7fu));
                if (basic) stop |= has_zero(word ^ (ones * '\\'));
                if (stop) {
                    cur_ += static_cast<size_t>(std::countr_zero(stop) >> 3);
                    break;
                }
            }
            for (; cur_ < end_; ++cur_) {
                const char c = *cur_;
                if (c == quote) {
                    token = tree_.source_token(off_of(first), static_cast<size_t>(cur_ - first));
                    ++cur_;
                    return true;
                }
                if (c == '\\' && basic) break;
                if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
                else if (forbidden(c)) return false;
            }
            if (cur_ == end_) return false;
        }
        return string_slow(token, first, quote, multiline);
    }

    bool string_slow(Token& token, const char* first, char quote, bool multiline) {
        const char* chunk = first;
        std::string decoded;
        bool changed = false;
        while (cur_ < end_) {
            const char c = *cur_;
            if (c == quote) {
                if (!multiline || (end_ - cur_ >= 3 && cur_[1] == quote && cur_[2] == quote)) {
                    size_t extra = 0;
                    if (multiline) {
                        while (extra < 2u && static_cast<size_t>(end_ - cur_) > 3u + extra && cur_[3u + extra] == quote) ++extra;
                    }
                    const char* const content_end = cur_ + extra;
                    if (changed) {
                        decoded.append(chunk, static_cast<size_t>(content_end - chunk));
                        token = tree_.stored_token(decoded);
                    } else {
                        token = tree_.source_token(off_of(first), static_cast<size_t>(content_end - first));
                    }
                    cur_ = content_end + (multiline ? 3 : 1);
                    return true;
                }
                ++cur_;
                continue;
            }
            if (c == '\\' && quote == '"') {
                decoded.append(chunk, static_cast<size_t>(cur_ - chunk));
                ++cur_;
                if (!read_escape(decoded, multiline)) return false;
                chunk = cur_;
                changed = true;
                continue;
            }
            if (c == '\r' && multiline && cur_ + 1 < end_ && cur_[1] == '\n') {
                decoded.append(chunk, static_cast<size_t>(cur_ - chunk));
                decoded.push_back('\n');
                cur_ += 2;
                chunk = cur_;
                changed = true;
                continue;
            }
            if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii_ = true;
            else if (forbidden(c) && !(multiline && c == '\n')) return false;
            ++cur_;
        }
        return false;
    }

    FLEXSER_AINLINE bool read_key(Token& key) {
        if (cur_ == end_) return false;
        if (*cur_ == '"' || *cur_ == '\'') [[unlikely]] {
            if (!string(key, false)) return false;
        } else {
            const char* const start = cur_;
            while (cur_ < end_ && kBareKeyChars[static_cast<uint8_t>(*cur_)]) ++cur_;
            if (cur_ == start) return false;
            key = tree_.source_token(off_of(start), static_cast<size_t>(cur_ - start));
        }
        spaces();
        return true;
    }

    template <TableState Requested>
    [[nodiscard]] FLEXSER_AINLINE uint32_t open_named_table(uint32_t parent, Token key) {
        constexpr NodeKind kind = (Requested == TableState::ArrayOfTables) ? NodeKind::Array : NodeKind::Object;
        auto probe = tree_.probe_key(parent, key);
        if (!probe.child) {
            if (probe.slot == core::CoreStagingTree::kUnprobed) {
                return tree_.append_child(parent, key, kind, static_cast<uint8_t>(Requested));
            }
            const uint32_t child = tree_.link_raw(parent, key, kind, static_cast<uint8_t>(Requested));
            tree_.register_indexed_child(parent, child, probe.slot, probe.hash);
            return child;
        }
        auto& node = tree_.nodes()[probe.child];
        const auto cur_state = static_cast<TableState>(node.state);
        if constexpr (Requested == TableState::Implicit) {
            if (cur_state == TableState::ArrayOfTables) return node.last;
            return (node.kind == NodeKind::Object && cur_state != TableState::Inline) ? probe.child : 0u;
        } else if constexpr (Requested == TableState::ArrayOfTables) {
            return cur_state == Requested ? probe.child : 0u;
        } else {
            if (cur_state == TableState::Implicit) {
                node.state = static_cast<uint8_t>(Requested);
                return probe.child;
            }
            return (Requested == TableState::Dotted && cur_state == Requested) ? probe.child : 0u;
        }
    }

    struct HeaderPrefix {
        uint64_t word = 0;
        uint64_t mask = 0;
        uint32_t parent = 0;
        uint8_t length = 0;
    };

    FLEXSER_AINLINE uint32_t consume_header_prefix() noexcept {
        const uint32_t parent = prefix_.parent;
        if (!parent) return 0u;
        if (end_ - cur_ < 8 || (flexser::detail::load_u64_le(cur_) & prefix_.mask) != prefix_.word) {
            prefix_.parent = 0u;
            return 0u;
        }
        cur_ += prefix_.length;
        return parent;
    }

    bool open_table(bool array, uint32_t& current) {
        const char* const start = cur_;
        uint32_t parent = consume_header_prefix();
        size_t depth = parent ? 2u : 1u;
        if (!parent) spaces();
        Token key;
        if (!read_key(key)) return false;
        while (take('.')) {
            if (++depth > 256u) return false;
            const uint32_t child = open_named_table<TableState::Implicit>(parent, key);
            if (!child) return false;
            spaces();
            if (!parent && !key.arena &&
                tree_.nodes()[0].first == child && tree_.nodes()[0].last == child &&
                cur_ - start <= 8) {
                const auto length = static_cast<size_t>(cur_ - start);
                const uint64_t mask = (length == 8u) ? ~uint64_t{0} : ((uint64_t{1} << (length * 8u)) - 1u);
                prefix_ = HeaderPrefix{flexser::detail::pack_first8(start, length), mask, child, static_cast<uint8_t>(length)};
            }
            parent = child;
            if (!read_key(key)) return false;
        }
        if (!take(']') || (array && !take(']'))) return false;
        if (array) {
            const uint32_t child = open_named_table<TableState::ArrayOfTables>(parent, key);
            if (!child) return false;
            current = tree_.append_child(child, {}, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
        } else {
            current = open_named_table<TableState::Header>(parent, key);
            if (!current) return false;
        }
        return true;
    }

    FLEXSER_AINLINE bool assignment(uint32_t parent, size_t depth) {
        Token key;
        if (depth >= 256u || !read_key(key)) return false;
        while (cur_ < end_ && *cur_ == '.') [[unlikely]] {
            ++cur_;
            if (++depth >= 256u) return false;
            const uint32_t child = open_named_table<TableState::Dotted>(parent, key);
            if (!child) return false;
            parent = child;
            spaces();
            if (!read_key(key)) return false;
        }
        if (!take('=')) return false;
        auto probe = tree_.probe_key(parent, key);
        if (probe.child != 0u) [[unlikely]] return false;
        return value(parent, key, depth + 1u, probe.slot, probe.hash);
    }

    static constexpr bool value_delimiter(char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n'
            || c == '#' || c == ',' || c == ']' || c == '}';
    }

    FLEXSER_AINLINE bool scalar(Token& token, NodeKind& kind) noexcept {
        const char* const start = cur_;
        if (start == end_) return false;
        const char first = *start;
        const char* const digit = start + (first == '+' || first == '-');
        const char* digit_end = digit;
        while (digit_end < end_ && static_cast<uint8_t>(*digit_end - '0') <= 9u) ++digit_end;
        const auto digit_count = static_cast<size_t>(digit_end - digit);
        if (digit_count > 0u && digit_count <= 18u && (digit_count == 1u || *digit != '0') &&
            (digit_end == end_ || value_delimiter(*digit_end))) [[likely]] {
            token = tree_.source_token(off_of(start), static_cast<size_t>(digit_end - start));
            cur_ = digit_end;
            kind = NodeKind::Int;
            return true;
        }

        while (cur_ < end_ && !value_delimiter(*cur_)) ++cur_;
        if (cur_ - start == 10 && end_ - cur_ >= 4 && cur_[0] == ' ' && cur_[3] == ':' &&
            core::is_valid_ymd_date(std::string_view(start, 10u))) {
            ++cur_;
            while (cur_ < end_ && !value_delimiter(*cur_)) ++cur_;
        }
        if (start == cur_) return false;
        token = tree_.source_token(off_of(start), static_cast<size_t>(cur_ - start));
        const std::string_view raw(start, static_cast<size_t>(cur_ - start));
        kind = (raw == "true" || raw == "false") ? NodeKind::Bool : core::classify_rfc3339_temporal(raw);
        if (kind == NodeKind::Null) kind = core::classify_radix_or_relaxed_number(raw);
        return kind != NodeKind::Null;
    }

    FLEXSER_AINLINE uint32_t attach_node(uint32_t parent, Token key, NodeKind kind, TableState st,
                                         size_t hint_slot, uint64_t hint_hash) {
        if (tree_.nodes()[parent].kind == NodeKind::Object && hint_slot != core::CoreStagingTree::kUnprobed) {
            const uint32_t id = tree_.link_raw(parent, key, kind, static_cast<uint8_t>(st));
            tree_.register_indexed_child(parent, id, hint_slot, hint_hash);
            return id;
        }
        return tree_.append_child(parent, key, kind, static_cast<uint8_t>(st));
    }

    bool value(uint32_t parent, Token key, size_t depth,
               size_t hint_slot = core::CoreStagingTree::kUnprobed, uint64_t hint_hash = 0) {
        if (depth > 256u) return false;
        spaces();
        if (cur_ == end_) return false;
        const char ch = *cur_;
        if (ch == '"' || ch == '\'') [[likely]] {
            Token text;
            if (!string(text, true)) return false;
            const uint32_t id = attach_node(parent, key, NodeKind::String, TableState::Value, hint_slot, hint_hash);
            auto& child = tree_.nodes()[id];
            child.value = text.offset;
            child.value_size = text.size;
            if (text.arena) child.flags |= core::StagingNode::ValueInArena;
            return true;
        }
        if (ch == '[') {
            ++cur_;
            const uint32_t array = attach_node(parent, key, NodeKind::Array, TableState::Value, hint_slot, hint_hash);
            if (!skip_lines()) return false;
            while (!take(']')) {
                if (!value(array, {}, depth + 1u) || !skip_lines()) return false;
                if (take(']')) return true;
                if (!take(',') || !skip_lines()) return false;
            }
            return true;
        }
        if (ch == '{') {
            ++cur_;
            const uint32_t table = attach_node(parent, key, NodeKind::Object, TableState::Inline, hint_slot, hint_hash);
            spaces();
            if (take('}')) return true;
            for (;;) {
                if (!assignment(table, depth)) return false;
                spaces();
                if (take('}')) return true;
                if (!take(',')) return false;
                spaces();
            }
        }
        Token text;
        NodeKind kind = NodeKind::Null;
        if (!scalar(text, kind)) return false;
        const uint32_t id = attach_node(parent, key, kind, TableState::Value, hint_slot, hint_hash);
        auto& child = tree_.nodes()[id];
        child.value = text.offset;
        child.value_size = text.size;
        return true;
    }

    const char* const base_;
    const char* cur_;
    const char* const end_;
    core::CoreStagingTree& tree_;
    HeaderPrefix prefix_{};
    bool saw_non_ascii_ = false;
};

} // namespace

Result<void> parse_into_tree(
    std::string_view sv, size_t bom, core::CoreStagingTree& out_tree,
    StringArena& /*arena*/, core::CoreStagingTree::Scratch& /*scratch*/, bool validate_utf8) {
    TomlStagingEngine eng(sv, out_tree);
    auto res = eng.parse_into_tree(bom);
    if (!res) return res;
    if (validate_utf8 && eng.saw_non_ascii()) [[unlikely]] {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
        }
    }
    return {};
}

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    {
        TapeBuilder fast_tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 4u) + 16u);
        bool fast_non_ascii = false;
        if (core::try_parse_sectioned_table_tape(sv, fast_tape, scratch.fast_dedup, fast_non_ascii)) [[likely]] {
            if (validate_utf8 && fast_non_ascii) [[unlikely]] {
                size_t bad = 0;
                if (!utf8::validate(sv, &bad)) {
                    scratch.trim_if_huge();
                    return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
                }
            }
            scratch.trim_if_huge();
            return {};
        }
    }

    TapeBuilder tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 20u) + 32u);
    core::CoreStagingTree tree(sv, tape.arena(), scratch, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
    auto res = parse_into_tree(sv, bom, tree, tape.arena(), scratch, validate_utf8);
    if (!res) {
        scratch.trim_if_huge();
        return res;
    }
    tree.emit_tape(tape, 0u);
    scratch.trim_if_huge();
    return {};
}

} // namespace detail

Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8) {
    return detail::parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_toml(sink, doc.root(), "");
    return sink.to_string();
}

} // namespace flexser::toml
