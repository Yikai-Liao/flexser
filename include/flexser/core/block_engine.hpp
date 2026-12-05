// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/block_engine.hpp — Shared Block & Sectioned-Table Engine Primitives
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions: 4-slot 64-bit SWAR inline key deduplication with lazy
//     promotion to `FastKeyDedupTable` (`ScopeKeyGuard`), pre-reserved raw
//     `TapeNode*` emission (`RawTapeEmitter`), 64B SIMD block-line scanning,
//     and target-agnostic `ScopedValueSink` block dialects (`SectionedTableDialect`
//     for `[table]`/`[[aot]]` + `k = v` documents, `IndentedBlockDialect` for
//     indentation-scoped `- item` / `k: v` documents).
//   - Caller obligations: Invoke fast streaming/tape entrypoints first; if a
//     document contains non-streaming graph constructs (reopened tables, inline
//     `{...}`, multiline/escaped strings, or `&anchor`/`*alias`), delegate to
//     the format's graph/staging resolver.
//   - Failure semantics: `FastBlockStatus::HardError` reports definitive syntax
//     or UTF-8 errors immediately; `Fallback` signals clean delegation.
// ============================================================================

#include "dialect.hpp"
#include "document.hpp"
#include "escape.hpp"
#include "numbers.hpp"
#include "simd_scan.hpp"
#include "staging.hpp"
#include "utf8_dfa.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace flexser::core {

enum class FastBlockStatus : uint8_t {
    Ok = 0,
    Fallback = 1,
    HardError = 2,
};

// ============================================================================
// 1. `ScopeKeyGuard` — Unified 4-Slot SWAR Key Word Cache + Lazy Hash Promotion
// ============================================================================
// Eliminates heap allocations and hash probes on `<= 4`-field scopes (`<= 7B`
// keys) across sectioned tables and indented mappings; lazily spills into
// `FastKeyDedupTable` when a scope exceeds 4 keys or encounters a `>= 8B` key.
struct ScopeKeyGuard {
    static constexpr uint8_t kPromoted = 5u;
    uint32_t scope_id = 0u;
    uint8_t inline_cnt = 0u;
    uint64_t inline_kw[4]{};

    constexpr void init(uint32_t sid, bool force_hashed = false) noexcept {
        scope_id = sid;
        inline_cnt = force_hashed ? kPromoted : 0u;
    }

    // Returns `Ok` if unique, `HardError` on exact `<= 8B` duplicate, or `Fallback` on `> 8B` collision.
    [[nodiscard]] FLEXSER_AINLINE FastBlockStatus insert_unique(
        const char* kptr, size_t klen, const char* end_guard,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (inline_cnt == kPromoted) {
            if (!table.insert_unique(scope_id, kptr, klen, end_guard)) [[unlikely]] {
                return (klen <= 8u) ? FastBlockStatus::HardError : FastBlockStatus::Fallback;
            }
            return FastBlockStatus::Ok;
        }
        if (inline_cnt < 4u && klen <= 7u) [[likely]] {
            const uint64_t raw = (static_cast<size_t>(end_guard - kptr) >= 8u)
                ? (flexser::detail::load_u64_le(kptr) & ((uint64_t{1} << (klen * 8u)) - 1ULL))
                : flexser::detail::pack_first8(kptr, klen);
            const uint64_t kw = (raw << 8) | static_cast<uint64_t>(klen);
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                if (inline_kw[i] == kw) [[unlikely]] return FastBlockStatus::HardError;
            }
            inline_kw[inline_cnt++] = kw;
            return FastBlockStatus::Ok;
        }
        return insert_unique_cold(kptr, klen, end_guard, table, table_initialized, hint_input_bytes);
    }

    [[nodiscard]] FLEXSER_NOINLINE_COLD FastBlockStatus insert_unique_cold(
        const char* kptr, size_t klen, const char* end_guard,
        FastKeyDedupTable& table, bool& table_initialized, size_t hint_input_bytes) {
        if (!table_initialized) {
            table_initialized = true;
            table.reset(std::max<size_t>(256u, std::bit_ceil((hint_input_bytes / 16u) + 64u)));
        }
        if (inline_cnt < kPromoted) {
            for (uint8_t i = 0; i < inline_cnt; ++i) {
                const uint64_t kw = inline_kw[i];
                const size_t ilen = static_cast<size_t>(kw & 0xFFu);
                char kbuf[8];
                const uint64_t raw = kw >> 8;
                std::memcpy(kbuf, &raw, 8u);
                (void)table.insert_unique(scope_id, kbuf, ilen, kbuf + 8u);
            }
            inline_cnt = kPromoted;
        }
        if (!table.insert_unique(scope_id, kptr, klen, end_guard)) [[unlikely]] {
            return (klen <= 8u) ? FastBlockStatus::HardError : FastBlockStatus::Fallback;
        }
        return FastBlockStatus::Ok;
    }
};

