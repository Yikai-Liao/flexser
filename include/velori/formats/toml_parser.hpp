// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/escape.hpp"
#include "../core/simd_scan.hpp"
#include "../core/utf8_dfa.hpp"

#include <array>
#include <bit>
#include <functional>
#include <vector>

namespace velori::toml::detail {

enum class TableState : uint8_t { Value, Implicit, Header, Dotted, Inline, ArrayOfTables };

struct TomlBuildNode {
    uint32_t key = 0, key_size = 0;
    uint32_t value = 0, value_size = 0;
    uint32_t first = 0, last = 0, next = 0;
    NodeKind kind = NodeKind::Null;
    TableState state = TableState::Value;
    enum : uint8_t { KeyInArena = 1, ValueInArena = 2 };
    uint8_t arena_flags = 0;
    uint8_t table_width = 0;

    [[nodiscard]] bool key_in_arena() const noexcept { return (arena_flags & KeyInArena) != 0; }
    [[nodiscard]] bool value_in_arena() const noexcept { return (arena_flags & ValueInArena) != 0; }
};
static_assert(sizeof(TomlBuildNode) == 32);

struct TomlKeySlot {
    uint32_t table = 0;
    uint32_t child = 0;
};

struct Token {
    uint32_t offset, size;
    bool arena;
};

class BuildTable {
public:
    BuildTable(TapeBuilder& tape, std::string_view source, std::vector<TomlBuildNode>& nodes,
               std::vector<TomlKeySlot>& keys)
        : tape_(tape), src_(source), nodes_(nodes), keys_(keys) {
        nodes_.clear();
        keys_.assign(std::max<size_t>(64, keys_.size()), {});
        nodes_.emplace_back();
        nodes_[0].kind = NodeKind::Object;
        nodes_[0].state = TableState::Header;
    }

    // Build logical children before emitting the preorder tape: headers can reopen
    // an implicit parent and can add children to the last element of a table array.
    [[nodiscard]] Result<void> parse(size_t bom) {
        uint32_t current = 0;
        for (;;) {
            if (!skip_lines()) return error(bom);
            if (end()) break;
            if (take('[')) {
                const bool array = take('[');
                if (!open_table(array, current)) return error(bom);
            } else if (!assignment(current, 0)) {
                return error(bom);
            }
            if (!end_statement()) return error(bom);
        }
        emit(0, 0);
        tape_.finish();
        return {};
    }

private:
    static constexpr uint8_t indexed_width = 5;
    static constexpr size_t unprobed = static_cast<size_t>(-1);

    [[nodiscard]] Error error(size_t bom) const {
        return Error{ErrorCode::InvalidSyntax, bom + pos_, "invalid TOML 1.0 syntax or table definition"};
    }
    [[nodiscard]] bool end() const { return pos_ == src_.size(); }
    [[nodiscard]] char peek(size_t ahead = 0) const {
        return ahead < src_.size() - pos_ ? src_[pos_ + ahead] : '\0';
    }
    bool take(char c) {
        if (peek() != c) return false;
        ++pos_;
        return true;
    }
    void spaces() {
        while (peek() == ' ' || peek() == '\t') ++pos_;
    }
    bool newline() {
        if (peek() == '\r' && peek(1) == '\n') ++pos_;
        return take('\n');
    }
    static bool forbidden(char c) {
        const auto b = static_cast<unsigned char>(c);
        return (b < 0x20 && c != '\t') || b == 0x7f;
    }
    bool comment() {
        if (!take('#')) return true;
        while (!end() && peek() != '\n' && peek() != '\r') {
            if (forbidden(peek())) return false;
            ++pos_;
        }
        return true;
    }
    bool end_statement() {
        if (newline()) return true;
        spaces();
        return comment() && (end() || newline());
    }
    bool skip_lines() {
        for (;;) {
            switch (peek()) {
                case ' ': case '\t': ++pos_; break;
                case '#': if (!comment()) return false; break;
                case '\n': ++pos_; break;
                case '\r': if (!newline()) return true; break;
                default: return true;
            }
        }
    }
    static Token source_token(size_t first, size_t size) {
        return {static_cast<uint32_t>(first), static_cast<uint32_t>(size), false};
    }
    Token stored_token(std::string_view text) {
        return {tape_.arena().append(text), static_cast<uint32_t>(text.size()), true};
    }
    std::string_view view(Token token) const {
        return token.arena ? tape_.arena().view(token.offset, token.size)
                           : std::string_view(src_.data() + token.offset, token.size);
    }

