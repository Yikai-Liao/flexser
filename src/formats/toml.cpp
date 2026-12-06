// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/toml.hpp>

#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include <flexser/core/simd_scan.hpp>
#include <flexser/core/small_stack.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

constexpr uint8_t kVisitedBySinkFlag = 0x80u;

constexpr auto kBareKeyChars = []() consteval {
    std::array<bool, 256> chars{};
    for (size_t c = 0; c < 128u; ++c) chars[c] = simd::is_ident_char(static_cast<char>(c));
    return chars;
}();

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
            if (c == '_' && prev_d) { prev_d = false; continue; }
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

// Shared low-level TOML 1.0 lexical scanner operating on (cur, end, arena).
struct TomlLexCursor {
    const char* base = nullptr;
    const char*& cur;
    const char* end = nullptr;
    size_t bom = 0;
    StringArena& arena;
    bool& saw_non_ascii;

    [[nodiscard]] FLEXSER_AINLINE size_t off_of(const char* p) const noexcept {
        return static_cast<size_t>(p - base);
    }
    [[nodiscard]] FLEXSER_AINLINE size_t src_off(const char* p) const noexcept {
        return bom + static_cast<size_t>(p - base);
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
        if (cur < end) {
            if (*cur == '\n') { ++cur; return true; }
            if (*cur == '\r' && cur + 1 < end && cur[1] == '\n') { cur += 2; return true; }
        }
        return false;
    }