// ============================================================================
// 2. `RawTapeEmitter` — Shared Unchecked Pre-Reserved `TapeNode*` Writer
// ============================================================================
struct RawTapeEmitter {
    TapeBuilder& tb;
    TapeNode* tape_base = nullptr;
    TapeNode* out = nullptr;

    explicit RawTapeEmitter(TapeBuilder& builder, size_t max_nodes)
        : tb(builder), out(builder.reserve_raw_batch(max_nodes)), tape_base(builder.nodes().data()) {}

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_idx() const noexcept {
        return static_cast<uint32_t>(out - tape_base);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t cur_idx_at(const TapeNode* p) const noexcept {
        return static_cast<uint32_t>(p - tape_base);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena = false) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base);
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out_p++ = TapeNode::make_container(kind, parent_idx, koff, kp, idx + 1u, karena);
        return idx;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t emit_container(
        NodeKind kind, uint32_t parent_idx, uint32_t koff, uint32_t klen, bool karena = false) {
        return emit_container_to(out, kind, parent_idx, koff, klen, karena);
    }

    FLEXSER_AINLINE void emit_leaf_to(
        TapeNode*& __restrict out_p, NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool btrue) {
        const auto idx = static_cast<uint32_t>(out_p - tape_base);
        uint32_t kp = klen, vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out_p++ = TapeNode::make_fast_leaf(kind, parent_idx, koff, kp, voff, vp, btrue, karena, varena);
    }

    FLEXSER_AINLINE void emit_leaf(
        NodeKind kind, uint32_t parent_idx,
        uint32_t koff, uint32_t klen, uint32_t voff, uint32_t vlen, bool btrue) {
        emit_leaf_to(out, kind, parent_idx, koff, klen, false, voff, vlen, false, btrue);
    }

    FLEXSER_AINLINE void close_container(uint32_t container_idx) noexcept {
        tape_base[container_idx].val_or_end = cur_idx();
    }

    void commit() {
        tb.commit_raw_batch(out);
        tb.finish();
    }
};