    bool read_escape(std::string& out, bool multiline) {
        if (multiline && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) {
            spaces();
            if (!newline()) return false;
            do { spaces(); } while (newline());
            return true;
        }
        if (end()) return false;
        const char c = src_[pos_++];
        if (c == 'u' || c == 'U') {
            const size_t digits = c == 'u' ? 4 : 8;
            uint32_t cp = 0;
            if (src_.size() - pos_ < digits ||
                !escape::detail::parse_fixed_hex(src_.data() + pos_, digits, cp)) return false;
            char bytes[4];
            char* last = bytes;
            if (!escape::append_u32_utf8_checked(last, cp)) return false;
            pos_ += digits;
            out.append(bytes, last);
            return true;
        }
        if (c == '/') return false;
        const char simple = escape::detail::kJsonSimpleEscLut[static_cast<uint8_t>(c)];
        if (!simple) return false;
        out.push_back(simple);
        return true;
    }

    bool string(Token& token, bool allow_multiline) {
        const char quote = src_[pos_++];
        const bool multiline = allow_multiline && peek() == quote && peek(1) == quote;
        if (multiline) {
            pos_ += 2;
            newline();
        }
        const size_t first = pos_;
        if (!multiline) {
            const bool basic = quote == '"';
            constexpr uint64_t ones = 0x0101010101010101ULL;
            constexpr uint64_t high = ones * 0x80u;
            const uint64_t quote_bytes = ones * static_cast<uint8_t>(quote);
            auto has_zero = [](uint64_t word) { return (word - ones) & ~word & high; };
            for (; src_.size() - pos_ >= 8; pos_ += 8) {
                const auto word = velori::detail::load_u64_le(src_.data() + pos_);
                const auto control = (word - ones * 0x20u) & ~word & high;
                auto stop = control | has_zero(word ^ quote_bytes) | has_zero(word ^ (ones * 0x7fu));
                if (basic) stop |= has_zero(word ^ (ones * '\\'));
                if (stop) {
                    // A borrow can only mark bytes after the first match.
                    pos_ += std::countr_zero(stop) / 8u;
                    break;
                }
            }
            for (; pos_ < src_.size(); ++pos_) {
                const char c = src_[pos_];
                if (c == quote) {
                    token = source_token(first, pos_++ - first);
                    return true;
                }
                if (c == '\\' && basic) break;
                if (forbidden(c)) return false;
            }
            if (end()) return false;
        }
        size_t chunk = first;
        std::string decoded;
        bool changed = false;
        while (!end()) {
            const char c = peek();
            if (c == quote) {
                if (!multiline || (peek(1) == quote && peek(2) == quote)) {
                    size_t extra = 0;
                    if (multiline) {
                        while (extra < 2 && peek(3 + extra) == quote) ++extra;
                    }
                    const size_t content_end = pos_ + extra;
                    if (changed) {
                        decoded.append(src_.substr(chunk, content_end - chunk));
                        token = stored_token(decoded);
                    } else {
                        token = source_token(first, content_end - first);
                    }
                    pos_ = content_end + (multiline ? 3 : 1);
                    return true;
                }
                ++pos_;
                continue;
            }
            if (c == '\\' && quote == '"') {
                decoded.append(src_.substr(chunk, pos_ - chunk));
                ++pos_;
                if (!read_escape(decoded, multiline)) return false;
                chunk = pos_;
                changed = true;
                continue;
            }
            if (c == '\r' && multiline && peek(1) == '\n') {
                decoded.append(src_.substr(chunk, pos_ - chunk));
                decoded.push_back('\n');
                pos_ += 2;
                chunk = pos_;
                changed = true;
                continue;
            }
            if (forbidden(c) && !(multiline && c == '\n')) return false;
            ++pos_;
        }
        return false;
    }

    static constexpr auto bare_key_chars = [] {
        std::array<bool, 256> chars{};
        for (size_t c = 0; c < 128; ++c) chars[c] = simd::ascii_key_char(static_cast<char>(c));
        return chars;
    }();

    // Start at the key and consume horizontal space before its delimiter.
    VELORI_AINLINE bool read_key(Token& key) {
        const char first = peek();
        if (first == '"' || first == '\'') {
            if (!string(key, false)) return false;
        } else {
            const size_t start = pos_;
            while (!end() && bare_key_chars[static_cast<uint8_t>(src_[pos_])]) ++pos_;
            if (pos_ == start) return false;
            key = source_token(start, pos_ - start);
        }
        spaces();
        return true;
    }

    std::string_view key_at(uint32_t child) const {
        const auto& n = nodes_[child];
        return view({n.key, n.key_size, n.key_in_arena()});
    }