    [[nodiscard]] bool comment() noexcept {
        if (!take('#')) return true;
        while (end - cur >= 8) {
            const uint64_t w = flexser::detail::load_u64_le(cur);
            constexpr uint64_t kOnes = 0x0101010101010101ULL;
            constexpr uint64_t kHi   = 0x8080808080808080ULL;
            if ((w & kHi) != 0) saw_non_ascii = true;
            const uint64_t lt20 = (w - kOnes * 0x20u) & ~w & kHi;
            const uint64_t x7f = w ^ (kOnes * 0x7fu);
            const uint64_t eq7f = (x7f - kOnes) & ~x7f & kHi;
            if ((lt20 | eq7f) != 0) break;
            cur += 8;
        }
        while (cur < end && *cur != '\n' && *cur != '\r') {
            const auto b = static_cast<uint8_t>(*cur);
            if (b >= 0x80u) saw_non_ascii = true;
            else if ((b < 0x20u && b != '\t') || b == 0x7fu) return false;
            ++cur;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool skip_lines() noexcept {
        while (cur < end) {
            const char c = *cur;
            if (c == ' ' || c == '\t' || c == '\n') { ++cur; continue; }
            if (c == '#') { if (!comment()) return false; continue; }
            if (c == '\r') { if (!newline()) return true; continue; }
            return true;
        }
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool end_statement() noexcept {
        if (cur < end && *cur == '\n') { ++cur; return true; }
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
            if (static_cast<size_t>(end - cur) < digits ||
                !escape::detail::parse_fixed_hex(cur, digits, cp)) return false;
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

    [[nodiscard]] bool read_string_slow(
        core::StagingToken& tok, const char* first, char quote, bool multiline) {
        const char* chunk = first;
        std::string decoded;
        bool changed = false;
        constexpr uint64_t kOnes = 0x0101010101010101ULL;
        constexpr uint64_t kHi   = 0x8080808080808080ULL;
        const uint64_t qbytes = kOnes * static_cast<uint8_t>(quote);
        const bool basic = (quote == '"');
        auto has_zero = [](uint64_t w) noexcept { return (w - kOnes) & ~w & kHi; };

        while (cur < end) {
            if (multiline) {
                while (end - cur >= 8) {
                    const uint64_t w = flexser::detail::load_u64_le(cur);
                    if ((w & kHi) != 0) saw_non_ascii = true;
                    const uint64_t lt20 = (w - kOnes * 0x20u) & ~w & kHi;
                    const uint64_t ok_ws = has_zero(w ^ (kOnes * '\n')) | has_zero(w ^ (kOnes * '\t'));
                    uint64_t stop = (lt20 & ~ok_ws) | has_zero(w ^ qbytes) | has_zero(w ^ (kOnes * 0x7fu));
                    if (basic) stop |= has_zero(w ^ (kOnes * '\\'));
                    if (stop) {
                        cur += static_cast<size_t>(std::countr_zero(stop) >> 3);
                        break;
                    }
                    cur += 8;
                }
                if (cur >= end) break;
            }
            const char c = *cur;
            if (c == quote) {
                if (!multiline || (end - cur >= 3 && cur[1] == quote && cur[2] == quote)) {
                    size_t extra = 0;
                    if (multiline) {
                        while (extra < 2u && static_cast<size_t>(end - cur) > 3u + extra && cur[3u + extra] == quote)
                            ++extra;
                    }
                    const char* const content_end = cur + extra;
                    if (changed) {
                        decoded.append(chunk, static_cast<size_t>(content_end - chunk));
                        tok = core::StagingToken{arena.append(decoded), static_cast<uint32_t>(decoded.size()), true};
                    } else {
                        tok = core::StagingToken{
                            static_cast<uint32_t>(off_of(first)),
                            static_cast<uint32_t>(content_end - first),
                            false};
                    }
                    cur = content_end + (multiline ? 3 : 1);
                    return true;
                }
                ++cur;
                continue;
            }
            if (c == '\\' && basic) {
                decoded.append(chunk, static_cast<size_t>(cur - chunk));
                ++cur;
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

    [[nodiscard]] FLEXSER_AINLINE bool read_string(core::StagingToken& tok, bool allow_multiline) {
        const char quote = *cur++;
        const bool multiline = allow_multiline && (end - cur >= 2) && cur[0] == quote && cur[1] == quote;
        if (multiline) [[unlikely]] {
            cur += 2;
            newline();
        }
        const char* const first = cur;
        if (!multiline) [[likely]] {
            const bool basic = (quote == '"');
            constexpr uint64_t ones = 0x0101010101010101ULL;
            constexpr uint64_t high = 0x8080808080808080ULL;
            const uint64_t quote_bytes = ones * static_cast<uint8_t>(quote);
            auto has_zero = [](uint64_t word) noexcept { return (word - ones) & ~word & high; };
            for (; end - cur >= 8; cur += 8) {
                const uint64_t word = flexser::detail::load_u64_le(cur);
                if ((word & high) != 0) saw_non_ascii = true;
                const uint64_t control = (word - ones * 0x20u) & ~word & high;
                uint64_t stop = control | has_zero(word ^ quote_bytes) | has_zero(word ^ (ones * 0x7fu));
                if (basic) stop |= has_zero(word ^ (ones * '\\'));
                if (stop) {
                    cur += static_cast<size_t>(std::countr_zero(stop) >> 3);
                    break;
                }
            }
            for (; cur < end; ++cur) {
                const char c = *cur;
                if (c == quote) {
                    tok = core::StagingToken{
                        static_cast<uint32_t>(off_of(first)),
                        static_cast<uint32_t>(cur - first),
                        false};
                    ++cur;
                    return true;
                }
                if (c == '\\' && basic) break;
                if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii = true;
                else if (toml_forbidden_ctrl(c)) return false;
            }
            if (cur == end) return false;
        }
        return read_string_slow(tok, first, quote, multiline);
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_key(core::StagingToken& key, size_t& out_src_off) {
        if (cur == end) return false;
        out_src_off = src_off(cur);
        if (*cur == '"' || *cur == '\'') [[unlikely]] {
            if (*cur == '"' && cur + 1 < end) out_src_off = src_off(cur + 1);
            if (!read_string(key, false)) return false;
        } else {
            const char* const start = cur;
            while (cur < end && kBareKeyChars[static_cast<uint8_t>(*cur)]) ++cur;
            if (cur == start) return false;
            key = core::StagingToken{
                static_cast<uint32_t>(off_of(start)),
                static_cast<uint32_t>(cur - start),
                false};
        }
        spaces();
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_unquoted_scalar(core::StagingToken& tok, NodeKind& kind) noexcept {
        const char* const start = cur;
        if (start == end) return false;
        const char first = *start;
        const char* const digit = start + (first == '+' || first == '-');
        const char* digit_end = digit;
        while (digit_end < end && static_cast<uint8_t>(*digit_end - '0') <= 9u) ++digit_end;
        const auto digit_count = static_cast<size_t>(digit_end - digit);
        if (digit_count > 0u && digit_count <= 18u && (digit_count == 1u || *digit != '0') &&
            (digit_end == end || toml_value_delimiter(*digit_end))) [[likely]] {
            tok = core::StagingToken{
                static_cast<uint32_t>(off_of(start)),
                static_cast<uint32_t>(digit_end - start),
                false};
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
        tok = core::StagingToken{
            static_cast<uint32_t>(off_of(start)),
            static_cast<uint32_t>(cur - start),
            false};
        const std::string_view raw(start, static_cast<size_t>(cur - start));
        kind = (raw == "true" || raw == "false") ? NodeKind::Bool : classify_rfc3339_temporal(raw);
        if (kind == NodeKind::Null) kind = classify_radix_or_relaxed_number(raw);
        return kind != NodeKind::Null;
    }
};

template <TableState Requested>
[[nodiscard]] FLEXSER_AINLINE uint32_t open_state_table(core::CoreStagingTree& tree, uint32_t parent, core::StagingToken key) {
    constexpr NodeKind kind = (Requested == TableState::ArrayOfTables) ? NodeKind::Array : NodeKind::Object;
    auto probe = tree.probe_key(parent, key);
    if (!probe.child) {
        if (probe.slot == core::CoreStagingTree::kUnprobed) {
            return tree.append_child(parent, key, kind, static_cast<uint8_t>(Requested));
        }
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
    } else {
        if (cur_state == TableState::Implicit) {
            node.state = static_cast<uint8_t>(Requested);
            return probe.child;
        }
        return (Requested == TableState::Dotted && cur_state == Requested) ? probe.child : 0u;
    }
}

[[nodiscard]] FLEXSER_AINLINE bool mark_visited(core::CoreStagingTree& tree, uint32_t tid) noexcept {
    auto& n = tree.nodes()[tid];
    const bool first = (n.flags & kVisitedBySinkFlag) == 0u;
    n.flags |= kVisitedBySinkFlag;
    return first;
}

[[nodiscard]] FLEXSER_AINLINE std::string_view resolve_seg_view(
    const char* base, const StringArena& arena, const core::StagingToken& t) noexcept {
    return t.arena ? arena.view(t.offset, t.size) : std::string_view(base + t.offset, t.size);
}

} // namespace

DirectSession::DirectSession(
    std::string_view sv, size_t bom, bool validate_utf8, core::CoreStagingTree::Scratch& scratch)
    : base_(sv.data()),
      cur_(sv.data()),
      end_(sv.data() + sv.size()),
      safe_end_(sv.size() >= 64u ? (sv.data() + sv.size() - 64u) : sv.data()),
      bom_(bom),
      validate_utf8_(validate_utf8),
      scratch_(scratch),
      tree_(sv, arena_, scratch, NodeKind::Object, static_cast<uint8_t>(TableState::Header)) {}

DirectSession::~DirectSession() noexcept = default;

bool DirectSession::skip_lines(Error& err) noexcept {
    TomlLexCursor lx{base_, cur_, end_, bom_, arena_, saw_non_ascii_};
    if (!lx.skip_lines()) return fail_here(err, "invalid comment or bare CR in TOML");
    return true;
}

bool DirectSession::end_statement(Error& err) noexcept {
    TomlLexCursor lx{base_, cur_, end_, bom_, arena_, saw_non_ascii_};
    if (!lx.end_statement()) return fail_here(err, "expected newline or EOF after TOML statement");
    return true;
}

bool DirectSession::peek_two_bare_header(std::string_view& out_s0) const noexcept {
    if (cur_ >= safe_end_ || cur_[0] != '[' || cur_[1] == '[') return false;
    const char* p = cur_ + 1u;
    const char* const s0_start = p;
    while (p < safe_end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
    if (p == s0_start || *p != '.') return false;
    const char* const s0_end = p;
    ++p;
    const char* const s1_start = p;
    while (p < safe_end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
    if (p == s1_start || p[0] != ']' || p[1] != '\n') return false;
    const core::StagingToken k0{
        static_cast<uint32_t>(s0_start - base_),
        static_cast<uint32_t>(s0_end - s0_start),
        false};
    const auto pr = tree_.probe_key(0u, k0);
    if (pr.child != 0u) {
        const auto& n = tree_.nodes()[pr.child];
        const auto st = static_cast<TableState>(n.state);
        if (n.kind != NodeKind::Object || st == TableState::Inline || st == TableState::ArrayOfTables)
            return false;
    }
    out_s0 = std::string_view(s0_start, static_cast<size_t>(s0_end - s0_start));
    return true;
}

bool DirectSession::open_fast_map_parent(
    std::string_view s0, size_t src_off, uint32_t& out_s0_tid, bool& out_first_visit, Error& err) {
    const core::StagingToken k0{
        static_cast<uint32_t>(s0.data() - base_),
        static_cast<uint32_t>(s0.size()),
        false};
    const uint32_t tid = open_state_table<TableState::Implicit>(tree_, 0u, k0);
    if (!tid) {
        err = Error{ErrorCode::InvalidSyntax, src_off, "conflicting TOML table header"};
        return false;
    }
    out_s0_tid = tid;
    out_first_visit = mark_visited(tree_, tid);
    return true;
}

bool DirectSession::commit_fast_subtable(
    uint32_t s0_tid, std::string_view s1, const char* hdr_ptr, Error& err) {
    uint32_t dummy = 0;
    return commit_fast_subtable_id(s0_tid, s1, hdr_ptr, dummy, err);
}

bool DirectSession::commit_fast_subtable_id(
    uint32_t s0_tid, std::string_view s1, const char* hdr_ptr, uint32_t& out_tid, Error& err) {
    const bool in_src = (s1.data() >= base_ && s1.data() <= end_);
    const core::StagingToken k1 = in_src
        ? core::StagingToken{static_cast<uint32_t>(s1.data() - base_), static_cast<uint32_t>(s1.size()), false}
        : core::StagingToken{arena_.append(s1), static_cast<uint32_t>(s1.size()), true};
    const uint32_t tid = open_state_table<TableState::Header>(tree_, s0_tid, k1);
    if (!tid) {
        err = Error{ErrorCode::InvalidSyntax, bom_ + static_cast<size_t>(hdr_ptr - base_), "duplicate TOML table"};
        return false;
    }
    tree_.nodes()[tid].flags |= kVisitedBySinkFlag;
    out_tid = tid;
    return true;
}

void DirectSession::record_fast_aot_elem(uint32_t aot_tid) noexcept {
    const uint32_t elem = tree_.append_child(aot_tid, {}, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
    tree_.nodes()[elem].flags |= kVisitedBySinkFlag;
}

uint32_t DirectSession::alloc_inline_table_id() {
    core::StagingNode inl{};
    inl.kind = NodeKind::Object;
    inl.state = static_cast<uint8_t>(TableState::Inline);
    return tree_.nodes().push_back(inl);
}

bool DirectSession::read_and_resolve_header(
    PathStep* steps, size_t& out_nsteps, size_t max_steps,
    bool& out_is_aot, uint32_t& out_leaf_tid, Error& err) {
    TomlLexCursor lx{base_, cur_, end_, bom_, arena_, saw_non_ascii_};
    if (!lx.take('[')) return fail_here(err, "expected '[' at TOML table header");
    out_is_aot = lx.take('[');
    lx.spaces();

    std::array<core::StagingToken, 256> raw;
    std::array<size_t, 256> offs;
    const size_t cap = std::min<size_t>(max_steps, 256u);
    size_t n = 0;
    for (;;) {
        if (n >= cap) return fail_here(err, "TOML header depth exceeded", ErrorCode::DepthLimitExceeded);
        if (!lx.read_key(raw[n], offs[n])) return fail_here(err, "invalid TOML header key");
        ++n;
        if (!lx.take('.')) break;
        lx.spaces();
    }
    if (!lx.take(']') || (out_is_aot && !lx.take(']')) || !lx.end_statement()) {
        return fail_here(err, "malformed TOML table header");
    }

    uint32_t parent = 0u;
    for (size_t i = 0; i + 1u < n; ++i) {
        const KeySeg seg{resolve_seg_view(base_, arena_, raw[i]), raw[i].offset, raw[i].size, raw[i].arena, offs[i]};
        const auto pr = tree_.probe_key(parent, raw[i]);
        if (pr.child != 0u && static_cast<TableState>(tree_.nodes()[pr.child].state) == TableState::ArrayOfTables) {
            steps[i] = PathStep{seg, PathStepKind::TraverseLastElement, false, pr.child};
            parent = tree_.nodes()[pr.child].last;
            continue;
        }
        const uint32_t child = open_state_table<TableState::Implicit>(tree_, parent, raw[i]);
        if (!child) {
            err = Error{ErrorCode::InvalidSyntax, offs[i], "conflicting TOML intermediate table"};
            return false;
        }
        steps[i] = PathStep{seg, PathStepKind::TraverseObject, mark_visited(tree_, child), child};
        parent = child;
    }

    const size_t last = n - 1u;
    const KeySeg lseg{resolve_seg_view(base_, arena_, raw[last]), raw[last].offset, raw[last].size, raw[last].arena, offs[last]};
    if (out_is_aot) {
        const uint32_t aot_id = open_state_table<TableState::ArrayOfTables>(tree_, parent, raw[last]);
        if (!aot_id) {
            err = Error{ErrorCode::InvalidSyntax, offs[last], "conflicting TOML array of tables"};
            return false;
        }
        const bool first_aot = mark_visited(tree_, aot_id);
        const uint32_t elem_id = tree_.append_child(aot_id, {}, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
        tree_.nodes()[elem_id].flags |= kVisitedBySinkFlag;
        steps[last] = PathStep{lseg, PathStepKind::AppendAotElement, first_aot, aot_id};
        out_leaf_tid = elem_id;
    } else {
        const uint32_t hdr_id = open_state_table<TableState::Header>(tree_, parent, raw[last]);
        if (!hdr_id) {
            err = Error{ErrorCode::InvalidSyntax, offs[last], "duplicate or conflicting TOML table"};
            return false;
        }
        steps[last] = PathStep{lseg, PathStepKind::OpenHeaderObject, mark_visited(tree_, hdr_id), hdr_id};
        out_leaf_tid = hdr_id;
    }
    out_nsteps = n;
    return true;
}

int DirectSession::try_read_single_bare_lhs(
    uint32_t base_tid, KeySeg& out_leaf_key, Error& err) {
    const char* p = cur_;
    const char* const k0 = p;
    while (p < end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
    if (p == k0) return 0;
    const char* const ke = p;
    while (p < end_ && (*p == ' ' || *p == '\t')) ++p;
    if (p >= end_ || *p != '=') return 0;
    const auto koff = static_cast<uint32_t>(k0 - base_);
    const auto klen = static_cast<uint32_t>(ke - k0);
    const core::StagingToken ktok{koff, klen, false};
    const size_t src_off = bom_ + koff;
    const auto pr = tree_.probe_key(base_tid, ktok);
    if (pr.child != 0u) {
        err = Error{ErrorCode::InvalidSyntax, src_off, "duplicate TOML key"};
        return -1;
    }
    const uint32_t lid = tree_.link_raw(base_tid, ktok, NodeKind::Null, static_cast<uint8_t>(TableState::Value));
    tree_.register_indexed_child(base_tid, lid, pr.slot, pr.hash);
    cur_ = p + 1u;
    out_leaf_key = KeySeg{std::string_view(k0, klen), koff, klen, false, src_off};
    return 1;
}

bool DirectSession::read_and_resolve_lhs(
    uint32_t base_tid, PathStep* prefix_steps, size_t& out_nprefix,
    KeySeg& out_leaf_key, size_t max_steps, Error& err) {
    TomlLexCursor lx{base_, cur_, end_, bom_, arena_, saw_non_ascii_};
    std::array<core::StagingToken, 65> raw;
    std::array<size_t, 65> offs;
    const size_t cap = std::min<size_t>(max_steps, 64u);
    size_t n = 0;
    for (;;) {
        if (n > cap) return fail_here(err, "TOML dotted key depth exceeded", ErrorCode::DepthLimitExceeded);
        if (!lx.read_key(raw[n], offs[n])) return fail_here(err, "invalid TOML assignment key");
        ++n;
        if (!lx.take('.')) break;
        lx.spaces();
    }
    if (!lx.take('=')) return fail_here(err, "expected '=' in TOML assignment");

    uint32_t parent = base_tid;
    for (size_t i = 0; i + 1u < n; ++i) {
        const KeySeg seg{resolve_seg_view(base_, arena_, raw[i]), raw[i].offset, raw[i].size, raw[i].arena, offs[i]};
        const uint32_t child = open_state_table<TableState::Dotted>(tree_, parent, raw[i]);
        if (!child) {
            err = Error{ErrorCode::InvalidSyntax, offs[i], "conflicting TOML dotted table"};
            return false;
        }
        prefix_steps[i] = PathStep{seg, PathStepKind::TraverseObject, mark_visited(tree_, child), child};
        parent = child;
    }

    const size_t last = n - 1u;
    const auto pr = tree_.probe_key(parent, raw[last]);
    if (pr.child != 0u) {
        err = Error{ErrorCode::InvalidSyntax, offs[last], "duplicate TOML key"};
        return false;
    }
    const uint32_t lid = tree_.link_raw(parent, raw[last], NodeKind::Null, static_cast<uint8_t>(TableState::Value));
    tree_.register_indexed_child(parent, lid, pr.slot, pr.hash);
    out_nprefix = last;
    out_leaf_key = KeySeg{resolve_seg_view(base_, arena_, raw[last]), raw[last].offset, raw[last].size, raw[last].arena, offs[last]};
    return true;
}

bool DirectSession::read_scalar(ScalarTok& out, Error& err) {
    TomlLexCursor lx{base_, cur_, end_, bom_, arena_, saw_non_ascii_};
    lx.spaces();
    if (cur_ >= end_) return fail_here(err, "unexpected EOF in TOML scalar", ErrorCode::UnexpectedEof);
    const size_t val_off = lx.src_off(cur_);
    const char ch = *cur_;
    if (ch == '"' || ch == '\'') {
        const size_t str_off = (cur_ + 1 < end_) ? lx.src_off(cur_ + 1) : val_off;
        core::StagingToken tok{};
        if (!lx.read_string(tok, true)) {
            err = Error{ErrorCode::InvalidSyntax, val_off, "invalid or unclosed TOML string"};
            return false;
        }
        out.sv = resolve_seg_view(base_, arena_, tok);
        out.kind = NodeKind::String;
        out.in_arena = tok.arena;
        out.src_off = str_off;
        return true;
    }
    core::StagingToken tok{};
    NodeKind kind = NodeKind::Null;
    if (!lx.read_unquoted_scalar(tok, kind)) {
        err = Error{ErrorCode::InvalidSyntax, val_off, "invalid TOML scalar"};
        return false;
    }
    out.sv = std::string_view(base_ + tok.offset, tok.size);
    out.kind = kind;
    out.in_arena = false;
    out.src_off = val_off;
    if (kind == NodeKind::Bool) {
        out.bool_val = (out.sv[0] == 't');
    } else if (kind == NodeKind::Int) {
        const auto iv = num::parse_i64(out.sv);
        if (!iv) { err = Error{ErrorCode::InvalidSyntax, val_off, "TOML integer out of range"}; return false; }
        out.i64_val = *iv;
    } else if (kind == NodeKind::Float) {
        const auto dv = num::parse_f64(out.sv);
        if (!dv) { err = Error{ErrorCode::InvalidSyntax, val_off, "invalid TOML float"}; return false; }
        out.f64_val = *dv;
    }
    return true;
}

bool DirectSession::finalize(Error& err) noexcept {
    if (validate_utf8_ && saw_non_ascii_) [[unlikely]] {
        const std::string_view sv(base_, static_cast<size_t>(end_ - base_));
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            err = Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in TOML"};
            return false;
        }
    }
    return true;
}

namespace {

// Mid-stream TOML 1.0 staging resolver invoked ONLY from stmt_start when an already-closed
// table is referenced non-contiguously later in the document (zero rewind to byte 0).
class TomlStagingContinuation {
public:
    using Token = core::StagingToken;

    TomlStagingContinuation(
        const char* base, const char* start_cur, const char* end,
        core::CoreStagingTree& tree, uint32_t initial_table, bool& saw_non_ascii)
        : base_(base), cur_(start_cur), end_(end), tree_(tree),
          current_(initial_table), saw_non_ascii_(saw_non_ascii) {}

    [[nodiscard]] Result<void> finish_from_cursor(size_t bom) {
        TomlLexCursor lx{base_, cur_, end_, bom, tree_.arena(), saw_non_ascii_};
        for (;;) {
            if (!lx.skip_lines()) return err_at(bom);
            if (cur_ == end_) break;
            if (*cur_ == '[') {
                ++cur_;
                const bool is_aot = (cur_ < end_ && *cur_ == '[') ? (++cur_, true) : false;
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
        return Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(cur_ - base_),
                     "invalid TOML 1.0 syntax or table definition"};
    }

    [[nodiscard]] bool open_header(TomlLexCursor& lx, bool is_aot) {
        lx.spaces();
        Token key{};
        size_t dummy_off = 0;
        uint32_t parent = 0u;
        size_t depth = 1u;
        if (!lx.read_key(key, dummy_off)) return false;
        while (lx.take('.')) {
            if (++depth > 256u) return false;
            const uint32_t child = open_state_table<TableState::Implicit>(tree_, parent, key);
            if (!child) return false;
            lx.spaces();
            parent = child;
            if (!lx.read_key(key, dummy_off)) return false;
        }
        if (!lx.take(']') || (is_aot && !lx.take(']'))) return false;
        if (is_aot) {
            const uint32_t child = open_state_table<TableState::ArrayOfTables>(tree_, parent, key);
            if (!child) return false;
            current_ = tree_.append_child(child, {}, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
        } else {
            current_ = open_state_table<TableState::Header>(tree_, parent, key);
            if (!current_) return false;
        }
        return true;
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
        size_t dummy_off = 0;
        if (depth >= 256u || !lx.read_key(key, dummy_off)) return false;
        while (lx.take('.')) {
            if (++depth >= 256u) return false;
            const uint32_t child = open_state_table<TableState::Dotted>(tree_, parent, key);
            if (!child) return false;
            parent = child;
            lx.spaces();
            if (!lx.read_key(key, dummy_off)) return false;
        }
        if (!lx.take('=')) return false;
        const auto pr = tree_.probe_key(parent, key);
        if (pr.child != 0u) return false;
        return value(lx, parent, key, depth + 1u, pr.slot, pr.hash);
    }

    [[nodiscard]] bool value(
        TomlLexCursor& lx, uint32_t parent, Token key, size_t depth,
        size_t hint_slot = core::CoreStagingTree::kUnprobed, uint64_t hint_hash = 0) {
        if (depth > 256u) return false;
        lx.spaces();
        if (cur_ == end_) return false;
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
    bool& saw_non_ascii_;
};

// Single-pass DOM engine emitting directly to RawTapeEmitter + WireShapeCache,
// promoting mid-stream to CoreStagingTree ONLY if an already-popped table is reopened.
class TomlDomEngine {
public:
    TomlDomEngine(std::string_view sv, size_t bom, TapeBuilder& tb, core::CoreStagingTree::Scratch& scratch)
        : sv_(sv), base_(sv.data()), cur_(sv.data()), end_(sv.data() + sv.size()),
          safe_end_(sv.size() >= 64u ? (sv.data() + sv.size() - 64u) : sv.data()),
          bom_(bom), tb_(tb), emit_(tb, (sv.size() / 4u) + 32u), scratch_(scratch) {}

    [[nodiscard]] bool saw_non_ascii() const noexcept { return saw_non_ascii_; }

    [[nodiscard]] Result<void> run() {
        const uint32_t root_idx = emit_.emit_container(NodeKind::Object, 0u, 0u, 0u, false);
        record_tape_state(root_idx, TableState::Header);
        DomFrame* rf = stack_.push_uninit_checked(256u);
        rf->tape_idx = root_idx;
        rf->scope_id = ++next_scope_id_;
        rf->key_off = 0u;
        rf->key_len = 0u;
        rf->state = TableState::Header;
        rf->key_arena = false;
        rf->guard.init(rf->scope_id);

        Error err{};
        TomlLexCursor lx{base_, cur_, end_, bom_, tb_.arena(), saw_non_ascii_};
        for (;;) {
            if (!lx.skip_lines()) return make_err("invalid comment or bare CR in TOML");
            if (cur_ == end_) break;
            const char* const stmt_start = cur_;
            const size_t saved_arena_sz = tb_.arena().size();
            if (*cur_ == '[') {
                if (try_drain_fast_two_seg_sections()) {
                    continue;
                }
                if (try_fast_two_seg_header()) {
                    if (cur_ < safe_end_ && try_exec_or_learn_sec_shape(stack_.back().tape_idx)) {
                        continue;
                    }
                    continue;
                }
                const int hres = open_tape_header(lx, err);
                if (hres < 0) return err;
                if (hres == 1) {
                    return promote_and_continue(stmt_start, saved_arena_sz, 0u);
                }
                if (cur_ < safe_end_ && try_exec_or_learn_sec_shape(stack_.back().tape_idx)) {
                    continue;
                }
            } else {
                const uint32_t active_tape_idx = stack_[header_depth_ - 1u].tape_idx;
                const int ares = parse_tape_assignment(lx, header_depth_ - 1u, 0u, err);
                if (ares < 0) return err;
                if (ares == 1) {
                    return promote_and_continue(stmt_start, saved_arena_sz, active_tape_idx);
                }
                if (!lx.end_statement()) return make_err("expected newline after TOML assignment");
            }
        }
        close_stack_down_to(0u);
        emit_.finish();
        return {};
    }

private:
    struct DomFrame {
        uint32_t tape_idx = 0;
        uint32_t scope_id = 0;
        uint32_t key_off = 0;
        uint32_t key_len = 0;
        TableState state = TableState::Header;
        bool key_arena = false;
        core::ScopeKeyGuard guard{};
    };

    [[nodiscard]] Error make_err(const char* msg, ErrorCode c = ErrorCode::InvalidSyntax) const noexcept {
        return Error{c, bom_ + static_cast<size_t>(cur_ - base_), msg};
    }

    void record_tape_state(uint32_t tape_idx, TableState st) {
        if (tape_idx >= tape_states_.size()) {
            const size_t old_sz = tape_states_.size();
            const size_t new_sz = static_cast<size_t>(tape_idx) + 256u;
            tape_states_.reserve(new_sz);
            tape_states_.set_size(new_sz);
            std::memset(tape_states_.data() + old_sz, 0, new_sz - old_sz);
        }
        tape_states_[tape_idx] = static_cast<uint8_t>(st);
    }

    void close_stack_down_to(size_t target_size) noexcept {
        while (stack_.size() > target_size) {
            emit_.close_container(stack_.back().tape_idx);
            (void)stack_.pop();
        }
    }

    [[nodiscard]] std::string_view frame_key_sv(const DomFrame& f) const noexcept {
        return f.key_arena ? tb_.arena().view(f.key_off, f.key_len)
                           : std::string_view(base_ + f.key_off, f.key_len);
    }

    [[nodiscard]] bool check_and_insert_guard(
        DomFrame& parent, const core::StagingToken& ktok, std::string_view ksv) {
        const char* kptr = ktok.arena ? (tb_.arena().base() + ktok.offset) : (base_ + ktok.offset);
        const char* kend = ktok.arena ? (tb_.arena().base() + tb_.arena().size()) : end_;
        const auto res = parent.guard.insert_unique(
            kptr, ktok.size, kend, scratch_.fast_dedup, dedup_init_, sv_.size());
        if (res == core::KeyCheckResult::DuplicateExact) return false;
        if (res == core::KeyCheckResult::PossibleLongDuplicate) {
            if (emit_.has_open_child_key(parent.tape_idx, ksv, base_)) return false;
        }
        return true;
    }

    [[nodiscard]] bool guard_might_contain(const DomFrame& parent, const core::StagingToken& ktok, std::string_view ksv) const noexcept {
        const char* kptr = ktok.arena ? (tb_.arena().base() + ktok.offset) : (base_ + ktok.offset);
        const char* kend = ktok.arena ? (tb_.arena().base() + tb_.arena().size()) : end_;
        if (!parent.guard.contains(kptr, ktok.size, kend, scratch_.fast_dedup)) return false;
        return (ktok.size <= 8u) || emit_.has_open_child_key(parent.tape_idx, ksv, base_);
    }

    // Fast 8-byte prefix match for repeated 2-segment headers `[prefix.key]\n`
    [[nodiscard]] FLEXSER_AINLINE bool try_fast_two_seg_header() {
        if (!fast_hdr_len_ || cur_ >= safe_end_) return false;
        if ((flexser::detail::load_u64_le(cur_) & fast_hdr_mask_) != fast_hdr_word_) return false;
        if (stack_.size() < 2u || stack_[1].tape_idx != fast_hdr_s0_tape_) {
            fast_hdr_len_ = 0u;
            return false;
        }
        const char* p = cur_ + fast_hdr_len_;
        const char* const k1_start = p;
        while (p < safe_end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
        if (p == k1_start || p[0] != ']' || p[1] != '\n') return false;
        const auto k1_off = static_cast<uint32_t>(k1_start - base_);
        const auto k1_len = static_cast<uint32_t>(p - k1_start);
        const core::StagingToken k1_tok{k1_off, k1_len, false};
        const std::string_view k1_sv(k1_start, k1_len);

        close_stack_down_to(2u);
        if (!check_and_insert_guard(stack_[1], k1_tok, k1_sv)) return false;

        const uint32_t c_idx = emit_.emit_container(NodeKind::Object, stack_[1].tape_idx, k1_off, k1_len, false);
        DomFrame* cf = stack_.push_uninit_checked(256u);
        cf->tape_idx = c_idx;
        cf->scope_id = ++next_scope_id_;
        cf->key_off = k1_off;
        cf->key_len = k1_len;
        cf->state = TableState::Header;
        cf->key_arena = false;
        cf->guard.init(cf->scope_id);
        header_depth_ = 3u;
        cur_ = p + 2u;
        return true;
    }

    // Fused multi-section drainer once `sec_shape_` is learned: drains consecutive `[s0.k1]\nf0 = v0\n...`
    // sections directly to `TapeNode* out_p` without pushing/popping DomFrame or touching `tape_states_`.
    [[nodiscard]] FLEXSER_AINLINE bool try_drain_fast_two_seg_sections() {
        if (!fast_hdr_len_ || !sec_shape_.sealed || !sec_shape_.can_fast_exec || cur_ >= safe_end_) return false;
        if (stack_.size() < 2u || stack_[1].tape_idx != fast_hdr_s0_tape_) {
            fast_hdr_len_ = 0u;
            return false;
        }
        const uint8_t n = sec_shape_.count;
        const size_t stride = static_cast<size_t>(n) + 1u;
        const uint32_t s0_tape = fast_hdr_s0_tape_;
        TapeNode* out_p = emit_.out;
        const char* p_sec = cur_;
        bool any = false;

        while (p_sec < safe_end_ && ((flexser::detail::load_u64_le(p_sec) & fast_hdr_mask_) == fast_hdr_word_)) {
            const char* p = p_sec + fast_hdr_len_;
            const char* const k1_start = p;
            while (p < safe_end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
            if (p == k1_start || p >= safe_end_ || p[0] != ']' || p[1] != '\n') break;
            const auto k1_off = static_cast<uint32_t>(k1_start - base_);
            const auto k1_len = static_cast<uint32_t>(p - k1_start);
            if (k1_len > TapeNode::kMaxFastKey) break;

            if (static_cast<size_t>(emit_.cap_end - out_p) < stride) [[unlikely]] {
                emit_.out = out_p;
                emit_.ensure_extra(stride);
                out_p = emit_.out;
            }
            const auto c_idx = static_cast<uint32_t>(out_p - emit_.tape_base);
            out_p[0] = TapeNode::make_container(
                NodeKind::Object, s0_tape, k1_off, k1_len, static_cast<uint32_t>(c_idx + stride), false);

            const char* q = p + 2u;
            bool sec_ok = true;
            for (uint8_t i = 0; i < n; ++i) {
                const auto& fp = sec_shape_.fields[i];
                if (q >= safe_end_ || !core::match_wire_prefix(q, fp)) { sec_ok = false; break; }
                const auto koff = static_cast<uint32_t>((q + fp.key_rel) - base_);
                q += fp.wire_len;
                NodeKind nk = fp.kind_hint;
                uint32_t vl = 0u;
                bool bv = false;
                uint32_t vo = static_cast<uint32_t>(q - base_);
                if (nk == NodeKind::String) {
                    const char qc = *q;
                    if (qc != '"' && qc != '\'') { sec_ok = false; break; }
                    ++q;
                    vo = static_cast<uint32_t>(q - base_);
                    const bool ok = (qc == '"')
                        ? core::scan_clean_quoted_swar<'"'>(q, vl, saw_non_ascii_)
                        : core::scan_clean_quoted_swar<'\''>(q, vl, saw_non_ascii_);
                    if (!ok || *q != '\n') { sec_ok = false; break; }
                } else if (nk == NodeKind::Int) {
                    if (!core::scan_int_span_swar<core::kStrictLfStopLut>(q, vl)) {
                        if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vl, nk)) { sec_ok = false; break; }
                    }
                } else if (nk == NodeKind::Float) {
                    if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vl, nk)) { sec_ok = false; break; }
                } else if (nk == NodeKind::Bool) {
                    const uint64_t w = flexser::detail::load_u64_le(q);
                    if ((w & 0xFFFFFFFFFFULL) == 0x0A65757274ULL) { vl = 4u; bv = true; q += 4u; }
                    else if ((w & 0xFFFFFFFFFFFFULL) == 0x0A65736C6166ULL) { vl = 5u; bv = false; q += 5u; }
                    else { sec_ok = false; break; }
                } else {
                    sec_ok = false; break;
                }
                out_p[1u + i] = TapeNode::make_fast_leaf(nk, c_idx, koff, fp.key_len, vo, vl, bv, false, false);
            }
            if (!sec_ok || *q != '\n') break;
            const char* qn = q + 1u;
            while (qn < end_ && *qn == '\n') ++qn;
            if (qn < end_ && *qn != '[') break;

            if (!any) {
                emit_.out = out_p;
                close_stack_down_to(2u);
                header_depth_ = 2u;
                out_p = emit_.out;
            }
            const core::StagingToken k1_tok{k1_off, k1_len, false};
            if (!check_and_insert_guard(stack_[1], k1_tok, std::string_view(k1_start, k1_len))) break;

            out_p += stride;
            p_sec = qn;
            any = true;
        }
        if (any) {
            emit_.out = out_p;
            cur_ = p_sec;
        }
        return any;
    }

    // WireShapeCache section-body drainer & learner (0 per-field hash probes on hit!)
    [[nodiscard]] FLEXSER_AINLINE bool try_exec_or_learn_sec_shape(uint32_t sec_tape_idx) {
        if (sec_shape_.sealed) {
            if (!sec_shape_.can_fast_exec) return false;
            const uint8_t n = sec_shape_.count;
            const char* q = cur_;
            uint32_t voffs[8];
            uint32_t vlens[8];
            NodeKind nkinds[8];
            bool bvals[8];
            for (uint8_t i = 0; i < n; ++i) {
                const auto& fp = sec_shape_.fields[i];
                if (q >= safe_end_ || !core::match_wire_prefix(q, fp)) return false;
                q += fp.wire_len;
                NodeKind nk = fp.kind_hint;
                uint32_t vl = 0u;
                bool bv = false;
                uint32_t vo = 0u;
                if (nk == NodeKind::String) {
                    const char qc = *q;
                    if (qc != '"' && qc != '\'') return false;
                    ++q;
                    vo = static_cast<uint32_t>(q - base_);
                    const bool ok = (qc == '"')
                        ? core::scan_clean_quoted_swar<'"'>(q, vl, saw_non_ascii_)
                        : core::scan_clean_quoted_swar<'\''>(q, vl, saw_non_ascii_);
                    if (!ok || (q < end_ && *q != '\n')) return false;
                } else if (nk == NodeKind::Int) {
                    vo = static_cast<uint32_t>(q - base_);
                    if (!core::scan_int_span_swar<core::kStrictLfStopLut>(q, vl)) {
                        if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vl, nk)) return false;
                    }
                } else if (nk == NodeKind::Float) {
                    vo = static_cast<uint32_t>(q - base_);
                    if (!core::scan_float_span_swar<core::kStrictLfStopLut>(q, vl, nk)) return false;
                } else if (nk == NodeKind::Bool) {
                    vo = static_cast<uint32_t>(q - base_);
                    const uint64_t w = flexser::detail::load_u64_le(q);
                    if ((w & 0xFFFFFFFFFFULL) == 0x0A65757274ULL) { vl = 4u; bv = true; q += 4u; }
                    else if ((w & 0xFFFFFFFFFFFFULL) == 0x0A65736C6166ULL) { vl = 5u; bv = false; q += 5u; }
                    else return false;
                } else {
                    return false;
                }
                voffs[i] = vo; vlens[i] = vl; nkinds[i] = nk; bvals[i] = bv;
            }
            if (q < end_ && *q != '\n') return false;
            const char* qn = (q < end_) ? (q + 1u) : q;
            while (qn < end_ && *qn == '\n') ++qn;
            if (qn < end_ && *qn != '[') return false;

            emit_.ensure_extra(n);
            TapeNode* out_p = emit_.out;
            const char* p_line = cur_;
            for (uint8_t i = 0; i < n; ++i) {
                const auto& fp = sec_shape_.fields[i];
                const auto koff = static_cast<uint32_t>((p_line + fp.key_rel) - base_);
                emit_.emit_leaf_to(out_p, nkinds[i], sec_tape_idx, koff, fp.key_len, false,
                                   voffs[i], vlens[i], false, bvals[i]);
                p_line = base_ + voffs[i] + vlens[i] + (nkinds[i] == NodeKind::String ? 1u : 0u);
            }
            emit_.out = out_p;
            cur_ = qn;
            return true;
        }
        return try_learn_sec_shape(sec_tape_idx);
    }

    [[nodiscard]] bool try_learn_sec_shape(uint32_t sec_tape_idx) {
        const char* p = cur_;
        if (p >= safe_end_ || !kBareKeyChars[static_cast<uint8_t>(*p)]) return false;
        core::ScopeKeyGuard local_guard{};
        local_guard.init(99999999u);
        const char* pfx[8];
        uint8_t wl[8], kr[8];
        uint32_t ko[8], kl[8], vo[8], vl[8];
        NodeKind nk[8];
        bool bv[8];
        uint8_t cnt = 0u;

        while (cnt < 8u && p < safe_end_) {
            const uint8_t idx = cnt;
            const char* const prefix_p = p;
            uint8_t krel = 0u;
            if (idx > 0u) {
                if (*p != '\n') return false;
                ++p;
                krel = 1u;
                if (p >= safe_end_ || *p == '[' || *p == '\n') break;
            }
            const char* const k0 = p;
            while (p < safe_end_ && kBareKeyChars[static_cast<uint8_t>(*p)]) ++p;
            const auto klen = static_cast<size_t>(p - k0);
            if (klen == 0u || klen > 24u) return false;
            if (local_guard.insert_unique(k0, klen, end_, scratch_.fast_dedup, dedup_init_, sv_.size()) !=
                core::KeyCheckResult::Unique) return false;
            while (p < safe_end_ && *p == ' ') ++p;
            if (*p != '=') return false;
            ++p;
            while (p < safe_end_ && *p == ' ') ++p;
            const auto wlen = static_cast<size_t>(p - prefix_p);
            if (wlen > 32u || p >= safe_end_) return false;

            NodeKind kind = NodeKind::Null;
            uint32_t v_off = 0u, v_len = 0u;
            bool b_val = false;
            if (*p == '"' || *p == '\'') {
                const char qc = *p++;
                v_off = static_cast<uint32_t>(p - base_);
                const bool ok = (qc == '"')
                    ? core::scan_clean_quoted_swar<'"'>(p, v_len, saw_non_ascii_)
                    : core::scan_clean_quoted_swar<'\''>(p, v_len, saw_non_ascii_);
                if (!ok || *p != '\n') return false;
                kind = NodeKind::String;
            } else if ((*p == 't' || *p == 'f')) {
                v_off = static_cast<uint32_t>(p - base_);
                const uint64_t w = flexser::detail::load_u64_le(p);
                if ((w & 0xFFFFFFFFFFULL) == 0x0A65757274ULL) { v_len = 4u; b_val = true; p += 4u; kind = NodeKind::Bool; }
                else if ((w & 0xFFFFFFFFFFFFULL) == 0x0A65736C6166ULL) { v_len = 5u; b_val = false; p += 5u; kind = NodeKind::Bool; }
                else return false;
            } else {
                v_off = static_cast<uint32_t>(p - base_);
                if (!core::scan_num_span_swar<core::kStrictLfStopLut>(p, v_len, kind)) return false;
            }

            pfx[idx] = prefix_p;
            wl[idx] = static_cast<uint8_t>(wlen);
            kr[idx] = krel;
            ko[idx] = static_cast<uint32_t>(k0 - base_);
            kl[idx] = static_cast<uint32_t>(klen);
            vo[idx] = v_off; vl[idx] = v_len; nk[idx] = kind; bv[idx] = b_val;
            ++cnt;

            if (*p != '\n') return false;
            const char* qn = p + 1u;
            while (qn < end_ && *qn == '\n') ++qn;
            if (qn == end_ || *qn == '[') {
                for (uint8_t i = 0; i < cnt; ++i) {
                    core::record_wire_prefix(pfx[i], wl[i], kr[i], static_cast<uint8_t>(kl[i]), sec_shape_.fields[i]);
                    sec_shape_.fields[i].kind_hint = nk[i];
                }
                sec_shape_.count = cnt;
                sec_shape_.sealed = true;
                sec_shape_.all_scalars = true;
                sec_shape_.can_fast_exec = (cnt > 0u);
                emit_.ensure_extra(cnt);
                TapeNode* out_p = emit_.out;
                for (uint8_t i = 0; i < cnt; ++i) {
                    emit_.emit_leaf_to(out_p, nk[i], sec_tape_idx, ko[i], kl[i], false, vo[i], vl[i], false, bv[i]);
                }
                emit_.out = out_p;
                cur_ = qn;
                return true;
            }
        }
        return false;
    }

    // Returns 0 = ok on tape, 1 = needs staging promotion, -1 = hard syntax error
    [[nodiscard]] int open_tape_header(TomlLexCursor& lx, Error& err) {
        const char* const hdr_open = cur_;
        (void)lx.take('[');
        const bool is_aot = lx.take('[');
        lx.spaces();

        std::array<core::StagingToken, 256> raw;
        size_t n = 0;
        size_t dummy_off = 0;
        const char* after_first_dot = nullptr;
        for (;;) {
            if (n >= 256u) { err = make_err("TOML header depth exceeded", ErrorCode::DepthLimitExceeded); return -1; }
            if (!lx.read_key(raw[n], dummy_off)) { err = make_err("invalid TOML header key"); return -1; }
            ++n;
            if (!lx.take('.')) break;
            lx.spaces();
            if (n == 1u) after_first_dot = cur_;
        }
        if (!lx.take(']') || (is_aot && !lx.take(']')) || !lx.end_statement()) {
            err = make_err("malformed TOML table header");
            return -1;
        }

        // Match prefix against open stack_ frames (sp starts at 1, below root stack_[0])
        size_t sp = 1u;
        for (size_t i = 0; i + 1u < n; ++i) {
            const std::string_view ksv = resolve_seg_view(base_, tb_.arena(), raw[i]);
            if (sp < stack_.size() && flexser::detail::fast_eq(frame_key_sv(stack_[sp]), ksv)) {
                const TableState st = stack_[sp].state;
                if (st == TableState::ArrayOfTables) {
                    if (sp + 1u >= stack_.size()) return 1;
                    sp += 2u;
                    continue;
                }
                if (st == TableState::Inline || st == TableState::Value) {
                    err = make_err("cannot extend inline table or scalar");
                    return -1;
                }
                ++sp;
                continue;
            }
            close_stack_down_to(sp);
            if (guard_might_contain(stack_[sp - 1u], raw[i], ksv)) return 1;
            if (!check_and_insert_guard(stack_[sp - 1u], raw[i], ksv)) return 1;
            const uint32_t c_idx = emit_.emit_container(
                NodeKind::Object, stack_[sp - 1u].tape_idx, raw[i].offset, raw[i].size, raw[i].arena);
            record_tape_state(c_idx, TableState::Implicit);
            DomFrame* cf = stack_.push_uninit_checked(256u);
            cf->tape_idx = c_idx;
            cf->scope_id = ++next_scope_id_;
            cf->key_off = raw[i].offset;
            cf->key_len = raw[i].size;
            cf->state = TableState::Implicit;
            cf->key_arena = raw[i].arena;
            cf->guard.init(cf->scope_id);
            if (i == 0u && n == 2u && !is_aot && !raw[0].arena && after_first_dot &&
                static_cast<size_t>(after_first_dot - hdr_open) <= 8u && fast_hdr_len_ == 0u) {
                const auto plen = static_cast<size_t>(after_first_dot - hdr_open);
                fast_hdr_word_ = flexser::detail::pack_first8(hdr_open, plen);
                fast_hdr_mask_ = (plen == 8u) ? ~uint64_t{0} : ((uint64_t{1} << (plen * 8u)) - 1ULL);
                fast_hdr_s0_tape_ = c_idx;
                fast_hdr_len_ = static_cast<uint8_t>(plen);
            }
            ++sp;
        }

        const core::StagingToken& ltok = raw[n - 1u];
        const std::string_view lsv = resolve_seg_view(base_, tb_.arena(), ltok);
        if (sp < stack_.size() && flexser::detail::fast_eq(frame_key_sv(stack_[sp]), lsv)) {
            if (is_aot) {
                if (stack_[sp].state != TableState::ArrayOfTables) {
                    err = make_err("conflicting TOML array of tables");
                    return -1;
                }
                close_stack_down_to(sp + 1u);
                const uint32_t elem_idx = emit_.emit_container(NodeKind::Object, stack_[sp].tape_idx, 0u, 0u, false);
                record_tape_state(elem_idx, TableState::Header);
                DomFrame* ef = stack_.push_uninit_checked(256u);
                ef->tape_idx = elem_idx;
                ef->scope_id = ++next_scope_id_;
                ef->key_off = 0u; ef->key_len = 0u;
                ef->state = TableState::Header; ef->key_arena = false;
                ef->guard.init(ef->scope_id);
                header_depth_ = static_cast<uint32_t>(stack_.size());
                return 0;
            }
            if (stack_[sp].state != TableState::Implicit) {
                err = make_err("duplicate or conflicting TOML table");
                return -1;
            }
            close_stack_down_to(sp + 1u);
            stack_[sp].state = TableState::Header;
            record_tape_state(stack_[sp].tape_idx, TableState::Header);
            header_depth_ = static_cast<uint32_t>(stack_.size());
            return 0;
        }

        close_stack_down_to(sp);
        if (guard_might_contain(stack_[sp - 1u], ltok, lsv)) return 1;
        if (!check_and_insert_guard(stack_[sp - 1u], ltok, lsv)) return 1;

        if (is_aot) {
            const uint32_t aot_idx = emit_.emit_container(
                NodeKind::Array, stack_[sp - 1u].tape_idx, ltok.offset, ltok.size, ltok.arena);
            record_tape_state(aot_idx, TableState::ArrayOfTables);
            DomFrame* af = stack_.push_uninit_checked(256u);
            af->tape_idx = aot_idx; af->scope_id = ++next_scope_id_;
            af->key_off = ltok.offset; af->key_len = ltok.size;
            af->state = TableState::ArrayOfTables; af->key_arena = ltok.arena;
            af->guard.init(af->scope_id);

            const uint32_t elem_idx = emit_.emit_container(NodeKind::Object, aot_idx, 0u, 0u, false);
            record_tape_state(elem_idx, TableState::Header);
            DomFrame* ef = stack_.push_uninit_checked(256u);
            ef->tape_idx = elem_idx; ef->scope_id = ++next_scope_id_;
            ef->key_off = 0u; ef->key_len = 0u;
            ef->state = TableState::Header; ef->key_arena = false;
            ef->guard.init(ef->scope_id);
        } else {
            const uint32_t hdr_idx = emit_.emit_container(
                NodeKind::Object, stack_[sp - 1u].tape_idx, ltok.offset, ltok.size, ltok.arena);
            record_tape_state(hdr_idx, TableState::Header);
            DomFrame* hf = stack_.push_uninit_checked(256u);
            hf->tape_idx = hdr_idx; hf->scope_id = ++next_scope_id_;
            hf->key_off = ltok.offset; hf->key_len = ltok.size;
            hf->state = TableState::Header; hf->key_arena = ltok.arena;
            hf->guard.init(hf->scope_id);
        }
        header_depth_ = static_cast<uint32_t>(stack_.size());
        return 0;
    }

    // Returns 0 = ok on tape, 1 = needs staging promotion, -1 = hard syntax error
    [[nodiscard]] int parse_tape_assignment(TomlLexCursor& lx, uint32_t base_sp, size_t depth, Error& err) {
        const char* p_fast = cur_;
        while (p_fast < end_ && kBareKeyChars[static_cast<uint8_t>(*p_fast)]) ++p_fast;
        if (p_fast > cur_) [[likely]] {
            const char* const ke = p_fast;
            while (p_fast < end_ && (*p_fast == ' ' || *p_fast == '\t')) ++p_fast;
            if (p_fast < end_ && *p_fast == '=') [[likely]] {
                const core::StagingToken ltok{
                    static_cast<uint32_t>(cur_ - base_),
                    static_cast<uint32_t>(ke - cur_),
                    false};
                const std::string_view lsv(cur_, ltok.size);
                cur_ = p_fast + 1u;
                close_stack_down_to(static_cast<size_t>(base_sp) + 1u);
                if (!check_and_insert_guard(stack_[base_sp], ltok, lsv)) {
                    err = make_err("duplicate TOML key");
                    return -1;
                }
                return parse_tape_value(lx, stack_[base_sp].tape_idx, ltok, depth + 1u, err);
            }
        }
        std::array<core::StagingToken, 65> raw;
        size_t n = 0;
        size_t dummy_off = 0;
        for (;;) {
            if (depth + n >= 256u || n > 64u) {
                err = make_err("TOML dotted key depth exceeded", ErrorCode::DepthLimitExceeded);
                return -1;
            }
            if (!lx.read_key(raw[n], dummy_off)) { err = make_err("invalid TOML key"); return -1; }
            ++n;
            if (!lx.take('.')) break;
            lx.spaces();
        }
        if (!lx.take('=')) { err = make_err("expected '=' in TOML assignment"); return -1; }

        size_t sp = static_cast<size_t>(base_sp) + 1u;
        for (size_t i = 0; i + 1u < n; ++i) {
            const std::string_view ksv = resolve_seg_view(base_, tb_.arena(), raw[i]);
            if (sp < stack_.size() && flexser::detail::fast_eq(frame_key_sv(stack_[sp]), ksv)) {
                if (stack_[sp].state != TableState::Dotted && stack_[sp].state != TableState::Implicit) {
                    err = make_err("conflicting TOML dotted table");
                    return -1;
                }
                stack_[sp].state = TableState::Dotted;
                record_tape_state(stack_[sp].tape_idx, TableState::Dotted);
                ++sp;
                continue;
            }
            close_stack_down_to(sp);
            if (guard_might_contain(stack_[sp - 1u], raw[i], ksv)) return 1;
            (void)check_and_insert_guard(stack_[sp - 1u], raw[i], ksv);
            const uint32_t d_idx = emit_.emit_container(
                NodeKind::Object, stack_[sp - 1u].tape_idx, raw[i].offset, raw[i].size, raw[i].arena);
            record_tape_state(d_idx, TableState::Dotted);
            DomFrame* df = stack_.push_uninit_checked(256u);
            df->tape_idx = d_idx; df->scope_id = ++next_scope_id_;
            df->key_off = raw[i].offset; df->key_len = raw[i].size;
            df->state = TableState::Dotted; df->key_arena = raw[i].arena;
            df->guard.init(df->scope_id);
            ++sp;
        }

        close_stack_down_to(sp);
        const core::StagingToken& ltok = raw[n - 1u];
        const std::string_view lsv = resolve_seg_view(base_, tb_.arena(), ltok);
        if (!check_and_insert_guard(stack_[sp - 1u], ltok, lsv)) {
            err = make_err("duplicate TOML key");
            return -1;
        }
        return parse_tape_value(lx, stack_[sp - 1u].tape_idx, ltok, depth + n, err);
    }

    [[nodiscard]] int parse_tape_value(
        TomlLexCursor& lx, uint32_t parent_tape_idx,
        const core::StagingToken& ktok, size_t depth, Error& err) {
        if (depth > 256u) {
            err = make_err("TOML nesting depth exceeded", ErrorCode::DepthLimitExceeded);
            return -1;
        }
        lx.spaces();
        if (cur_ == end_) {
            err = make_err("unexpected EOF in TOML value", ErrorCode::UnexpectedEof);
            return -1;
        }
        const char ch = *cur_;
        if (ch == '"' || ch == '\'') {
            core::StagingToken vtok{};
            if (!lx.read_string(vtok, true)) {
                err = make_err("invalid or unclosed TOML string");
                return -1;
            }
            (void)emit_.emit_leaf(
                NodeKind::String, parent_tape_idx,
                ktok.offset, ktok.size, ktok.arena,
                vtok.offset, vtok.size, vtok.arena, false);
            return 0;
        }
        if (ch == '[') {
            ++cur_;
            const uint32_t arr_idx = emit_.emit_container(
                NodeKind::Array, parent_tape_idx, ktok.offset, ktok.size, ktok.arena);
            if (!lx.skip_lines()) { err = make_err("invalid comment in TOML array"); return -1; }
            while (!lx.take(']')) {
                const int r = parse_tape_value(lx, arr_idx, {}, depth + 1u, err);
                if (r != 0) return r;
                if (!lx.skip_lines()) { err = make_err("invalid comment in TOML array"); return -1; }
                if (lx.take(']')) break;
                if (!lx.take(',') || !lx.skip_lines()) {
                    err = make_err("expected ',' or ']' in TOML array");
                    return -1;
                }
            }
            emit_.close_container(arr_idx);
            return 0;
        }
        if (ch == '{') {
            ++cur_;
            const uint32_t inl_idx = emit_.emit_container(
                NodeKind::Object, parent_tape_idx, ktok.offset, ktok.size, ktok.arena);
            record_tape_state(inl_idx, TableState::Inline);
            const size_t saved_sp = stack_.size();
            DomFrame* inf = stack_.push_uninit_checked(256u);
            inf->tape_idx = inl_idx; inf->scope_id = ++next_scope_id_;
            inf->key_off = ktok.offset; inf->key_len = ktok.size;
            inf->state = TableState::Inline; inf->key_arena = ktok.arena;
            inf->guard.init(inf->scope_id);

            lx.spaces();
            if (!lx.take('}')) {
                for (;;) {
                    const int r = parse_tape_assignment(lx, static_cast<uint32_t>(saved_sp), depth + 1u, err);
                    if (r != 0) return r;
                    lx.spaces();
                    if (lx.take('}')) break;
                    if (!lx.take(',')) {
                        err = make_err("expected ',' or '}' in TOML inline table");
                        return -1;
                    }
                    lx.spaces();
                }
            }
            close_stack_down_to(saved_sp);
            return 0;
        }

        core::StagingToken vtok{};
        NodeKind kind = NodeKind::Null;
        if (!lx.read_unquoted_scalar(vtok, kind)) {
            err = make_err("invalid TOML scalar");
            return -1;
        }
        const bool btrue = (kind == NodeKind::Bool) && vtok.size > 0u && base_[vtok.offset] == 't';
        (void)emit_.emit_leaf(
            kind, parent_tape_idx,
            ktok.offset, ktok.size, ktok.arena,
            vtok.offset, vtok.size, false, btrue);
        return 0;
    }

    [[nodiscard]] Result<void> promote_and_continue(
        const char* stmt_start, size_t saved_arena_sz, uint32_t active_tape_idx) {
        tb_.arena().commit_used(0u, saved_arena_sz);
        close_stack_down_to(0u);

        const uint32_t total_tape = emit_.cur_idx();
        core::CoreStagingTree tree(sv_, tb_.arena(), scratch_, NodeKind::Object, static_cast<uint8_t>(TableState::Header));
        PodBuffer<uint32_t> tape_to_staging;
        emit_.promote_to_staging(tree, 1u, tape_to_staging);

        for (uint32_t idx = 2u; idx < total_tape; ++idx) {
            const uint32_t sid = tape_to_staging[idx];
            if (sid == 0u) continue;
            const uint8_t st = (idx < tape_states_.size()) ? tape_states_[idx] : 0u;
            if (st != 0u) {
                tree.nodes()[sid].state = st;
            } else if (emit_.tape_base[idx].kind() == NodeKind::Object) {
                tree.nodes()[sid].state = static_cast<uint8_t>(TableState::Header);
            }
        }
        const uint32_t init_sid = (active_tape_idx > 1u && active_tape_idx < total_tape)
            ? tape_to_staging[active_tape_idx]
            : 0u;

        TomlStagingContinuation cont(base_, stmt_start, end_, tree, init_sid, saw_non_ascii_);
        if (auto res = cont.finish_from_cursor(bom_); !res) return res;
        tree.emit_tape(tb_, 0u);
        return {};
    }

    std::string_view sv_;
    const char* base_ = nullptr;
    const char* cur_ = nullptr;
    const char* end_ = nullptr;
    const char* safe_end_ = nullptr;
    size_t bom_ = 0;
    TapeBuilder& tb_;
    core::RawTapeEmitter emit_;
    core::CoreStagingTree::Scratch& scratch_;
    flexser::detail::SmallStack<DomFrame, 64> stack_{};
    PodBuffer<uint8_t> tape_states_{};
    core::DepthShape sec_shape_{};
    uint64_t fast_hdr_word_ = 0;
    uint64_t fast_hdr_mask_ = 0;
    uint32_t fast_hdr_s0_tape_ = 0;
    uint32_t next_scope_id_ = 0;
    uint32_t header_depth_ = 1u;
    uint8_t fast_hdr_len_ = 0;
    bool dedup_init_ = false;
    bool saw_non_ascii_ = false;
};

void write_toml_dom_scalar(flexser::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) return;
    switch (n.kind()) {
        case NodeKind::Bool: sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
        case NodeKind::Float:
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime: sink.put_sv(n.text()); break;
        default: put_toml_quoted(sink, n.text()); break;
    }
}

void write_toml_dom_value(flexser::detail::ByteSink& sink, Node node) {
    if (!node.is_container()) { write_toml_dom_scalar(sink, node); return; }
    const bool table = node.is_object() || node.is_element();
    sink.put_char(table ? '{' : '[');
    bool first = true;
    for (Node child : node.all_children()) {
        if (child.is_null()) continue;
        if (!first) sink.put_2chars(',', ' ');
        first = false;
        if (table) { sink.put_sv(toml_key(child.name())); sink.put_sv(" = "); }
        write_toml_dom_value(sink, child);
    }
    sink.put_char(table ? '}' : ']');
}

} // namespace

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    if (scratch.fast_dedup.contains_key(0u, "", 0u, "")) {
        // no-op touch; reset lazily only if >4 keys or >=8B key encountered!
    }

    TapeBuilder tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 4u) + 32u);
    TomlDomEngine eng(sv, bom, tape, scratch);
    auto res = eng.run();
    if (!res) {
        scratch.trim_if_huge();
        return res;
    }
    if (validate_utf8 && eng.saw_non_ascii()) [[unlikely]] {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            scratch.trim_if_huge();
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
        }
    }
    scratch.trim_if_huge();
    return {};
}

void write_dom_toml(flexser::detail::ByteSink& sink, Node obj, std::string prefix) {
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object() || c.is_null()) continue;
        sink.put_sv(toml_key(c.name())); sink.put_sv(" = "); write_toml_dom_value(sink, c); sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (!c.is_object()) continue;
        const std::string sub = prefix.empty() ? toml_key(c.name()) : (prefix + "." + toml_key(c.name()));
        if (sink.size() > 0) sink.put_char('\n');
        sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
        write_dom_toml(sink, c, sub);
    }
}

} // namespace detail
} // namespace flexser::toml