// ============================================================================
// 3. Shared Core-Schema & Temporal Classifiers + Compiled Fast-Tape Drivers
// ============================================================================
namespace block_detail {

inline constexpr std::array<uint8_t, 256> kYamlScalarStartClass = []() consteval {
    std::array<uint8_t, 256> t{};
    for (int d = '1'; d <= '9'; ++d) t[static_cast<uint8_t>(d)] = 1u;
    for (char c : {'0', '~', 'n', 'N', 't', 'T', 'f', 'F', '+', '-', '.'}) {
        t[static_cast<uint8_t>(c)] = 2u;
    }
    return t;
}();

[[nodiscard]] inline NodeKind classify_yaml_number_kind(std::string_view s) noexcept {
    auto u = s;
    if (s.front() == '-' || s.front() == '+') u.remove_prefix(1u);
    size_t i = 0;
    auto dec = [&]() noexcept {
        const size_t st = i;
        while (i < u.size() && static_cast<uint8_t>(u[i] - '0') <= 9u) ++i;
        return i != st;
    };
    bool mant = dec();
    if (mant && i == u.size()) return NodeKind::Int;
    if (s.size() > 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'o')) {
        const int base = (s[1] == 'x') ? 16 : 8;
        for (char c : s.substr(2u)) {
            const int d = escape::hex_nibble(c);
            if (d < 0 || d >= base) return NodeKind::String;
        }
        return NodeKind::Int;
    }
    if (i < u.size() && u[i] == '.') {
        if (i == 0 && u.size() == 4u &&
            (u == ".inf" || u == ".Inf" || u == ".INF" || s == ".nan" || s == ".NaN" || s == ".NAN")) {
            return NodeKind::Float;
        }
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

[[nodiscard]] FLEXSER_AINLINE NodeKind classify_yaml_core_slow(std::string_view s) noexcept {
    const char c0 = s.front();
    if (c0 == 'n' || c0 == 'N') {
        if (s.size() != 4u) return NodeKind::String;
        const uint32_t w = flexser::detail::load_u32_le(s.data());
        return (w == flexser::detail::load_u32_le("null") ||
                w == flexser::detail::load_u32_le("Null") ||
                w == flexser::detail::load_u32_le("NULL")) ? NodeKind::Null : NodeKind::String;
    }
    if (c0 == 't' || c0 == 'T') {
        if (s.size() != 4u) return NodeKind::String;
        const uint32_t w = flexser::detail::load_u32_le(s.data());
        return (w == flexser::detail::load_u32_le("true") ||
                w == flexser::detail::load_u32_le("True") ||
                w == flexser::detail::load_u32_le("TRUE")) ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == 'f' || c0 == 'F') {
        if (s.size() != 5u) return NodeKind::String;
        return (s == "false" || s == "False" || s == "FALSE") ? NodeKind::Bool : NodeKind::String;
    }
    if (c0 == '~') return s.size() == 1u ? NodeKind::Null : NodeKind::String;
    return classify_yaml_number_kind(s);
}

[[nodiscard]] FLEXSER_AINLINE std::string_view strip_hash_comment(
    std::string_view raw_line, bool has_comments, bool has_quotes) noexcept {
    if (!has_comments) [[likely]] return num::trim_ascii(raw_line);
    if (!has_quotes) {
        const size_t h = simd::find_byte_fast(raw_line.data(), raw_line.size(), '#');
        return num::trim_ascii(raw_line.substr(0, h));
    }
    char q = 0;
    for (size_t i = 0; i < raw_line.size(); ++i) {
        if (q) { if (raw_line[i] == q) q = 0; }
        else if (raw_line[i] == '"' || raw_line[i] == '\'') q = raw_line[i];
        else if (raw_line[i] == '#') return num::trim_ascii(raw_line.substr(0, i));
    }
    return num::trim_ascii(raw_line);
}

[[nodiscard]] FLEXSER_AINLINE bool split_single_colon_kv(
    std::string_view content, std::string_view& out_k, std::string_view& out_v) noexcept {
    const size_t n = content.size();
    if (n <= 32u) [[likely]] {
        constexpr uint64_t kOne = 0x0101010101010101ULL;
        constexpr uint64_t kHi  = 0x8080808080808080ULL;
        constexpr uint64_t kCol = kOne * uint8_t(':');
        uint32_t mask = 0;
        size_t off = 0;
        for (; off + 8u <= n; off += 8u) {
            uint64_t w = 0;
            std::memcpy(&w, content.data() + off, 8u);
            const uint64_t x = w ^ kCol;
            uint64_t m = (x - kOne) & ~x & kHi;
            while (m != 0ULL) {
                const uint32_t bit = static_cast<uint32_t>(off) + static_cast<uint32_t>(std::countr_zero(m) >> 3);
                mask |= (1u << bit);
                m &= (m - 1ULL);
            }
        }
        for (; off < n; ++off) {
            if (content[off] == ':') mask |= (1u << off);
        }
        if (!std::has_single_bit(mask)) [[unlikely]] return false;
        const size_t mc = static_cast<size_t>(std::countr_zero(mask));
        if (mc == 0u || (mc + 1u < n && content[mc + 1u] != ' ')) [[unlikely]] return false;
        out_k = (content[mc - 1u] != ' ') ? content.substr(0, mc) : num::trim_ascii(content.substr(0, mc));
        if (mc + 2u < n && content[mc + 2u] != ' ') [[likely]] {
            out_v = content.substr(mc + 2u);
        } else if (mc + 1u >= n) {
            out_v = std::string_view{};
        } else {
            out_v = num::trim_ascii(content.substr(mc + 1u));
        }
        return true;
    }
    const size_t mc = simd::find_byte_fast(content.data(), n, ':');
    if (mc == n || mc == 0u || (mc + 1u < n && content[mc + 1u] != ' ')) return false;
    out_k = num::trim_ascii(content.substr(0, mc));
    out_v = num::trim_ascii(content.substr(mc + 1u));
    if (!out_v.empty() && out_v.front() != '"' && out_v.front() != '\'') {
        const size_t vc = simd::find_byte_fast(out_v.data(), out_v.size(), ':');
        if (vc != out_v.size() && (vc + 1u == out_v.size() || out_v[vc + 1u] == ' ')) return false;
    }
    return true;
}

struct IndentedLine {
    size_t indent = 0;
    std::string_view content{};
    size_t byte_off = 0;
};

[[nodiscard]] FLEXSER_AINLINE bool next_indented_line(
    std::string_view sv, size_t& pos, bool has_comments, bool has_quotes, IndentedLine& out) noexcept {
    while (pos < sv.size()) {
        const size_t ls = pos;
        const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
        std::string_view line = sv.substr(pos, rel);
        pos = (ls + rel < sv.size()) ? (ls + rel + 1u) : sv.size();

        if (has_comments) [[unlikely]] {
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
            char q = 0;
            for (size_t i = 0; i < line.size(); ++i) {
                if (has_quotes && q) { if (line[i] == q) q = 0; }
                else if (has_quotes && (line[i] == '"' || line[i] == '\'')) q = line[i];
                else if (line[i] == '#' && (i == 0u || line[i - 1u] == ' ')) {
                    line = line.substr(0, i);
                    break;
                }
            }
        }

        const size_t lsz = line.size();
        if (lsz == 0u) continue;

        size_t ind = 0;
        if (lsz >= 4u) [[likely]] {
            const uint32_t lead4 = flexser::detail::load_u32_le(line.data());
            if (lead4 == 0x20202020u) {
                ind = 4u;
                if (lsz > 4u && line[4] == ' ') [[unlikely]] {
                    do { ++ind; } while (ind < lsz && line[ind] == ' ');
                }
            } else if ((lead4 & 0xFFFFu) == 0x2020u) {
                ind = (line[2] == ' ') ? 3u : 2u;
            } else if (line[0] == ' ') {
                ind = 1u;
            }
        } else {
            while (ind < lsz && line[ind] == ' ') ++ind;
        }
        if (ind == lsz) continue;

        size_t end_idx = lsz;
        if (static_cast<uint8_t>(line[lsz - 1u]) <= 0x20u) [[unlikely]] {
            do { --end_idx; } while (end_idx > ind && static_cast<uint8_t>(line[end_idx - 1u]) <= 0x20u);
            if (end_idx == ind) continue;
        }
        const std::string_view trimmed = line.substr(ind, end_idx - ind);
        if (trimmed.size() == 3u && trimmed == "...") [[unlikely]] return false;
        out = IndentedLine{ind, trimmed, ls + ind};
        return true;
    }
    return false;
}

} // namespace block_detail

[[nodiscard]] FLEXSER_AINLINE NodeKind classify_yaml_core_scalar(std::string_view s) noexcept {
    if (s.empty()) return NodeKind::Null;
    const uint8_t cls = block_detail::kYamlScalarStartClass[static_cast<uint8_t>(s.front())];
    if (cls == 0u) [[likely]] return NodeKind::String;
    if (cls == 1u) {
        size_t i = 1u;
        while (i < s.size() && static_cast<uint8_t>(s[i] - '0') <= 9u) ++i;
        return (i == s.size()) ? NodeKind::Int : block_detail::classify_yaml_number_kind(s);
    }
    return block_detail::classify_yaml_core_slow(s);
}

[[nodiscard]] constexpr bool is_yaml_true_scalar(std::string_view s) noexcept {
    return s == "true" || s == "True" || s == "TRUE";
}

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
    if (!is_valid_ymd_date(s)) return (match_hms_time_prefix(s) == s.size() && !s.empty()) ? NodeKind::Time : NodeKind::Null;
    if (s.size() == 10u) return NodeKind::Date;
    if (s[10] != ' ' && s[10] != 't' && s[10] != 'T') return NodeKind::Null;
    s.remove_prefix(11u);
    const size_t tlen = match_hms_time_prefix(s);
    if (!tlen) return NodeKind::Null;
    s.remove_prefix(tlen);
    if (s.empty()) return NodeKind::LocalDateTime;
    if (s == "Z" || s == "z") return NodeKind::OffsetDateTime;
    if (s.size() != 6u || (s[0] != '+' && s[0] != '-') || s[3] != ':') return NodeKind::Null;
    const int h = parse_fixed_digits(s.substr(1, 2)), m = parse_fixed_digits(s.substr(4, 2));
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

// Compiled fast-tape drivers (`src/core/block_runtime.cpp`)
[[nodiscard]] bool try_parse_sectioned_table_tape(
    std::string_view sv, TapeBuilder& tb, FastKeyDedupTable& dedup, bool& out_non_ascii);

[[nodiscard]] FastBlockStatus try_parse_indented_block_tape(
    std::string_view sv, TapeBuilder& tb, FastKeyDedupTable& dedup, bool& out_non_ascii, Error& out_err);

// ============================================================================
// 4. `SectionedTableDialect` — Target-Agnostic `[table]` / `[[aot]]` + `k = v`
// ============================================================================
template <Format Fmt>
struct SectionedTableDialect {
    static constexpr Format kFormat = Fmt;
    static constexpr bool allows_reopened_paths = true;

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_scalar(
        std::string_view val, size_t val_off, Sink& sink, Error& err) {
        if (val.empty()) return false;
        const char c0 = val.front();

        if (c0 == '"' || c0 == '\'') {
            if (val.size() < 2u || val.back() != c0) return false;
            const std::string_view body = val.substr(1u, val.size() - 2u);
            if (simd::find_byte_fast(body.data(), body.size(), c0) != body.size()) [[unlikely]] return false;
            return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, val_off + 1u}, err);
        }