    size_t key_slot(uint32_t table, std::string_view key) const {
        const auto mask = keys_.size() - 1;
        const auto word = key.size() <= 8 ? velori::detail::pack_first8(key.data(), key.size())
                                         : std::hash<std::string_view>{}(key);
        auto hash = word ^ ((table + (key.size() << 16)) * 0x9e3779b97f4a7c15ULL);
        hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ULL;
        hash ^= hash >> 31;
        size_t slot = hash & mask;
        while (keys_[slot].child) {
            const auto& item = keys_[slot];
            if (item.table == table && velori::detail::fast_eq(key_at(item.child), key)) break;
            slot = (slot + 1) & mask;
        }
        return slot;
    }

    struct KeyProbe {
        uint32_t child = 0;
        size_t slot = unprobed;
    };

    VELORI_AINLINE KeyProbe probe_key(uint32_t table, Token key) const {
        const auto& parent = nodes_[table];
        if (!parent.first) return {};
        const auto text = view(key);
        if (parent.table_width == indexed_width) {
            const auto slot = key_slot(table, text);
            return {keys_[slot].child, slot};
        }
        for (auto child = parent.first; child; child = nodes_[child].next) {
            if (nodes_[child].key_size == text.size() &&
                velori::detail::fast_eq(key_at(child), text)) return {child};
        }
        return {};
    }

    void add_key(uint32_t table, uint32_t child, size_t slot = unprobed) {
        if (key_count_ >= keys_.size() / 2) {
            auto previous = std::move(keys_);
            keys_.assign(previous.size() * 2, {});
            for (const auto item : previous) {
                if (item.child) keys_[key_slot(item.table, key_at(item.child))] = item;
            }
            slot = unprobed;
        }
        if (slot == unprobed) slot = key_slot(table, key_at(child));
        keys_[slot] = {table, child};
        ++key_count_;
    }

    void index_if_needed(uint32_t parent, uint32_t child) {
        auto& table = nodes_[parent];
        if (table.table_width == indexed_width) {
            add_key(parent, child);
            return;
        }
        // The width saturates once the sibling list is registered in the index.
        if (++table.table_width < indexed_width) return;
        for (auto item = table.first; item; item = nodes_[item].next) add_key(parent, item);
    }

    [[nodiscard]] uint32_t node_id(const TomlBuildNode& node) const noexcept {
        return static_cast<uint32_t>(&node - nodes_.data());
    }

    // The returned reference is valid until the next node insertion.
    TomlBuildNode& link(uint32_t parent, Token key, NodeKind kind, TableState state) {
        auto& child = nodes_.emplace_back(TomlBuildNode{
            .key = key.offset, .key_size = key.size, .kind = kind,
            .state = state, .arena_flags = key.arena ? uint8_t{TomlBuildNode::KeyInArena} : uint8_t{0}});
        const auto id = node_id(child);
        auto& p = nodes_[parent];
        if (p.last) nodes_[p.last].next = id;
        else p.first = id;
        p.last = id;
        return child;
    }

    TomlBuildNode& append(uint32_t parent, Token key, NodeKind kind, TableState state) {
        auto& child = link(parent, key, kind, state);
        if (nodes_[parent].kind == NodeKind::Object) index_if_needed(parent, node_id(child));
        return child;
    }

    template <TableState Requested>
    uint32_t open_named_table(uint32_t parent, Token key) {
        static_assert(Requested != TableState::Value && Requested != TableState::Inline);
        constexpr auto kind = Requested == TableState::ArrayOfTables ? NodeKind::Array : NodeKind::Object;
        auto [child, slot] = probe_key(parent, key);
        if (!child) {
            if (slot == unprobed) return node_id(append(parent, key, kind, Requested));
            child = node_id(link(parent, key, kind, Requested));
            add_key(parent, child, slot);
            return child;
        }

        auto& node = nodes_[child];
        if constexpr (Requested == TableState::Implicit) {
            if (node.state == TableState::ArrayOfTables) return node.last;
            return node.kind == NodeKind::Object && node.state != TableState::Inline ? child : 0;
        } else if constexpr (Requested == TableState::ArrayOfTables) {
            return node.state == Requested ? child : 0;
        } else {
            if (node.state == TableState::Implicit) {
                node.state = Requested;
                return child;
            }
            return Requested == TableState::Dotted && node.state == Requested ? child : 0;
        }
    }

