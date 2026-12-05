// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/toml_parser.hpp — Raw-Pointer + 8B SWAR + `CoreStagingTree` TOML 1.0
// ----------------------------------------------------------------------------
// Eliminates per-byte `pos_ < size()` bounds branches via direct `const char*`
// cursors, tracks `saw_non_ascii_` inline so ASCII TOML skips a second full-buffer
// UTF-8 pass, reuses `GenerationKeyTable` (`0` `memset` across parses), and emits
// directly to `TapeBuilder` (DOM) or `StagingValueCursor` (`from_toml<T>`).
// ============================================================================

#include <flexser/core/document.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/small_stack.hpp>
#include <flexser/core/staging.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace flexser::toml::detail {

enum class TableState : uint8_t {
    Value = 0,
    Implicit = 1,
    Header = 2,
    Dotted = 3,
    Inline = 4,
    ArrayOfTables = 5,
};

class TomlEngine {
public:
    using Token = core::StagingToken;

    TomlEngine(std::string_view source, StringArena& arena, core::CoreStagingTree::Scratch& scratch)
        : base_(source.data()), cur_(source.data()), end_(source.data() + source.size()),
          tree_(source, arena, scratch, NodeKind::Object, static_cast<uint8_t>(TableState::Header)) {}

    [[nodiscard]] bool saw_non_ascii() const noexcept { return saw_non_ascii_; }
    [[nodiscard]] const core::CoreStagingTree& tree() const noexcept { return tree_; }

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
public:
    static constexpr bool forbidden(char c) noexcept {
        const auto b = static_cast<unsigned char>(c);
        return (b < 0x20u && c != '\t') || b == 0x7fu;
    }
private:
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

public:
    static constexpr auto kBareKeyChars = [] {
        std::array<bool, 256> chars{};
        for (size_t c = 0; c < 128; ++c) chars[c] = simd::is_ident_char(static_cast<char>(c));
        return chars;
    }();

private:
    FLEXSER_AINLINE bool read_key(Token& key) {
        if (cur_ == end_) return false;
        const char first = *cur_;
        if (first == '"' || first == '\'') [[unlikely]] {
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
        static_assert(Requested != TableState::Value && Requested != TableState::Inline);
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
        if (end_ - cur_ < 8 ||
            (flexser::detail::load_u64_le(cur_) & prefix_.mask) != prefix_.word) {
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

public:
    static int digits(std::string_view s) noexcept {
        int n = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return -1;
            n = n * 10 + (c - '0');
        }
        return n;
    }

    static bool date(std::string_view s) noexcept {
        if (s.size() < 10u || s[4] != '-' || s[7] != '-') return false;
        const int y = digits(s.substr(0, 4)), m = digits(s.substr(5, 2)), d = digits(s.substr(8, 2));
        constexpr int months[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        const bool leap = (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
        return y >= 0 && m >= 1 && m <= 12 && d >= 1 && d <= months[m - 1] + (m == 2 && leap);
    }

    static size_t time(std::string_view s) noexcept {
        if (s.size() < 8u || s[2] != ':' || s[5] != ':') return 0u;
        const int h = digits(s.substr(0, 2)), m = digits(s.substr(3, 2)), sec = digits(s.substr(6, 2));
        if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return 0u;
        size_t length = 8u;
        if (length < s.size() && s[length] == '.') {
            ++length;
            while (length < s.size() && s[length] >= '0' && s[length] <= '9') ++length;
            if (length == 9u) return 0u;
        }
        return length;
    }

    static NodeKind classify_date(std::string_view s) noexcept {
        if (!date(s)) return (time(s) == s.size() && !s.empty()) ? NodeKind::Time : NodeKind::Null;
        if (s.size() == 10u) return NodeKind::Date;
        if (s[10] != ' ' && s[10] != 't' && s[10] != 'T') return NodeKind::Null;
        s.remove_prefix(11u);
        const size_t length = time(s);
        if (!length) return NodeKind::Null;
        s.remove_prefix(length);
        if (s.empty()) return NodeKind::LocalDateTime;
        if (s == "Z" || s == "z") return NodeKind::OffsetDateTime;
        if (s.size() != 6u || (s[0] != '+' && s[0] != '-') || s[3] != ':') return NodeKind::Null;
        const int h = digits(s.substr(1, 2)), m = digits(s.substr(4, 2));
        return (h >= 0 && h <= 23 && m >= 0 && m <= 59) ? NodeKind::OffsetDateTime : NodeKind::Null;
    }

    static NodeKind classify_number(std::string_view s) noexcept {
        auto magnitude = s;
        if (magnitude.front() == '+' || magnitude.front() == '-') magnitude.remove_prefix(1u);
        if (magnitude == "nan" || magnitude == "inf") return NodeKind::Float;
        if (magnitude.empty()) return NodeKind::Null;
        if (s.size() > 2u && s.front() == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
            const int base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
            bool previous_digit = false;
            for (const char c : s.substr(2u)) {
                if (c == '_' && previous_digit) { previous_digit = false; continue; }
                const int d = escape::hex_nibble(c);
                if (d < 0 || d >= base) return NodeKind::Null;
                previous_digit = true;
            }
            const auto integer = num::parse_u64(s);
            return (previous_digit && integer && *integer <= static_cast<uint64_t>(INT64_MAX))
                       ? NodeKind::Int : NodeKind::Null;
        }
        if (magnitude.size() > 1u && magnitude[0] == '0' &&
            (magnitude[1] == '_' || (magnitude[1] >= '0' && magnitude[1] <= '9'))) return NodeKind::Null;
        switch (num::classify_relaxed_number(s)) {
            case num::NumLexKind::Int:   return num::parse_i64(s) ? NodeKind::Int : NodeKind::Null;
            case num::NumLexKind::Float: return NodeKind::Float;
            default:                     return NodeKind::Null;
        }
    }

    static constexpr bool value_delimiter(char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n'
            || c == '#' || c == ',' || c == ']' || c == '}';
    }

private:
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
            date(std::string_view(start, 10u))) {
            ++cur_;
            while (cur_ < end_ && !value_delimiter(*cur_)) ++cur_;
        }
        if (start == cur_) return false;
        token = tree_.source_token(off_of(start), static_cast<size_t>(cur_ - start));
        const std::string_view raw(start, static_cast<size_t>(cur_ - start));
        kind = (raw == "true" || raw == "false") ? NodeKind::Bool : classify_date(raw);
        if (kind == NodeKind::Null) kind = classify_number(raw);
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
    core::CoreStagingTree tree_;
    HeaderPrefix prefix_{};
    bool saw_non_ascii_ = false;
};


// ============================================================================
// `TomlFastTapeEngine`: Optimistic Single-Pass Direct `TapeNode*` Streamer
// ----------------------------------------------------------------------------
// Emits sequential conflict-free TOML (`[a.b]` tables + key-value pairs) in ONE
// pass directly into `TapeBuilder` with ZERO `StagingNode` intermediate tree.
// Delegates any out-of-order reopened table, `[[aot]]`, dotted assignment,
// multiline/escaped string, or collision seamlessly to `TomlEngine`.
// ============================================================================

class TomlFastTapeEngine {
public:
    TomlFastTapeEngine(std::string_view src, TapeBuilder& tb, core::FastKeyDedupTable& dedup, bool& out_non_ascii) noexcept
        : base_(src.data()), cur_(src.data()), end_(src.data() + src.size()),
          tb_(tb), dedup_(dedup), saw_non_ascii_(out_non_ascii) {}

    [[nodiscard]] bool run() {
        const size_t in_sz = static_cast<size_t>(end_ - base_);
        out_ = tb_.reserve_raw_batch((in_sz / 4u) + 16u);
        tape_base_ = tb_.nodes().data();

        // Root Object at index 1
        const uint32_t root_idx = emit_raw_container(NodeKind::Object, 0u, 0u, 0u);
        OpenFrame* rf = stack_.push_uninit_checked(256u);
        rf->tape_idx = root_idx;
        rf->scope_id = ++next_scope_id_;
        rf->name_off = 0u;
        rf->name_len = 0u;
        rf->name_w0 = 0ULL;
        rf->inline_cnt = 0u;
        rf->is_implicit = false;

        for (;;) {
            if (!skip_ws_and_comments()) return false;
            if (cur_ == end_) break;
            if (*cur_ == '[') {
                ++cur_;
                if (cur_ < end_ && *cur_ == '[') return false; // `[[aot]]` -> staging
                if (!open_table_header()) return false;
            } else {
                if (!parse_kv_line()) return false;
            }
            if (!end_of_line()) return false;
        }

        while (stack_.size() > 1u) {
            const OpenFrame f = stack_.pop();
            tape_base_[f.tape_idx].val_or_end = cur_node_idx();
        }
        tape_base_[root_idx].val_or_end = cur_node_idx();
        tb_.commit_raw_batch(out_);
        tb_.finish();
        return true;
    }

private:
    struct alignas(64) OpenFrame {
        uint32_t tape_idx;
        uint32_t scope_id;
        uint32_t name_off;
        uint32_t name_len;
        uint64_t name_w0;
        uint8_t inline_cnt;
        bool is_implicit;
        uint64_t inline_kw[4];
    };

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_node_idx() const noexcept {
        return static_cast<uint32_t>(out_ - tape_base_);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_raw_container(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen) {
        const uint32_t idx = cur_node_idx();
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb_.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out_++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, false);
        return idx;
    }

    FLEXSER_AINLINE void emit_raw_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, uint32_t voff, uint32_t vlen, bool btrue) {
        const uint32_t idx = cur_node_idx();
        uint32_t kp = klen, vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb_.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out_++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, kp, voff, vp, btrue, false, false);
    }

    FLEXSER_AINLINE void skip_spaces() noexcept {
        while (cur_ < end_ && (*cur_ == ' ' || *cur_ == '\t')) ++cur_;
    }

    [[nodiscard]] FLEXSER_AINLINE bool skip_comment_rest() noexcept {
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

    [[nodiscard]] FLEXSER_AINLINE bool skip_ws_and_comments() noexcept {
        while (cur_ < end_) {
            const char c = *cur_;
            if (c == ' ' || c == '\t' || c == '\n') { ++cur_; continue; }
            if (c == '\r') {
                if (cur_ + 1 < end_ && cur_[1] == '\n') { cur_ += 2; continue; }
                return false;
            }
            if (c == '#') {
                ++cur_;
                if (!skip_comment_rest()) return false;
                continue;
            }
            return true;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool end_of_line() noexcept {
        if (cur_ < end_ && *cur_ == '\n') [[likely]] { ++cur_; return true; }
        skip_spaces();
        if (cur_ < end_ && *cur_ == '#') {
            ++cur_;
            if (!skip_comment_rest()) return false;
        }
        if (cur_ == end_) return true;
        if (*cur_ == '\n') { ++cur_; return true; }
        if (*cur_ == '\r' && cur_ + 1 < end_ && cur_[1] == '\n') { cur_ += 2; return true; }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_clean_quoted(uint32_t& out_off, uint32_t& out_len) noexcept {
        const char q = *cur_++;
        if (end_ - cur_ >= 2 && cur_[0] == q && cur_[1] == q) return false; // multiline -> staging
        const char* const first = cur_;
        const bool basic = (q == '"');
        constexpr uint64_t kOnes = 0x0101010101010101ULL;
        constexpr uint64_t kHi   = 0x8080808080808080ULL;
        const uint64_t qbytes = kOnes * static_cast<uint8_t>(q);
        auto has_zero = [](uint64_t w) noexcept { return (w - kOnes) & ~w & kHi; };
        for (; end_ - cur_ >= 8; cur_ += 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur_);
            if ((w & kHi) != 0) saw_non_ascii_ = true;
            uint64_t stop = ((w - kOnes * 0x20u) & ~w & kHi) | has_zero(w ^ qbytes) | has_zero(w ^ (kOnes * 0x7fu));
            if (basic) stop |= has_zero(w ^ (kOnes * '\\'));
            if (stop != 0) {
                cur_ += static_cast<size_t>(std::countr_zero(stop) >> 3);
                break;
            }
        }
        for (; cur_ < end_; ++cur_) {
            const char c = *cur_;
            if (c == q) {
                out_off = static_cast<uint32_t>(first - base_);
                out_len = static_cast<uint32_t>(cur_ - first);
                ++cur_;
                return true;
            }
            if (c == '\\' && basic) return false; // escape -> staging
            const auto b = static_cast<uint8_t>(c);
            if (b >= 0x80u) saw_non_ascii_ = true;
            else if (TomlEngine::forbidden(c)) return false;
        }
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_simple_key(uint32_t& out_off, uint32_t& out_len) noexcept {
        if (cur_ == end_) return false;
        const char c = *cur_;
        if (c == '"' || c == '\'') [[unlikely]] {
            if (!read_clean_quoted(out_off, out_len)) return false;
        } else {
            const char* const s = cur_;
            while (cur_ < end_ && TomlEngine::kBareKeyChars[static_cast<uint8_t>(*cur_)]) ++cur_;
            if (cur_ == s) return false;
            out_off = static_cast<uint32_t>(s - base_);
            out_len = static_cast<uint32_t>(cur_ - s);
        }
        skip_spaces();
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool register_unique_key(OpenFrame& f, uint32_t koff, uint32_t klen) {
        const char* const kptr = base_ + koff;
        if (f.inline_cnt == 5u) {
            return dedup_.insert_unique(f.scope_id, kptr, klen, end_);
        }
        if (f.inline_cnt < 4u && klen <= 7u) [[likely]] {
            const uint64_t kw = (flexser::detail::pack_first8_fast(kptr, klen, end_) << 8)
                              | static_cast<uint64_t>(klen);
            for (uint8_t i = 0; i < f.inline_cnt; ++i) {
                if (f.inline_kw[i] == kw) [[unlikely]] return false;
            }
            f.inline_kw[f.inline_cnt++] = kw;
            return true;
        }
        return register_unique_key_hashed(f, kptr, klen);
    }

    [[nodiscard]] FLEXSER_AINLINE bool register_unique_key_hashed(OpenFrame& f, const char* kptr, uint32_t klen) {
        if (!dedup_init_) {
            dedup_init_ = true;
            dedup_.reset(std::max<size_t>(256u, std::bit_ceil((static_cast<size_t>(end_ - base_) / 24u) + 64u)));
        }
        if (f.inline_cnt < 5u) {
            for (uint8_t i = 0; i < f.inline_cnt; ++i) {
                const uint64_t kw = f.inline_kw[i];
                const size_t ilen = static_cast<size_t>(kw & 0xFFu);
                char kbuf[8];
                const uint64_t raw = kw >> 8;
                std::memcpy(kbuf, &raw, 8u);
                (void)dedup_.insert_unique(f.scope_id, kbuf, ilen, kbuf + 8u);
            }
            f.inline_cnt = 5u;
        }
        return dedup_.insert_unique(f.scope_id, kptr, klen, end_);
    }

    FLEXSER_AINLINE void close_down_to_depth(size_t target_stack_size) noexcept {
        while (stack_.size() > target_stack_size) {
            const OpenFrame closed = stack_.pop();
            tape_base_[closed.tape_idx].val_or_end = cur_node_idx();
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool same_frame_key(const OpenFrame& f, uint32_t koff, uint32_t klen, uint64_t w0) const noexcept {
        if (f.name_len != klen || f.name_w0 != w0) return false;
        return klen <= 8u || std::memcmp(base_ + f.name_off + 8u, base_ + koff + 8u, klen - 8u) == 0;
    }

    [[nodiscard]] FLEXSER_AINLINE bool open_table_header() {
        size_t depth = 1u; // stack_[0] is doc root

        // Fast 1-load prefix skip when `stack_[1]` (`"nodes"`) is open and `[nodes.` repeats!
        if (stack_.size() >= 2u) {
            const OpenFrame& s1 = stack_[1];
            if (s1.name_len > 0u && s1.name_len <= 7u &&
                static_cast<size_t>(end_ - cur_) >= 8u &&
                cur_[s1.name_len] == '.') [[likely]] {
                const uint64_t mask = (uint64_t{1} << (s1.name_len * 8u)) - 1ULL;
                if ((flexser::detail::load_u64_le(cur_) & mask) == s1.name_w0) [[likely]] {
                    cur_ += s1.name_len + 1u;
                    depth = 2u;
                }
            }
        }
        if (depth == 1u) skip_spaces();

        for (;;) {
            if (depth >= 255u) return false;
            if (depth > 1u) skip_spaces();
            uint32_t koff = 0, klen = 0;
            if (!read_simple_key(koff, klen)) return false;
            const bool has_dot = (cur_ < end_ && *cur_ == '.');
            if (has_dot) ++cur_;

            const uint64_t w0 = flexser::detail::pack_first8_fast(base_ + koff, klen, end_);
            if (depth < stack_.size() && same_frame_key(stack_[depth], koff, klen, w0)) {
                if (!has_dot) {
                    if (!stack_[depth].is_implicit) return false; // duplicate `[table]`
                    close_down_to_depth(depth + 1u);
                    stack_[depth].is_implicit = false;
                    return cur_ < end_ && *cur_++ == ']';
                }
                ++depth;
                continue;
            }

            close_down_to_depth(depth);
            OpenFrame& parent = stack_.back();
            if (!register_unique_key(parent, koff, klen)) return false; // reopened table or scalar collision!

            const uint32_t cidx = emit_raw_container(NodeKind::Object, parent.tape_idx, koff, klen);
            OpenFrame* nf = stack_.push_uninit_checked(256u);
            if (!nf) return false;
            nf->tape_idx = cidx;
            nf->scope_id = ++next_scope_id_;
            nf->name_off = koff;
            nf->name_len = klen;
            nf->name_w0 = w0;
            nf->inline_cnt = 0u;
            nf->is_implicit = has_dot;

            if (!has_dot) {
                return cur_ < end_ && *cur_++ == ']';
            }
            ++depth;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool parse_kv_line() {
        uint32_t koff = 0, klen = 0;
        if (cur_ < end_ && *cur_ != '"' && *cur_ != '\'') [[likely]] {
            const char* const s = cur_;
            while (cur_ < end_ && TomlEngine::kBareKeyChars[static_cast<uint8_t>(*cur_)]) ++cur_;
            if (cur_ == s) return false;
            koff = static_cast<uint32_t>(s - base_);
            klen = static_cast<uint32_t>(cur_ - s);
            if (end_ - cur_ >= 3 && cur_[0] == ' ' && cur_[1] == '=' && cur_[2] == ' ') [[likely]] {
                cur_ += 3;
            } else {
                skip_spaces();
                if (cur_ >= end_ || *cur_ != '=') return false;
                ++cur_;
                skip_spaces();
            }
        } else {
            if (!read_simple_key(koff, klen)) return false;
            if (cur_ >= end_ || *cur_ != '=') return false;
            ++cur_;
            skip_spaces();
        }
        if (cur_ == end_) return false;

        OpenFrame& parent = stack_.back();
        if (!register_unique_key(parent, koff, klen)) return false;

        const char ch = *cur_;
        if (ch == '"' || ch == '\'') [[likely]] {
            uint32_t voff = 0, vlen = 0;
            if (!read_clean_quoted(voff, vlen)) return false;
            emit_raw_leaf(NodeKind::String, parent.tape_idx, koff, klen, voff, vlen, false);
            return true;
        }
        if (ch == '[' || ch == '{') return false; // inline collections -> staging

        const char* const start = cur_;
        const char* const dstart = start + (ch == '+' || ch == '-');
        const char* dend = dstart;
        while (dend < end_ && static_cast<uint8_t>(*dend - '0') <= 9u) ++dend;
        const auto dcnt = static_cast<size_t>(dend - dstart);
        if (dcnt > 0u && dcnt <= 18u && (dcnt == 1u || *dstart != '0') &&
            (dend == end_ || *dend == '\n' || *dend == '\r' || *dend == ' ' || *dend == '\t' || *dend == '#')) [[likely]] {
            cur_ = dend;
            emit_raw_leaf(NodeKind::Int, parent.tape_idx, koff, klen,
                          static_cast<uint32_t>(start - base_), static_cast<uint32_t>(dend - start), false);
            return true;
        }

        while (cur_ < end_ && *cur_ != ' ' && *cur_ != '\t' && *cur_ != '\r' && *cur_ != '\n' && *cur_ != '#') ++cur_;
        if (cur_ - start == 10 && end_ - cur_ >= 4 && cur_[0] == ' ' && cur_[3] == ':' &&
            TomlEngine::date(std::string_view(start, 10u))) {
            ++cur_;
            while (cur_ < end_ && *cur_ != ' ' && *cur_ != '\t' && *cur_ != '\r' && *cur_ != '\n' && *cur_ != '#') ++cur_;
        }
        if (cur_ == start) return false;
        const std::string_view raw(start, static_cast<size_t>(cur_ - start));
        NodeKind kind = (raw == "true" || raw == "false") ? NodeKind::Bool : TomlEngine::classify_date(raw);
        if (kind == NodeKind::Null) kind = TomlEngine::classify_number(raw);
        if (kind == NodeKind::Null) return false;
        emit_raw_leaf(kind, parent.tape_idx, koff, klen,
                      static_cast<uint32_t>(start - base_), static_cast<uint32_t>(raw.size()),
                      (kind == NodeKind::Bool) && (raw.size() == 4u));
        return true;
    }

    const char* const base_;
    const char* cur_;
    const char* const end_;
    TapeBuilder& tb_;
    core::FastKeyDedupTable& dedup_;
    bool& saw_non_ascii_;
    TapeNode* tape_base_ = nullptr;
    TapeNode* out_ = nullptr;
    flexser::detail::SmallStack<OpenFrame, 32> stack_;
    uint32_t next_scope_id_ = 0;
    bool dedup_init_ = false;
};

} // namespace flexser::toml::detail