        if (c0 == '[') {
            if (val.back() != ']') return false;
            const std::string_view inner = num::trim_ascii(val.substr(1u, val.size() - 2u));
            if (inner.find_first_of("[]{}\"'#") != std::string_view::npos) return false;
            return sink.enter_array(0u, val_off, [&](auto& arr, Error& ae) -> bool {
                if (inner.empty()) return true;
                size_t p = 0;
                while (p < inner.size()) {
                    const size_t comma = p + simd::find_byte_fast(inner.data() + p, inner.size() - p, ',');
                    const std::string_view elem = num::trim_ascii(inner.substr(p, comma - p));
                    p = comma + 1u;
                    if (elem.empty()) continue;
                    const size_t eoff = val_off + 1u + static_cast<size_t>(elem.data() - inner.data());
                    if (!arr.next_element([&](auto& esink, Error& ee) {
                            return parse_scalar(elem, eoff, esink, ee);
                        }, ae)) return false;
                }
                return true;
            }, err);
        }

        if (val.size() == 4u && flexser::detail::load_u32_le(val.data()) == flexser::detail::load_u32_le("true")) {
            return sink.on_bool(true, val_off, err);
        }
        if (val == "false") return sink.on_bool(false, val_off, err);

        int64_t fiv = 0;
        if (num::parse_decimal_i64(val, fiv)) [[likely]] {
            return sink.on_i64(fiv, val_off, err);
        }
        if (val.find('_') == std::string_view::npos && val[0] != '+') {
            const auto lkind = num::classify_strict_decimal(val.data(), val.size());
            if (lkind != num::NumLexKind::Invalid) {
                return sink.on_number(
                    dialect::NumberToken{val, val_off, lkind == num::NumLexKind::Int ? NodeKind::Int : NodeKind::Float},
                    err);
            }
        }
        if (const auto iv = num::parse_i64(val)) return sink.on_i64(*iv, val_off, err);
        if (const auto uv = num::parse_u64(val)) return sink.on_u64(*uv, val_off, err);
        if (const auto dv = num::parse_f64(val)) return sink.on_f64(*dv, val_off, err);
        return false;
    }

    template <typename Sink>
    [[nodiscard]] static bool try_parse_clean(
        std::string_view sv, size_t bom, bool validate_utf8,
        FastKeyDedupTable& dedup, Sink& root_sink, bool& touched_sink, Result<void>& out_res) {
        touched_sink = false;
        const auto scan = simd::scan_config_text(sv, /*allow_brackets=*/true);
        if (!scan.clean_streaming) return false;
        if (validate_utf8 && scan.has_non_ascii) {
            size_t bad = 0;
            if (!utf8::validate(sv, &bad)) {
                out_res = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8"};
                return true;
            }
        }

        const char* const buf_end = sv.data() + sv.size();
        const bool has_comments = scan.has_comments;
        const bool has_quotes = scan.has_quotes;
        dedup.reset(std::max<size_t>(256u, std::bit_ceil((sv.size() / 32u) + 64u)));
        bool dedup_ready = true;
        uint32_t next_scope = 1u;

        touched_sink = true;
        Error err{};

        auto parse_kv_lines = [&](size_t& pos, uint32_t scope_id, auto& obj_scope) -> bool {
            ScopeKeyGuard guard{};
            guard.init(scope_id, scope_id == 0u);
            while (pos < sv.size()) {
                const size_t line_start = pos;
                const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
                const std::string_view line = block_detail::strip_hash_comment(
                    sv.substr(pos, rel), has_comments, has_quotes);
                if (line.empty()) {
                    pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();
                    continue;
                }
                if (line.front() == '[') break;
                pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();

                const size_t eq = simd::find_byte_fast(line.data(), line.size(), '=');
                if (eq == line.size()) return false;
                const std::string_view k = num::trim_ascii(line.substr(0, eq));
                if (!simd::is_ident_fast(k)) return false;
                if (guard.insert_unique(k.data(), k.size(), buf_end, dedup, dedup_ready, sv.size()) != FastBlockStatus::Ok)
                    return false;

                const std::string_view v = num::trim_ascii(line.substr(eq + 1u));
                if (v.empty()) return false;
                if (v.front() == '[' && simd::find_byte_fast(v.data() + 1u, v.size() - 1u, '[') != v.size() - 1u) {
                    return false;
                }
                if (v.size() >= 5u && static_cast<uint8_t>(v[0] - '0') <= 9u &&
                    (simd::find_byte_fast(v.data(), v.size(), ':') != v.size() ||
                     simd::find_byte_fast(v.data() + 1u, v.size() - 1u, '-') != v.size() - 1u)) [[unlikely]] {
                    return false;
                }
                const size_t koff = bom + static_cast<size_t>(k.data() - sv.data());
                const size_t voff = bom + static_cast<size_t>(v.data() - sv.data());
                const dialect::StringToken ktok{k, dialect::StringOrigin::InputBorrowed, koff};
                if (!obj_scope.on_key(
                        ktok,
                        [&](auto& fsink, Error& fe) { return parse_scalar(v, voff, fsink, fe); },
                        [&](Error& se) { dialect::ValidateSink vs{}; return parse_scalar(v, voff, vs, se); },
                        err)) return false;
            }
            return true;
        };

        size_t pos = 0;
        const bool ok = root_sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error& e) -> bool {
            if (!parse_kv_lines(pos, 0u, root_obj)) return false;
            while (pos < sv.size()) {
                const size_t line_start = pos;
                const size_t rel = simd::find_byte_fast(sv.data() + pos, sv.size() - pos, '\n');
                const std::string_view line = block_detail::strip_hash_comment(
                    sv.substr(pos, rel), has_comments, has_quotes);
                pos = (line_start + rel < sv.size()) ? (line_start + rel + 1u) : sv.size();
                if (line.empty()) continue;

                const bool aot = line.size() >= 4u && line[1] == '[' && line.ends_with("]]");
                const bool tbl = !aot && line.size() >= 3u && line.back() == ']' && line[1] != '[';
                if (!aot && !tbl) return false;
                const std::string_view hdr = num::trim_ascii(
                    aot ? line.substr(2u, line.size() - 4u) : line.substr(1u, line.size() - 2u));
                if (hdr.empty()) return false;
                const size_t hoff = bom + static_cast<size_t>(hdr.data() - sv.data());

                if (aot) {
                    if (!simd::is_ident_fast(hdr)) return false;
                    const uint32_t sec_scope = next_scope++;
                    const dialect::StringToken htok{hdr, dialect::StringOrigin::InputBorrowed, hoff};
                    const bool sec_ok = root_obj.on_key(
                        htok,
                        [&](auto& arr_sink, Error& ae) -> bool {
                            if constexpr (requires { arr_sink.append_element(hoff, [](auto&, Error&) { return true; }, ae); }) {
                                return arr_sink.append_element(hoff, [&](auto& elem_sink, Error& ee) {
                                    return elem_sink.template enter_object<false>(0u, hoff, [&](auto& elem_obj, Error&) {
                                        return parse_kv_lines(pos, sec_scope, elem_obj);
                                    }, ee);
                                }, ae);
                            }
                            return false;
                        },
                        [&](Error&) {
                            dialect::ValidateSink::ObjectScope dummy{};
                            return parse_kv_lines(pos, sec_scope, dummy);
                        },
                        e);
                    if (!sec_ok) return false;
                } else {
                    if (!dedup.insert_unique(0x7FFFFu, hdr.data(), hdr.size(), buf_end)) return false;
                    const size_t dot = simd::find_byte_fast(hdr.data(), hdr.size(), '.');
                    const uint32_t sec_scope = next_scope++;
                    if (dot == hdr.size()) {
                        if (!simd::is_ident_fast(hdr) || dedup.contains_key(0u, hdr.data(), hdr.size(), buf_end)) return false;
                        const dialect::StringToken htok{hdr, dialect::StringOrigin::InputBorrowed, hoff};
                        if (!root_obj.on_key(
                                htok,
                                [&](auto& sub_sink, Error& se) {
                                    return sub_sink.template enter_object<true>(0u, hoff, [&](auto& sub_obj, Error&) {
                                        return parse_kv_lines(pos, sec_scope, sub_obj);
                                    }, se);
                                },
                                [&](Error&) {
                                    dialect::ValidateSink::ObjectScope dummy{};
                                    return parse_kv_lines(pos, sec_scope, dummy);
                                },
                                e)) return false;
                    } else {
                        const std::string_view s0 = num::trim_ascii(hdr.substr(0, dot));
                        const std::string_view s1 = num::trim_ascii(hdr.substr(dot + 1u));
                        if (!simd::is_ident_fast(s0) || !simd::is_ident_fast(s1) ||
                            dedup.contains_key(0u, s0.data(), s0.size(), buf_end)) return false;
                        const dialect::StringToken t0{s0, dialect::StringOrigin::InputBorrowed, hoff};
                        const dialect::StringToken t1{s1, dialect::StringOrigin::InputBorrowed,
                                                      bom + static_cast<size_t>(s1.data() - sv.data())};
                        if (!root_obj.on_key(
                                t0,
                                [&](auto& mid_sink, Error& me) {
                                    return mid_sink.template enter_object<true>(0u, hoff, [&](auto& mid_obj, Error& ie) {
                                        return mid_obj.on_key(
                                            t1,
                                            [&](auto& leaf_sink, Error& le) {
                                                return leaf_sink.template enter_object<true>(0u, t1.offset, [&](auto& leaf_obj, Error&) {
                                                    return parse_kv_lines(pos, sec_scope, leaf_obj);
                                                }, le);
                                            },
                                            [&](Error&) {
                                                dialect::ValidateSink::ObjectScope dummy{};
                                                return parse_kv_lines(pos, sec_scope, dummy);
                                            },
                                            ie);
                                    }, me);
                                },
                                [&](Error&) {
                                    dialect::ValidateSink::ObjectScope dummy{};
                                    return parse_kv_lines(pos, sec_scope, dummy);
                                },
                                e)) return false;
                    }
                }
            }
            return true;
        }, err);

        if (!ok) {
            if (err.code == ErrorCode::UnbufferedEscapeInView) {
                out_res = err;
                return true;
            }
            return false;
        }
        out_res = Result<void>{};
        return true;
    }
};