    // Keep the exact header bytes through the start of its second key for source-backed keys.
    // Only a sole root object is eligible. Table arrays resolve their current row per header.
    struct HeaderPrefix {
        uint64_t word = 0, mask = 0;
        uint32_t parent = 0;
        uint8_t length = 0;
    };

    uint32_t consume_header_prefix() {
        const auto parent = prefix_.parent;
        if (!parent) return 0;
        if (src_.size() - pos_ < 8 ||
            (velori::detail::load_u64_le(src_.data() + pos_) & prefix_.mask) != prefix_.word) {
            prefix_.parent = 0;
            return 0;
        }
        pos_ += prefix_.length;
        return parent;
    }

    bool open_table(bool array, uint32_t& current) {
        const auto start = pos_;
        uint32_t parent = consume_header_prefix();
        size_t depth = parent ? 2 : 1;
        if (!parent) spaces();
        Token key;
        if (!read_key(key)) return false;
        while (take('.')) {
            if (++depth > 256) return false;
            const auto child = open_named_table<TableState::Implicit>(parent, key);
            if (!child) return false;
            spaces();
            if (!parent && !key.arena && nodes_[0].first == child && nodes_[0].last == child && pos_ - start <= 8) {
                const auto length = pos_ - start;
                const auto mask = length == 8 ? ~uint64_t{0} : (uint64_t{1} << (length * 8u)) - 1;
                prefix_ = {velori::detail::pack_first8(src_.data() + start, length),
                           mask, child, static_cast<uint8_t>(length)};
            }
            parent = child;
            if (!read_key(key)) return false;
        }
        if (!take(']') || (array && !take(']'))) return false;
        if (array) {
            const auto child = open_named_table<TableState::ArrayOfTables>(parent, key);
            if (!child) return false;
            current = node_id(append(child, {}, NodeKind::Object, TableState::Header));
        } else {
            current = open_named_table<TableState::Header>(parent, key);
            if (!current) return false;
        }
        return true;
    }

    bool assignment(uint32_t parent, size_t depth) {
        Token key;
        if (depth >= 256 || !read_key(key)) return false;
        while (take('.')) {
            if (++depth >= 256) return false;
            const auto child = open_named_table<TableState::Dotted>(parent, key);
            if (!child) return false;
            parent = child;
            spaces();
            if (!read_key(key)) return false;
        }
        return take('=') && !probe_key(parent, key).child && value(parent, key, depth + 1);
    }

    static int digits(std::string_view s) {
        int n = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return -1;
            n = n * 10 + c - '0';
        }
        return n;
    }