// ============================================================================
// 5. `IndentedBlockDialect` — Target-Agnostic Indentation-Scoped `-` / `k: v`
// ============================================================================
template <Format Fmt>
struct IndentedBlockDialect {
    static constexpr Format kFormat = Fmt;
    static constexpr bool allows_reopened_paths = false;

    template <bool ColonAlreadyVerified = false, typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_scalar(
        std::string_view v, size_t voff, Sink& sink, Error& err) {
        if (v.empty() || v == "~") return sink.on_null(voff, err);

        const char c0 = v.front();
        if (c0 == '"' || c0 == '\'') {
            if (v.size() < 2u || v.back() != c0) return false;
            const std::string_view body = v.substr(1u, v.size() - 2u);
            if (simd::find_byte_fast(body.data(), body.size(), c0) != body.size()) [[unlikely]] return false;
            return sink.on_string(dialect::StringToken{body, dialect::StringOrigin::InputBorrowed, voff + 1u}, err);
        }

        if (v.size() == 4u) {
            const uint32_t w4 = flexser::detail::load_u32_le(v.data());
            if (w4 == flexser::detail::load_u32_le("true") || v == "True" || v == "TRUE") return sink.on_bool(true, voff, err);
            if (w4 == flexser::detail::load_u32_le("null") || v == "Null" || v == "NULL") return sink.on_null(voff, err);
            if (v == ".inf" || v == ".Inf" || v == ".INF") return sink.on_f64(std::numeric_limits<double>::infinity(), voff, err);
            if (v == ".nan" || v == ".NaN" || v == ".NAN") return sink.on_f64(std::numeric_limits<double>::quiet_NaN(), voff, err);
        } else if (v.size() == 5u) {
            if (v == "false" || v == "False" || v == "FALSE") return sink.on_bool(false, voff, err);
            if (v == "-.inf" || v == "-.Inf" || v == "-.INF") return sink.on_f64(-std::numeric_limits<double>::infinity(), voff, err);
            if (v == "+.inf" || v == "+.Inf" || v == "+.INF") return sink.on_f64(std::numeric_limits<double>::infinity(), voff, err);
        }

        if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-' || c0 == '+') {
            int64_t fiv = 0;
            if (num::parse_decimal_i64(v, fiv)) [[likely]] return sink.on_i64(fiv, voff, err);
            if (v.size() > 2u && c0 == '0' && (v[1] == 'x' || v[1] == 'o')) {
                if (const auto piv = num::parse_i64(v)) return sink.on_i64(*piv, voff, err);
                if (const auto puv = num::parse_u64(v)) return sink.on_u64(*puv, voff, err);
            }
            if (v.find('_') == std::string_view::npos && c0 != '+') {
                const auto lk = num::classify_strict_decimal(v.data(), v.size());
                if (lk != num::NumLexKind::Invalid) {
                    return sink.on_number(
                        dialect::NumberToken{v, voff, lk == num::NumLexKind::Int ? NodeKind::Int : NodeKind::Float},
                        err);
                }
            } else if (num::classify_relaxed_number(v) == num::NumLexKind::Float && v.find('_') == std::string_view::npos) {
                if (const auto dv = num::parse_f64(v)) return sink.on_f64(*dv, voff, err);
            }
        }

        if (c0 == '!' || c0 == '@' || c0 == '`' || c0 == '%' || c0 == '?' || c0 == ',') [[unlikely]] return false;
        if constexpr (!ColonAlreadyVerified) {
            const size_t col = simd::find_byte_fast(v.data(), v.size(), ':');
            if (col != v.size() && (col + 1u == v.size() || v[col + 1u] == ' ')) [[unlikely]] return false;
        }
        return sink.on_string(dialect::StringToken{v, dialect::StringOrigin::InputBorrowed, voff}, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_block_node(
        std::string_view sv, size_t bom, size_t& pos, bool has_comments, bool has_quotes,
        bool& has_peek, block_detail::IndentedLine& peek, size_t min_indent, Sink& sink, Error& err, int depth = 0) {
        if (depth > 64) return false;
        auto pull = [&]() __attribute__((always_inline)) -> bool {
            if (has_peek) return true;
            has_peek = block_detail::next_indented_line(sv, pos, has_comments, has_quotes, peek);
            return has_peek;
        };
        if (!pull() || peek.indent < min_indent) return sink.on_null(bom + pos, err);
        const size_t block_indent = peek.indent;

        if (peek.content == "-" || peek.content.starts_with("- ")) {
            return sink.enter_array(0u, bom + peek.byte_off, [&](auto& arr, Error& ae) -> bool {
                while (pull() && peek.indent == block_indent &&
                       (peek.content == "-" || peek.content.starts_with("- "))) {
                    const block_detail::IndentedLine cur = peek;
                    has_peek = false;
                    const std::string_view rest = cur.content.size() > 2u
                        ? ((cur.content[2] != ' ') ? cur.content.substr(2u) : num::trim_ascii(cur.content.substr(2u)))
                        : std::string_view{};
                    const bool elem_ok = arr.next_element([&](auto& esink, Error& ee) -> bool {
                        if (rest.empty()) [[unlikely]] {
                            return parse_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                    block_indent + 1u, esink, ee, depth + 1);
                        }
                        std::string_view k0{}, v0{};
                        if (rest.front() != '"' && rest.front() != '\'' &&
                            block_detail::split_single_colon_kv(rest, k0, v0)) [[likely]] {
                            if (!simd::is_ident_fast(k0)) [[unlikely]] return false;
                            const size_t item_map_indent = cur.indent + 2u;
                            return esink.template enter_object<false>(0u, bom + cur.byte_off + 2u, [&](auto& obj, Error& oe) -> bool {
                                const size_t k0_off = bom + static_cast<size_t>(k0.data() - sv.data());
                                auto parse_first_val = [&](auto& fs, Error& fe) __attribute__((always_inline)) -> bool {
                                    if (!v0.empty()) [[likely]] {
                                        return parse_scalar<true>(v0, bom + static_cast<size_t>(v0.data() - sv.data()), fs, fe);
                                    }
                                    return parse_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                            item_map_indent + 1u, fs, fe, depth + 1);
                                };
                                if (!obj.on_key(dialect::StringToken{k0, dialect::StringOrigin::InputBorrowed, k0_off},
                                                parse_first_val,
                                                [&](Error& se) { dialect::ValidateSink vs{}; return parse_first_val(vs, se); },
                                                oe)) return false;

                                while (pull() && peek.indent == item_map_indent &&
                                       !(peek.content == "-" || peek.content.starts_with("- "))) {
                                    const block_detail::IndentedLine ml = peek;
                                    has_peek = false;
                                    std::string_view mk{}, mv{};
                                    if (!block_detail::split_single_colon_kv(ml.content, mk, mv) || !simd::is_ident_fast(mk)) [[unlikely]]
                                        return false;
                                    const size_t mk_off = bom + static_cast<size_t>(mk.data() - sv.data());
                                    auto parse_mv = [&](auto& fs, Error& fe) __attribute__((always_inline)) -> bool {
                                        if (!mv.empty()) [[likely]] {
                                            return parse_scalar<true>(mv, bom + static_cast<size_t>(mv.data() - sv.data()), fs, fe);
                                        }
                                        return parse_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                                item_map_indent + 1u, fs, fe, depth + 1);
                                    };
                                    if (!obj.on_key(dialect::StringToken{mk, dialect::StringOrigin::InputBorrowed, mk_off},
                                                    parse_mv,
                                                    [&](Error& se) { dialect::ValidateSink vs{}; return parse_mv(vs, se); },
                                                    oe)) return false;
                                }
                                return !(pull() && peek.indent > block_indent && peek.indent != item_map_indent);
                            }, ee);
                        }
                        return parse_scalar<false>(rest, bom + static_cast<size_t>(rest.data() - sv.data()), esink, ee);
                    }, ae);
                    if (!elem_ok) return false;
                }
                return !(pull() && peek.indent > block_indent);
            }, err);
        }

        std::string_view pk{}, pv{};
        if (block_detail::split_single_colon_kv(peek.content, pk, pv)) {
            return sink.template enter_object<false>(0u, bom + peek.byte_off, [&](auto& obj, Error& oe) -> bool {
                while (pull() && peek.indent == block_indent) {
                    if (peek.content == "-" || peek.content.starts_with("- ")) return false;
                    const block_detail::IndentedLine ml = peek;
                    has_peek = false;
                    std::string_view mk{}, mv{};
                    if (!block_detail::split_single_colon_kv(ml.content, mk, mv) || !simd::is_ident_fast(mk)) return false;
                    const size_t mk_off = bom + static_cast<size_t>(mk.data() - sv.data());
                    auto parse_mv = [&](auto& fs, Error& fe) -> bool {
                        if (!mv.empty()) {
                            return parse_scalar<true>(mv, bom + static_cast<size_t>(mv.data() - sv.data()), fs, fe);
                        }
                        if (pull() && peek.indent == block_indent &&
                            (peek.content == "-" || peek.content.starts_with("- "))) {
                            return parse_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                    block_indent, fs, fe, depth + 1);
                        }
                        return parse_block_node(sv, bom, pos, has_comments, has_quotes, has_peek, peek,
                                                block_indent + 1u, fs, fe, depth + 1);
                    };
                    if (!obj.on_key(dialect::StringToken{mk, dialect::StringOrigin::InputBorrowed, mk_off},
                                    parse_mv,
                                    [&](Error& se) { dialect::ValidateSink vs{}; return parse_mv(vs, se); },
                                    oe)) return false;
                }
                return !(pull() && peek.indent > block_indent);
            }, err);
        }
        return false;
    }

    template <typename Sink>
    [[nodiscard]] static bool try_parse_clean(
        std::string_view raw_input, bool validate_utf8, Sink& sink, bool& touched_sink, Result<void>& out_res) {
        touched_sink = false;
        if (raw_input.starts_with("\xFF\xFE") || raw_input.starts_with("\xFE\xFF")) return false;
        std::string_view sv = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        if (sv.starts_with("---") || sv.starts_with("%")) return false;

        const auto scan = simd::scan_config_text(sv, /*allow_brackets=*/false);
        if (!scan.clean_streaming) return false;
        if (validate_utf8 && scan.has_non_ascii) {
            size_t bad = 0;
            if (!utf8::validate(sv, &bad)) {
                out_res = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8"};
                return true;
            }
        }

        touched_sink = true;
        Error err{};
        size_t pos = 0;
        bool has_peek = false;
        block_detail::IndentedLine peek{};
        if (!parse_block_node(sv, bom, pos, scan.has_comments, scan.has_quotes, has_peek, peek, 0u, sink, err, 0)) {
            if (err.code == ErrorCode::UnbufferedEscapeInView) {
                out_res = err;
                return true;
            }
            return false;
        }
        if (has_peek || block_detail::next_indented_line(sv, pos, scan.has_comments, scan.has_quotes, peek)) return false;
        out_res = Result<void>{};
        return true;
    }
};

} // namespace flexser::core