    static bool date(std::string_view s) {
        if (s.size() < 10 || s[4] != '-' || s[7] != '-') return false;
        const int y = digits(s.substr(0, 4));
        const int m = digits(s.substr(5, 2));
        const int d = digits(s.substr(8, 2));
        constexpr int months[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        const bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
        return y >= 0 && m >= 1 && m <= 12 && d >= 1 && d <= months[m - 1] + (m == 2 && leap);
    }

    static size_t time(std::string_view s) {
        if (s.size() < 8 || s[2] != ':' || s[5] != ':') return 0;
        const int h = digits(s.substr(0, 2)), m = digits(s.substr(3, 2)), sec = digits(s.substr(6, 2));
        if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return 0;
        size_t length = 8;
        if (length < s.size() && s[length] == '.') {
            ++length;
            while (length < s.size() && s[length] >= '0' && s[length] <= '9') ++length;
            if (length == 9) return 0;
        }
        return length;
    }

    static NodeKind classify_date(std::string_view s) {
        if (!date(s)) return time(s) == s.size() && !s.empty() ? NodeKind::Time : NodeKind::Null;
        if (s.size() == 10) return NodeKind::Date;
        if (s[10] != ' ' && s[10] != 't' && s[10] != 'T') return NodeKind::Null;
        s.remove_prefix(11);
        const size_t length = time(s);
        if (!length) return NodeKind::Null;
        s.remove_prefix(length);
        if (s.empty()) return NodeKind::LocalDateTime;
        if (s == "Z" || s == "z") return NodeKind::OffsetDateTime;
        if (s.size() != 6 || (s[0] != '+' && s[0] != '-') || s[3] != ':') return NodeKind::Null;
        const int h = digits(s.substr(1, 2)), m = digits(s.substr(4, 2));
        return h >= 0 && h <= 23 && m >= 0 && m <= 59 ? NodeKind::OffsetDateTime : NodeKind::Null;
    }

    static NodeKind classify_number(std::string_view s) {
        auto magnitude = s;
        if (magnitude.front() == '+' || magnitude.front() == '-') magnitude.remove_prefix(1);
        if (magnitude == "nan" || magnitude == "inf") return NodeKind::Float;
        if (magnitude.empty()) return NodeKind::Null;
        if (s.size() > 2 && s.front() == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
            const int base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
            bool previous_digit = false;
            for (const char c : s.substr(2)) {
                if (c == '_' && previous_digit) { previous_digit = false; continue; }
                const int d = escape::hex_nibble(c);
                if (d < 0 || d >= base) return NodeKind::Null;
                previous_digit = true;
            }
            const auto integer = num::parse_u64(s);
            return previous_digit && integer && *integer <= INT64_MAX ? NodeKind::Int : NodeKind::Null;
        }
        if (magnitude.size() > 1 && magnitude[0] == '0' &&
            (magnitude[1] == '_' || (magnitude[1] >= '0' && magnitude[1] <= '9'))) return NodeKind::Null;
        switch (num::classify_config_number(s)) {
            case num::NumLexKind::Int: return num::parse_i64(s) ? NodeKind::Int : NodeKind::Null;
            case num::NumLexKind::Float: return NodeKind::Float;
            default: return NodeKind::Null;
        }
    }

    static constexpr bool value_delimiter(char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n'
            || c == '#' || c == ',' || c == ']' || c == '}';
    }

    bool scalar(Token& token, NodeKind& kind) {
        const size_t start = pos_;
        const char first = peek();
        const size_t digit = start + (first == '+' || first == '-');
        const size_t digit_count = simd::detail::ascii_prefix<[](char c) { return c >= '0' && c <= '9'; }>(
            {src_.data() + digit, src_.size() - digit});
        const size_t digit_end = digit + digit_count;
        if (digit_count && digit_count <= 18 && (digit_count == 1 || src_[digit] != '0') &&
            (digit_end == src_.size() || value_delimiter(src_[digit_end]))) {
            token = source_token(start, digit_end - start);
            pos_ = digit_end;
            kind = NodeKind::Int;
            return true;
        }

        while (!end() && !value_delimiter(peek())) ++pos_;
        if (pos_ - start == 10 && peek() == ' ' && peek(3) == ':' && date(src_.substr(start, 10))) {
            ++pos_;
            while (!end() && !value_delimiter(peek())) ++pos_;
        }
        if (start == pos_) return false;
        token = source_token(start, pos_ - start);
        const auto raw = view(token);
        kind = raw == "true" || raw == "false" ? NodeKind::Bool : classify_date(raw);
        if (kind == NodeKind::Null) kind = classify_number(raw);
        return kind != NodeKind::Null;
    }

    bool value(uint32_t parent, Token key, size_t depth) {
        if (depth > 256) return false;
        spaces();
        if (take('[')) {
            const auto array = node_id(append(parent, key, NodeKind::Array, TableState::Value));
            if (!skip_lines()) return false;
            while (!take(']')) {
                if (!value(array, {}, depth + 1) || !skip_lines()) return false;
                if (take(']')) return true;
                if (!take(',') || !skip_lines()) return false;
            }
            return true;
        }
        if (take('{')) {
            const auto table = node_id(append(parent, key, NodeKind::Object, TableState::Inline));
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
        NodeKind kind = NodeKind::String;
        if (peek() == '"' || peek() == '\'') {
            if (!string(text, true)) return false;
        } else if (!scalar(text, kind)) {
            return false;
        }
        auto& child = append(parent, key, kind, TableState::Value);
        child.value = text.offset;
        child.value_size = text.size;
        if (text.arena) child.arena_flags |= TomlBuildNode::ValueInArena;
        return true;
    }

    void emit(uint32_t id, uint32_t parent) {
        const auto& node = nodes_[id];
        const auto index = tape_.open_container(node.kind, parent, node.key, node.key_size, node.key_in_arena());
        for (auto child = node.first; child; child = nodes_[child].next) {
            const auto& n = nodes_[child];
            if (n.kind == NodeKind::Array || n.kind == NodeKind::Object) {
                emit(child, index);
            } else {
                tape_.emit_leaf(n.kind, index, n.key, n.key_size, n.key_in_arena(), n.value, n.value_size,
                                n.value_in_arena(), n.kind == NodeKind::Bool && n.value_size == 4);
            }
        }
        tape_.close_container(index);
    }

    TapeBuilder& tape_;
    std::string_view src_;
    std::vector<TomlBuildNode>& nodes_;
    std::vector<TomlKeySlot>& keys_;
    size_t key_count_ = 0;
    size_t pos_ = 0;
    HeaderPrefix prefix_;
};

} // namespace velori::toml::detail
