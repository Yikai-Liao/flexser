// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/section_engine.hpp — Single-Engine SIMD Section/Path Automaton (TOML & INI)
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. PathStateTable enforces TOML 1.0 table-sealing invariants (Header,
//          Implicit, Dotted, Inline, ArrayOfTables) and O(1) duplicate-key checks
//          across Validate, DirectSink<T>, and Document DOM in one authority.
//       2. Direct target scopes preserve MapReuseScratch wire-order reuse and
//          accumulate per-scope seen_mask across arbitrary out-of-order table
//          reopens ([a.b] -> [c] -> [a]), finalizing omitted fields once at EOF.
//   - Caller obligations: Format headers provide thin dialect traits; input size
//     must pass TapeBuilder::check_input_size before entry.
//   - Failure semantics: Syntax, UTF-8, sealing, depth (>256), or type mismatches
//     abort at the exact byte offset without intermediate tree fallback.
// ============================================================================

#include "block_engine.hpp"
#include "dialect.hpp"
#include "escape.hpp"
#include "line_engine.hpp"
#include "numbers.hpp"
#include "serde.hpp"
#include "shape_cache.hpp"
#include "simd_scan.hpp"
#include "small_stack.hpp"
#include "staging.hpp"
#include "utf8_dfa.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace flexser::core::section {

enum class TomlTableState : uint8_t {
    Value = 0,
    Implicit = 1,
    Header = 2,
    Dotted = 3,
    Inline = 4,
    ArrayOfTables = 5,
};

// Compiled Highway SIMD helpers in `src/core/line_runtime.cpp`
[[nodiscard]] bool skip_toml_comment_simd(const char*& cur, const char* end, bool& saw_non_ascii) noexcept;
[[nodiscard]] Result<void> validate_toml_core(std::string_view raw_input, bool validate_utf8);
[[nodiscard]] Result<void> parse_toml_dom_core(Document& doc, std::string_view raw_input, bool validate_utf8);
void write_toml_dom_core(flexser::detail::ByteSink& sink, const Document& doc);
[[nodiscard]] Result<void> validate_ini_core(std::string_view raw_input, bool validate_utf8);

[[nodiscard]] constexpr int parse_fixed_digits_sec(std::string_view s) noexcept {
    int n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return -1;
        n = n * 10 + (c - '0');
    }
    return n;
}

[[nodiscard]] constexpr bool is_valid_ymd_date_sec(std::string_view s) noexcept {
    if (s.size() < 10u || s[4] != '-' || s[7] != '-') return false;
    const int y = parse_fixed_digits_sec(s.substr(0, 4));
    const int m = parse_fixed_digits_sec(s.substr(5, 2));
    const int d = parse_fixed_digits_sec(s.substr(8, 2));
    constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
    return y >= 0 && m >= 1 && m <= 12 && d >= 1 && d <= kDays[m - 1] + (m == 2 && leap);
}

[[nodiscard]] constexpr size_t match_hms_time_prefix_sec(std::string_view s) noexcept {
    if (s.size() < 8u || s[2] != ':' || s[5] != ':') return 0u;
    const int h = parse_fixed_digits_sec(s.substr(0, 2));
    const int m = parse_fixed_digits_sec(s.substr(3, 2));
    const int sec = parse_fixed_digits_sec(s.substr(6, 2));
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return 0u;
    size_t len = 8u;
    if (len < s.size() && s[len] == '.') {
        ++len;
        while (len < s.size() && s[len] >= '0' && s[len] <= '9') ++len;
        if (len == 9u) return 0u;
    }
    return len;
}

[[nodiscard]] constexpr NodeKind classify_rfc3339_temporal_sec(std::string_view s) noexcept {
    if (!is_valid_ymd_date_sec(s))
        return (match_hms_time_prefix_sec(s) == s.size() && !s.empty()) ? NodeKind::Time : NodeKind::Null;
    if (s.size() == 10u) return NodeKind::Date;
    if (s[10] != ' ' && s[10] != 't' && s[10] != 'T') return NodeKind::Null;
    s.remove_prefix(11u);
    const size_t tlen = match_hms_time_prefix_sec(s);
    if (!tlen) return NodeKind::Null;
    s.remove_prefix(tlen);
    if (s.empty()) return NodeKind::LocalDateTime;
    if (s == "Z" || s == "z") return NodeKind::OffsetDateTime;
    if (s.size() != 6u || (s[0] != '+' && s[0] != '-') || s[3] != ':') return NodeKind::Null;
    const int h = parse_fixed_digits_sec(s.substr(1, 2));
    const int m = parse_fixed_digits_sec(s.substr(4, 2));
    return (h >= 0 && h <= 23 && m >= 0 && m <= 59) ? NodeKind::OffsetDateTime : NodeKind::Null;
}

[[nodiscard]] inline NodeKind classify_toml_number_sec(std::string_view s) noexcept {
    auto mag = s;
    if (!mag.empty() && (mag.front() == '+' || mag.front() == '-')) mag.remove_prefix(1u);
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

struct TomlLexer {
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
        if (cur < end && *cur == '\n') { ++cur; return true; }
        if (static_cast<size_t>(end - cur) >= 2u && cur[0] == '\r' && cur[1] == '\n') { cur += 2; return true; }
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool comment() noexcept {
        if (!take('#')) return true;
        return skip_toml_comment_simd(cur, end, saw_non_ascii);
    }
    [[nodiscard]] FLEXSER_AINLINE bool skip_lines() noexcept {
        while (cur < end) {
            const char c = *cur;
            if (c == ' ' || c == '\t' || c == '\n') { ++cur; continue; }
            if (c == '#') { if (!comment()) return false; continue; }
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
            char bytes[4]; char* last = bytes;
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
    [[nodiscard]] bool read_string(StagingToken& tok, bool allow_multiline) {
        const char quote = *cur++;
        const bool multiline = allow_multiline && (end - cur >= 2) && cur[0] == quote && cur[1] == quote;
        if (multiline) { cur += 2; newline(); }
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
                if (stop) { cur += static_cast<size_t>(std::countr_zero(stop) >> 3); break; }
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
                        tok = StagingToken{arena.append(decoded), static_cast<uint32_t>(decoded.size()), true};
                    } else {
                        tok = StagingToken{off_of(first), static_cast<uint32_t>(content_end - first), false};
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
                chunk = cur; changed = true; continue;
            }
            if (c == '\r' && multiline && static_cast<size_t>(end - cur) >= 2u && cur[1] == '\n') {
                decoded.append(chunk, static_cast<size_t>(cur - chunk));
                decoded.push_back('\n');
                cur += 2; chunk = cur; changed = true; continue;
            }
            if (static_cast<uint8_t>(c) >= 0x80u) saw_non_ascii = true;
            else if (toml_forbidden_ctrl(c) && !(multiline && c == '\n')) return false;
            ++cur;
        }
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool read_key(StagingToken& key) {
        if (cur == end) return false;
        if (*cur == '"' || *cur == '\'') {
            if (!read_string(key, false)) return false;
        } else {
            const char* const start = cur;
            while (cur < end && kIdentByteLut[static_cast<uint8_t>(*cur)]) ++cur;
            if (cur == start) return false;
            key = StagingToken{off_of(start), static_cast<uint32_t>(cur - start), false};
        }
        spaces();
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool read_unquoted_scalar(StagingToken& tok, NodeKind& kind) noexcept {
        const char* const start = cur;
        if (start == end) return false;
        const char* const digit = start + (*start == '+' || *start == '-');
        const char* digit_end = digit;
        while (digit_end < end && static_cast<uint8_t>(*digit_end - '0') <= 9u) ++digit_end;
        const auto digit_count = static_cast<size_t>(digit_end - digit);
        if (digit_count > 0u && digit_count <= 18u && (digit_count == 1u || *digit != '0') &&
            (digit_end == end || toml_value_delimiter(*digit_end))) [[likely]] {
            tok = StagingToken{off_of(start), static_cast<uint32_t>(digit_end - start), false};
            cur = digit_end;
            kind = NodeKind::Int;
            return true;
        }
        while (cur < end && !toml_value_delimiter(*cur)) ++cur;
        if (cur - start == 10 && end - cur >= 4 && cur[0] == ' ' && cur[3] == ':' &&
            is_valid_ymd_date_sec(std::string_view(start, 10u))) {
            ++cur;
            while (cur < end && !toml_value_delimiter(*cur)) ++cur;
        }
        if (start == cur) return false;
        tok = StagingToken{off_of(start), static_cast<uint32_t>(cur - start), false};
        const std::string_view raw(start, static_cast<size_t>(cur - start));
        kind = (raw == "true" || raw == "false") ? NodeKind::Bool : classify_rfc3339_temporal_sec(raw);
        if (kind == NodeKind::Null) kind = classify_toml_number_sec(raw);
        return kind != NodeKind::Null;
    }
};

template <TomlTableState Requested>
[[nodiscard]] FLEXSER_AINLINE uint32_t open_toml_state_table(
    CoreStagingTree& tree, uint32_t parent, StagingToken key) {
    constexpr NodeKind kind = (Requested == TomlTableState::ArrayOfTables) ? NodeKind::Array : NodeKind::Object;
    auto probe = tree.probe_key(parent, key);
    if (!probe.child) {
        if (probe.slot == CoreStagingTree::kUnprobed)
            return tree.append_child(parent, key, kind, static_cast<uint8_t>(Requested));
        const uint32_t child = tree.link_raw(parent, key, kind, static_cast<uint8_t>(Requested));
        tree.register_indexed_child(parent, child, probe.slot, probe.hash);
        return child;
    }
    auto& node = tree.nodes()[probe.child];
    const auto cur_state = static_cast<TomlTableState>(node.state);
    if constexpr (Requested == TomlTableState::Implicit) {
        if (cur_state == TomlTableState::ArrayOfTables) return node.last;
        return (node.kind == NodeKind::Object && cur_state != TomlTableState::Inline) ? probe.child : 0u;
    } else if constexpr (Requested == TomlTableState::ArrayOfTables) {
        return (cur_state == Requested) ? probe.child : 0u;
    } else if (cur_state == TomlTableState::Implicit) {
        node.state = static_cast<uint8_t>(Requested);
        return probe.child;
    } else {
        return (Requested == TomlTableState::Dotted && cur_state == Requested) ? probe.child : 0u;
    }
}

struct DirectScopeFinalizer {
    void* ptr = nullptr;
    uint64_t seen_mask = 0;
    uint32_t vec_len = 0;
    void (*fn)(void*, uint64_t, uint32_t) = nullptr;
};

template <typename AggT>
void finalize_agg_scope_cold(void* raw, uint64_t seen_mask, uint32_t) {
    constexpr size_t N = reflect::field_count_v<AggT>;
    if constexpr (N > 0u) {
        constexpr uint64_t kAll = (N >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << N) - 1ULL);
        if (N <= 64u && seen_mask == kAll) return;
        auto& obj = *static_cast<AggT*>(raw);
        AggT defaults{};
        auto refs = reflect::detail::tie_fields<N>(obj);
        auto def_refs = reflect::detail::tie_fields<N>(defaults);
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            auto reset_one = [&]<size_t I>() {
                if constexpr (I < 64u) {
                    if ((seen_mask & (uint64_t{1} << I)) != 0ULL) return;
                }
                auto& uf = serde::detail::unwrap_all(std::get<I>(refs));
                auto& df = serde::detail::unwrap_all(std::get<I>(def_refs));
                using FT = std::remove_cvref_t<decltype(uf)>;
                if constexpr (reflect::is_optional_v<FT>) {
                    if (!df.has_value()) uf.reset();
                    else uf = std::move(df);
                } else if constexpr (std::same_as<FT, std::string> ||
                                     reflect::SequenceContainerLike<FT> ||
                                     reflect::StringMapLike<FT>) {
                    if (df.empty()) uf.clear();
                    else uf = std::move(df);
                } else {
                    uf = std::move(df);
                }
            };
            (reset_one.template operator()<Is>(), ...);
        }(std::make_index_sequence<N>{});
    }
}

template <typename VecT>
void finalize_aot_vec_scope(void* raw, uint64_t, uint32_t used_len) {
    auto& vec = *static_cast<VecT*>(raw);
    if (vec.size() > used_len) vec.resize(used_len);
}

struct ErasedMapHolder {
    virtual ~ErasedMapHolder() = default;
    virtual void flush() = 0;
};

template <typename MapT>
struct TypedMapHolder final : ErasedMapHolder {
    using ScopeT = typename dialect::DirectSink<MapT>::template MapScope<MapT, false>;
    ScopeT scope;
    MapReuseScratch local_scratch{};
    bool owns_tls = false;

    TypedMapHolder(MapT& m, bool forbid_views) : scope{m, nullptr, 0u, false, forbid_views} {
        if (!m.empty()) {
            auto& tls = MapReuseScratch::tls();
            if (!tls.in_use) {
                tls.in_use = true;
                owns_tls = true;
                scope.init_reuse(tls);
            } else {
                scope.init_reuse(local_scratch);
            }
        }
    }
    ~TypedMapHolder() override {
        if (owns_tls) MapReuseScratch::tls().in_use = false;
    }
    void flush() override { scope.flush_unvisited(); }
};

inline void finalize_map_holder_scope(void* raw, uint64_t, uint32_t) {
    static_cast<ErasedMapHolder*>(raw)->flush();
}

struct SkipSectionTarget {};

struct HeaderSeg {
    StagingToken tok{};
    uint32_t scope_id = 0u;
    bool is_aot_terminal = false;
    uint32_t aot_arr_sid = 0u;
};

template <typename RootT>
class TomlDirectEngine {
public:
    TomlDirectEngine(
        std::string_view sv, size_t bom, bool forbid_views, bool validate_utf8,
        CoreStagingTree& state_tree, RootT& root_out) noexcept
        : sv_(sv), base_(sv.data()), cur_(sv.data()), end_(sv.data() + sv.size()),
          safe_end_(sv.size() >= SAFE_SHAPE_READ_MARGIN ? (sv.data() + sv.size() - SAFE_SHAPE_READ_MARGIN) : sv.data()),
          bom_(bom), forbid_views_(forbid_views), validate_utf8_(validate_utf8),
          tree_(state_tree), root_out_(root_out),
          lifetime_(forbid_views ? std::string_view{} : sv) {}

    [[nodiscard]] Result<void> run() {
        ensure_tracker(0u);
        bind_scope_once(0u, serde::detail::unwrap_all(root_out_));

        // Intra-automaton leading blank/newline skip before root statements
        TomlLexer lx{base_, cur_, end_, tree_.arena(), saw_non_ascii_};
        if (!parse_root_loop(lx)) return err_;
        finalize_all_scopes();
        if (validate_utf8_ && saw_non_ascii_) {
            size_t bad = 0;
            if (!utf8::validate(sv_, &bad))
                return Error{ErrorCode::InvalidUtf8, bom_ + bad, "invalid UTF-8 in TOML"};
        }
        return {};
    }

private:
    DirectScopeFinalizer& ensure_tracker(uint32_t sid) {
        while (trackers_.size() <= sid) trackers_.push_back(DirectScopeFinalizer{});
        return trackers_[sid];
    }

    template <typename SubT>
    void bind_scope_once(uint32_t sid, SubT& target) {
        using Clean = std::remove_cvref_t<SubT>;
        if constexpr (std::same_as<Clean, SkipSectionTarget>) {
            (void)sid; (void)target;
        } else {
            auto& tr = ensure_tracker(sid);
            if (tr.ptr != nullptr) return;
            if constexpr (reflect::ReflectableAggregate<Clean>) {
                tr.ptr = &target;
                tr.fn = &finalize_agg_scope_cold<Clean>;
            } else if constexpr (reflect::StringMapLike<Clean>) {
                auto holder = std::make_unique<TypedMapHolder<Clean>>(target, forbid_views_);
                tr.ptr = holder.get();
                tr.fn = &finalize_map_holder_scope;
                map_holders_.push_back(std::move(holder));
            }
        }
    }

    void mark_field_seen(uint32_t sid, int fidx) noexcept {
        if (fidx >= 0 && fidx < 64 && sid < trackers_.size())
            trackers_[sid].seen_mask |= (uint64_t{1} << static_cast<unsigned>(fidx));
    }

    void finalize_all_scopes() {
        for (size_t i = trackers_.size(); i > 0u; --i) {
            auto& tr = trackers_[i - 1u];
            if (tr.fn && tr.ptr) tr.fn(tr.ptr, tr.seen_mask, tr.vec_len);
        }
    }

    [[nodiscard]] bool fail_syntax(const char* msg = "invalid TOML 1.0 syntax or table definition") noexcept {
        if (err_.code == ErrorCode::Ok)
            err_ = Error{ErrorCode::InvalidSyntax, bom_ + static_cast<size_t>(cur_ - base_), msg};
        return false;
    }
    [[nodiscard]] bool fail_depth() noexcept {
        err_ = Error{ErrorCode::DepthLimitExceeded, bom_ + static_cast<size_t>(cur_ - base_), "TOML depth exceeded"};
        return false;
    }

    template <typename SubT>
    [[nodiscard]] bool try_fast_flat_section(uint32_t sid, SubT& target) {
        using Clean = std::remove_cvref_t<SubT>;
        if constexpr (!std::same_as<Clean, SkipSectionTarget> && reflect::ReflectableAggregate<Clean>) {
            if constexpr (reflect::field_count_v<Clean> > 0u && can_stamp_flat_struct<Clean>()) {
                const char* p_save = cur_;
                if (p_save >= safe_end_ || *p_save == '#' || *p_save == '[' || *p_save == '\r') return false;
                if (tree_.nodes()[sid].first != 0u) return false;
                dialect::DirectSink<Clean> ds(target, forbid_views_);
                bool matched = false;
                uint64_t local_seen = 0;
                const bool ok = ds.template enter_object<true>(0u, bom_ + static_cast<size_t>(cur_ - base_), [&](auto& scope, Error&) {
                    matched = try_decode_flat_struct_scope(
                        cur_, safe_end_, saw_non_ascii_, "", " = ", "\n", scope,
                        [&](const char*& rq, const char* lim) noexcept {
                            if (rq < lim && *rq != '\n') return false;
                            while (rq < lim && *rq == '\n') ++rq;
                            return rq == lim || *rq == '[';
                        }, end_);
                    local_seen = scope.seen_mask;
                    return matched;
                }, err_);
                if (ok && matched) {
                    ensure_tracker(sid).seen_mask |= local_seen;
                    if (cur_ < end_) {
                        constexpr auto& fnames = reflect::CompileTimeKeyMap<Clean>::kNames;
                        for (size_t fi = 0; fi < fnames.size(); ++fi) {
                            if (fi >= 64u || (local_seen & (uint64_t{1} << fi)) != 0ULL) {
                                const uint32_t aoff = tree_.arena().append(fnames[fi]);
                                (void)tree_.append_child(sid, StagingToken{aoff, static_cast<uint32_t>(fnames[fi].size()), true},
                                                         NodeKind::Int, static_cast<uint8_t>(TomlTableState::Value));
                            }
                        }
                    }
                    return true;
                }
                err_ = Error{};
                cur_ = p_save;
            }
        }
        return false;
    }

    template <typename SubT>
    [[nodiscard]] bool parse_section_statements(TomlLexer& lx, uint32_t sid, SubT& target, size_t base_depth = 0u) {
        bind_scope_once(sid, target);
        if (try_fast_flat_section(sid, target)) return true;
        for (;;) {
            if (!lx.skip_lines()) return fail_syntax();
            if (cur_ == end_ || *cur_ == '[') return true;
            if (!parse_assignment(lx, sid, target, base_depth)) return false;
            if (!lx.end_statement()) return fail_syntax();
        }
    }

    template <typename SubT>
    [[nodiscard]] bool try_fast_map_sections(uint32_t map_sid, std::string_view prefix_name, SubT& map_target) {
        using Clean = std::remove_cvref_t<SubT>;
        if constexpr (reflect::StringMapLike<Clean>) {
            if constexpr (can_stamp_flat_struct<typename Clean::mapped_type>()) {
            if (prefix_name.size() > 24u || tree_.nodes()[map_sid].first != 0u) return false;
            auto& tr = ensure_tracker(map_sid);
            auto* holder = static_cast<TypedMapHolder<Clean>*>(tr.ptr);
            if (!holder) return false;
            char pbuf[32];
            pbuf[0] = '[';
            std::memcpy(pbuf + 1u, prefix_name.data(), prefix_name.size());
            pbuf[1u + prefix_name.size()] = '.';
            const char* const before = cur_;
            if (!try_drain_keyed_struct_map(
                    cur_, safe_end_, end_, saw_non_ascii_,
                    std::string_view(pbuf, prefix_name.size() + 2u), " = ",
                    bom_, base_, holder->scope, err_)) {
                return false;
            }
            if (cur_ > before) {
                if (cur_ < end_) {
                    // Populate PathStateTable with drained map entries so subsequent sections preserve exact sealing!
                    const size_t hlen = prefix_name.size() + 2u;
                    const char* scan = before;
                    while (scan < cur_) {
                        while (scan < cur_ && *scan == '\n') ++scan;
                        if (scan >= cur_ || *scan != '[') break;
                        const char* k0 = scan + hlen;
                        const char* ke = k0;
                        while (ke < cur_ && kIdentByteLut[static_cast<uint8_t>(*ke)]) ++ke;
                        const StagingToken ktok{static_cast<uint32_t>(k0 - base_), static_cast<uint32_t>(ke - k0), false};
                        const uint32_t csid = open_toml_state_table<TomlTableState::Header>(tree_, map_sid, ktok);
                        if (!csid) { cur_ = scan; return fail_syntax("duplicate TOML table"); }
                        if constexpr (reflect::ReflectableAggregate<typename Clean::mapped_type>) {
                            constexpr size_t FN = reflect::field_count_v<typename Clean::mapped_type>;
                            constexpr uint64_t kAll = (FN >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << FN) - 1ULL);
                            auto it = map_target.find(typename Clean::key_type(std::string_view(k0, static_cast<size_t>(ke - k0))));
                            if (it != map_target.end()) {
                                bind_scope_once(csid, it->second);
                                ensure_tracker(csid).seen_mask |= kAll;
                            }
                        }
                        scan = ke + 2u;
                        while (scan < cur_) {
                            const char* nl = static_cast<const char*>(std::memchr(scan, '\n', static_cast<size_t>(cur_ - scan)));
                            if (!nl) { scan = cur_; break; }
                            scan = nl + 1u;
                            while (scan < cur_ && *scan == '\n') ++scan;
                            if (scan < cur_ && *scan == '[') break;
                        }
                    }
                }
                return true;
            }
            }
        }
        return false;
    }

    template <typename CurT, typename ContFn>
    [[nodiscard]] bool step_target(uint32_t parent_sid, const HeaderSeg& seg, CurT& raw_cur, ContFn&& cont) {
        auto& cur_obj = serde::detail::unwrap_all(raw_cur);
        using Clean = std::remove_cvref_t<decltype(cur_obj)>;
        const std::string_view ksv = tree_.view_token(seg.tok);
        const size_t koff = bom_ + (seg.tok.arena ? 0u : seg.tok.offset);

        if constexpr (std::same_as<Clean, SkipSectionTarget>) {
            SkipSectionTarget skip{};
            return cont(skip);
        } else if constexpr (reflect::is_optional_v<Clean>) {
            if (!cur_obj.has_value()) cur_obj.emplace();
            return step_target(parent_sid, seg, *cur_obj, std::forward<ContFn>(cont));
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            if constexpr (reflect::field_count_v<Clean> == 0u) {
                SkipSectionTarget skip{};
                return cont(skip);
            } else {
                bind_scope_once(parent_sid, cur_obj);
                const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(ksv, false);
                if (fidx < 0) {
                    SkipSectionTarget skip{};
                    return cont(skip);
                }
                mark_field_seen(parent_sid, fidx);
                return reflect::dispatch_field(cur_obj, fidx, [&](auto& fref, auto) -> bool {
                    return enter_member_target(seg, serde::detail::unwrap_all(fref), std::forward<ContFn>(cont));
                });
            }
        } else if constexpr (reflect::StringMapLike<Clean>) {
            bind_scope_once(parent_sid, cur_obj);
            using KeyT = typename Clean::key_type;
            using ValT = typename Clean::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!lifetime_.allows(ksv, seg.tok.arena)) {
                    err_ = Error{ErrorCode::UnbufferedEscapeInView, koff, "map key view requires retained Document"};
                    return false;
                }
            }
            auto* holder = static_cast<TypedMapHolder<Clean>*>(ensure_tracker(parent_sid).ptr);
            ValT* val_ptr = nullptr;
            if (holder && holder->scope.reuse_active) {
                bool dup = false; ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                if (ValT* vp = holder->scope.lookup_reused(ksv.data(), ksv.size(), false, dup, rv, &kp)) {
                    if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = ksv;
                    holder->scope.mark_reused_visited(rv);
                    val_ptr = vp;
                } else {
                    holder->scope.flush_unvisited();
                }
            }
            if (!val_ptr) {
                if (holder && holder->scope.sc) holder->scope.sc->cached_map = nullptr;
                const KeyT kobj(ksv);
                if constexpr (requires { cur_obj.try_emplace(kobj); }) {
                    auto [it, _] = cur_obj.try_emplace(kobj);
                    val_ptr = &it->second;
                } else {
                    val_ptr = &cur_obj[kobj];
                }
            }
            return enter_member_target(seg, serde::detail::unwrap_all(*val_ptr), std::forward<ContFn>(cont));
        } else {
            err_ = Error{ErrorCode::TypeMismatch, koff, "expected table/object target in TOML path"};
            return false;
        }
    }

    template <typename MemberT, typename ContFn>
    [[nodiscard]] bool enter_member_target(const HeaderSeg& seg, MemberT& member, ContFn&& cont) {
        using MC = std::remove_cvref_t<MemberT>;
        const size_t koff = bom_ + (seg.tok.arena ? 0u : seg.tok.offset);
        if constexpr (std::same_as<MC, SkipSectionTarget>) {
            return cont(member);
        } else if constexpr (reflect::is_optional_v<MC>) {
            if (!member.has_value()) member.emplace();
            return enter_member_target(seg, serde::detail::unwrap_all(*member), std::forward<ContFn>(cont));
        } else if (seg.is_aot_terminal) {
            if constexpr (reflect::SequenceContainerLike<MC> && !reflect::is_byte_vector_v<MC>) {
                const uint32_t arr_sid = tree_.nodes()[seg.scope_id].first ? seg.scope_id : seg.scope_id;
                (void)arr_sid;
                // Parent array node ID is stored in seg.aot_array_sid (or we track on array ptr!)
                auto& atr = ensure_tracker(seg.aot_arr_sid);
                if (!atr.ptr) {
                    atr.ptr = &member;
                    atr.fn = &finalize_aot_vec_scope<MC>;
                    atr.vec_len = 0u;
                }
                const uint32_t idx = atr.vec_len++;
                if (idx < member.size()) {
                    return cont(serde::detail::unwrap_all(member[idx]));
                }
                member.emplace_back();
                return cont(serde::detail::unwrap_all(member.back()));
            } else {
                err_ = Error{ErrorCode::TypeMismatch, koff, "expected sequence container for TOML [[array_of_tables]]"};
                return false;
            }
        } else if constexpr (reflect::SequenceContainerLike<MC> && !reflect::is_byte_vector_v<MC>) {
            // Implicit traversal through last element of an already-opened [[aot]]!
            auto& atr = ensure_tracker(seg.aot_arr_sid);
            if (seg.aot_arr_sid != 0u && atr.vec_len > 0u && atr.vec_len <= member.size()) {
                return cont(serde::detail::unwrap_all(member[atr.vec_len - 1u]));
            }
            err_ = Error{ErrorCode::TypeMismatch, koff, "expected object, got sequence in TOML table path"};
            return false;
        } else if constexpr (reflect::ReflectableAggregate<MC> || reflect::StringMapLike<MC>) {
            bind_scope_once(seg.scope_id, member);
            return cont(member);
        } else {
            err_ = Error{ErrorCode::TypeMismatch, koff, "TOML table path collides with scalar C++ member"};
            return false;
        }
    }

    template <typename CurT>
    [[nodiscard]] bool dispatch_header_path(
        TomlLexer& lx, const HeaderSeg* segs, size_t nsegs, size_t idx, uint32_t parent_sid, CurT& cur_target) {
        if (idx == nsegs) {
            return parse_section_statements(lx, parent_sid, cur_target, nsegs);
        }
        return step_target(parent_sid, segs[idx], cur_target, [&](auto& next_target) -> bool {
            return dispatch_header_path(lx, segs, nsegs, idx + 1u, segs[idx].scope_id, next_target);
        });
    }

    [[nodiscard]] bool parse_root_loop(TomlLexer& lx) {
        auto& root_clean = serde::detail::unwrap_all(root_out_);
        if (!parse_section_statements(lx, 0u, root_clean, 0u)) return false;

        while (cur_ < end_) {
            using RootAgg = std::remove_cvref_t<decltype(root_clean)>;
            if constexpr (!std::same_as<RootAgg, SkipSectionTarget> && reflect::ReflectableAggregate<RootAgg>) {
                if constexpr (reflect::field_count_v<RootAgg> > 0u) {
                if (static_cast<size_t>(end_ - cur_) > 4u && cur_[0] == '[' && cur_[1] != '[') {
                    const char* s0 = cur_ + 1u;
                    const char* q = s0;
                    while (q < end_ && kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                    if (q > s0 && q < end_ && *q == '.') {
                        const std::string_view pfx(s0, static_cast<size_t>(q - s0));
                        const int fidx = reflect::CompileTimeKeyMap<RootAgg>::lookup(pfx, false);
                        if (fidx >= 0) {
                            bool batch_ran = false;
                            bool batch_err = false;
                            (void)reflect::dispatch_field(root_clean, fidx, [&](auto& fref, auto) -> bool {
                                auto& mf = serde::detail::unwrap_all(fref);
                                using MFC = std::remove_cvref_t<decltype(mf)>;
                                if constexpr (reflect::StringMapLike<MFC>) {
                                    if constexpr (can_stamp_flat_struct<typename MFC::mapped_type>()) {
                                        const StagingToken ptok{static_cast<uint32_t>(s0 - base_), static_cast<uint32_t>(q - s0), false};
                                        const uint32_t msid = open_toml_state_table<TomlTableState::Implicit>(tree_, 0u, ptok);
                                        if (msid != 0u) {
                                            mark_field_seen(0u, fidx);
                                            bind_scope_once(msid, mf);
                                            const char* before = cur_;
                                            if (!try_fast_map_sections(msid, pfx, mf) && err_.code != ErrorCode::Ok) {
                                                batch_err = true;
                                            } else if (cur_ > before) {
                                                batch_ran = true;
                                            }
                                        }
                                    }
                                }
                                return true;
                            });
                            if (batch_err) return false;
                            if (batch_ran) {
                                if (!lx.skip_lines()) return fail_syntax();
                                continue;
                            }
                        }
                    }
                }
                }
            }

            if (!lx.skip_lines()) return fail_syntax();
            if (cur_ == end_) break;
            if (*cur_ != '[') return fail_syntax();
            ++cur_;
            const bool is_aot = (cur_ < end_ && *cur_ == '[') && (++cur_, true);
            lx.spaces();

            flexser::detail::SmallStack<HeaderSeg, 32> segs;
            uint32_t parent = 0u;
            size_t depth1 = 1u;
            StagingToken key{};
            if (!lx.read_key(key)) return fail_syntax();
            while (lx.take('.')) {
                if (++depth1 > 256u) return fail_depth();
                const auto pr = tree_.probe_key(parent, key);
                const uint32_t aot_arr = (pr.child && static_cast<TomlTableState>(tree_.nodes()[pr.child].state) == TomlTableState::ArrayOfTables)
                    ? pr.child : 0u;
                const uint32_t next_p = open_toml_state_table<TomlTableState::Implicit>(tree_, parent, key);
                if (!next_p) return fail_syntax();
                if (!segs.push_checked(HeaderSeg{key, next_p, false, aot_arr}, 257u)) return fail_depth();
                parent = next_p;
                lx.spaces();
                if (!lx.read_key(key)) return fail_syntax();
            }
            if (!lx.take(']') || (is_aot && !lx.take(']')) || !lx.end_statement()) return fail_syntax();

            uint32_t leaf_sid = 0u;
            uint32_t aot_arr_sid = 0u;
            if (is_aot) {
                aot_arr_sid = open_toml_state_table<TomlTableState::ArrayOfTables>(tree_, parent, key);
                if (!aot_arr_sid) return fail_syntax();
                leaf_sid = tree_.append_child(aot_arr_sid, {}, NodeKind::Object, static_cast<uint8_t>(TomlTableState::Header));
            } else {
                leaf_sid = open_toml_state_table<TomlTableState::Header>(tree_, parent, key);
                if (!leaf_sid) return fail_syntax();
            }
            if (!segs.push_checked(HeaderSeg{key, leaf_sid, is_aot, aot_arr_sid}, 257u)) return fail_depth();

            if (!dispatch_header_path(lx, segs.data(), segs.size(), 0u, 0u, root_clean)) return false;
        }
        return true;
    }

    template <typename CurT>
    [[nodiscard]] bool parse_assignment(TomlLexer& lx, uint32_t parent_sid, CurT& cur_target, size_t depth) {
        if (depth + 1u > 256u) return fail_depth();
        StagingToken key{};
        if (!lx.read_key(key)) return fail_syntax();
        if (lx.take('.')) {
            const auto pr = tree_.probe_key(parent_sid, key);
            if (pr.child && static_cast<TomlTableState>(tree_.nodes()[pr.child].state) == TomlTableState::ArrayOfTables)
                return fail_syntax();
            const uint32_t next_sid = open_toml_state_table<TomlTableState::Dotted>(tree_, parent_sid, key);
            if (!next_sid) return fail_syntax();
            lx.spaces();
            const HeaderSeg dseg{key, next_sid, false, 0u};
            return step_target(parent_sid, dseg, cur_target, [&](auto& sub_t) {
                return parse_assignment(lx, next_sid, sub_t, depth + 1u);
            });
        }
        if (!lx.take('=')) return fail_syntax();
        const auto pr = tree_.probe_key(parent_sid, key);
        if (pr.child != 0u) return fail_syntax("duplicate TOML key");

        auto& clean_cur = serde::detail::unwrap_all(cur_target);
        using Clean = std::remove_cvref_t<decltype(clean_cur)>;
        const std::string_view ksv = tree_.view_token(key);
        const size_t koff = bom_ + (key.arena ? 0u : key.offset);

        if constexpr (std::same_as<Clean, SkipSectionTarget>) {
            SkipSectionTarget skip{};
            return parse_value(lx, parent_sid, key, skip, depth + 1u, pr.slot, pr.hash);
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            if constexpr (reflect::field_count_v<Clean> == 0u) {
                SkipSectionTarget skip{};
                return parse_value(lx, parent_sid, key, skip, depth + 1u, pr.slot, pr.hash);
            } else {
                bind_scope_once(parent_sid, clean_cur);
                const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(ksv, false);
                if (fidx < 0) {
                    SkipSectionTarget skip{};
                    return parse_value(lx, parent_sid, key, skip, depth + 1u, pr.slot, pr.hash);
                }
                mark_field_seen(parent_sid, fidx);
                return reflect::dispatch_field(clean_cur, fidx, [&](auto& fref, auto) {
                    return parse_value(lx, parent_sid, key, serde::detail::unwrap_all(fref), depth + 1u, pr.slot, pr.hash);
                });
            }
        } else if constexpr (reflect::StringMapLike<Clean>) {
            bind_scope_once(parent_sid, clean_cur);
            using KeyT = typename Clean::key_type;
            using ValT = typename Clean::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!lifetime_.allows(ksv, key.arena)) {
                    err_ = Error{ErrorCode::UnbufferedEscapeInView, koff, "map key view requires retained Document"};
                    return false;
                }
            }
            auto* holder = static_cast<TypedMapHolder<Clean>*>(ensure_tracker(parent_sid).ptr);
            ValT* vp = nullptr;
            if (holder && holder->scope.reuse_active) {
                bool dup = false; ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                if (ValT* hit = holder->scope.lookup_reused(ksv.data(), ksv.size(), false, dup, rv, &kp)) {
                    if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = ksv;
                    holder->scope.mark_reused_visited(rv);
                    vp = hit;
                } else holder->scope.flush_unvisited();
            }
            if (!vp) {
                if (holder && holder->scope.sc) holder->scope.sc->cached_map = nullptr;
                const KeyT kobj(ksv);
                if constexpr (requires { clean_cur.try_emplace(kobj); }) {
                    auto [it, ins] = clean_cur.try_emplace(kobj);
                    if (!ins) it->second = ValT{};
                    vp = &it->second;
                } else {
                    vp = &clean_cur[kobj];
                    *vp = ValT{};
                }
            }
            return parse_value(lx, parent_sid, key, serde::detail::unwrap_all(*vp), depth + 1u, pr.slot, pr.hash);
        } else {
            err_ = Error{ErrorCode::TypeMismatch, koff, "cannot assign TOML key into scalar target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t attach_state_node(
        uint32_t parent, StagingToken key, NodeKind kind, TomlTableState st, size_t hint_slot, uint64_t hint_hash) {
        if (tree_.nodes()[parent].kind == NodeKind::Object && hint_slot != CoreStagingTree::kUnprobed) {
            const uint32_t id = tree_.link_raw(parent, key, kind, static_cast<uint8_t>(st));
            tree_.register_indexed_child(parent, id, hint_slot, hint_hash);
            return id;
        }
        return tree_.append_child(parent, key, kind, static_cast<uint8_t>(st));
    }

    template <typename ValT>
    [[nodiscard]] bool parse_value(
        TomlLexer& lx, uint32_t parent_sid, StagingToken key, ValT& raw_val, size_t depth,
        size_t hint_slot = CoreStagingTree::kUnprobed, uint64_t hint_hash = 0) {
        if (depth > 256u) return fail_depth();
        auto& val_out = serde::detail::unwrap_all(raw_val);
        using Clean = std::remove_cvref_t<decltype(val_out)>;

        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            if (!parse_value(lx, parent_sid, key, inner, depth, hint_slot, hint_hash)) return false;
            val_out = std::move(inner);
            return true;
        } else {
            lx.spaces();
            if (cur_ == end_) {
                err_ = Error{ErrorCode::UnexpectedEof, bom_ + static_cast<size_t>(cur_ - base_), "unexpected EOF in TOML value"};
                return false;
            }
            const size_t voff = bom_ + static_cast<size_t>(cur_ - base_);
            const char ch = *cur_;
            if (ch == '"' || ch == '\'') {
                StagingToken text{};
                if (!lx.read_string(text, true)) return fail_syntax();
                (void)attach_state_node(parent_sid, key, NodeKind::String, TomlTableState::Value, hint_slot, hint_hash);
                if constexpr (std::same_as<Clean, SkipSectionTarget>) return true;
                else return serde::detail::decode_scalar_leaf(
                    NodeKind::String, tree_.view_token(text), text.arena, voff, false, val_out, lifetime_, err_);
            }
            if (ch == '[') {
                ++cur_;
                const uint32_t arr_sid = attach_state_node(parent_sid, key, NodeKind::Array, TomlTableState::Value, hint_slot, hint_hash);
                if (!lx.skip_lines()) return fail_syntax();
                if constexpr (std::same_as<Clean, SkipSectionTarget>) {
                    while (!lx.take(']')) {
                        SkipSectionTarget elem_skip{};
                        if (!parse_value(lx, arr_sid, {}, elem_skip, depth + 1u) || !lx.skip_lines()) return false;
                        if (lx.take(']')) return true;
                        if (!lx.take(',') || !lx.skip_lines()) return fail_syntax();
                    }
                    return true;
                } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
                    val_out.clear();
                    while (!lx.take(']')) {
                        typename Clean::value_type elem{};
                        if (!parse_value(lx, arr_sid, {}, elem, depth + 1u) || !lx.skip_lines()) return false;
                        val_out.push_back(std::move(elem));
                        if (lx.take(']')) return true;
                        if (!lx.take(',') || !lx.skip_lines()) return fail_syntax();
                    }
                    return true;
                } else if constexpr (reflect::is_std_array_v<Clean>) {
                    constexpr size_t N = std::tuple_size_v<Clean>;
                    size_t idx = 0;
                    while (!lx.take(']')) {
                        if (idx >= N) { err_ = Error{ErrorCode::TypeMismatch, voff, "fixed std::array length exceeded"}; return false; }
                        if (!parse_value(lx, arr_sid, {}, val_out[idx++], depth + 1u) || !lx.skip_lines()) return false;
                        if (lx.take(']')) break;
                        if (!lx.take(',') || !lx.skip_lines()) return fail_syntax();
                    }
                    if (idx != N) { err_ = Error{ErrorCode::TypeMismatch, voff, "fixed std::array length mismatch"}; return false; }
                    return true;
                } else {
                    err_ = Error{ErrorCode::TypeMismatch, voff, "expected sequence target for TOML array"};
                    return false;
                }
            }
            if (ch == '{') {
                ++cur_;
                const uint32_t tbl_sid = attach_state_node(parent_sid, key, NodeKind::Object, TomlTableState::Inline, hint_slot, hint_hash);
                if constexpr (std::same_as<Clean, SkipSectionTarget> || reflect::ReflectableAggregate<Clean> || reflect::StringMapLike<Clean>) {
                    bind_scope_once(tbl_sid, val_out);
                    lx.spaces();
                    if (lx.take('}')) return true;
                    for (;;) {
                        if (!parse_assignment(lx, tbl_sid, val_out, depth)) return false;
                        lx.spaces();
                        if (lx.take('}')) return true;
                        if (!lx.take(',')) return fail_syntax();
                        lx.spaces();
                    }
                } else {
                    err_ = Error{ErrorCode::TypeMismatch, voff, "expected struct or map target for TOML inline table"};
                    return false;
                }
            }
            StagingToken text{};
            NodeKind kind = NodeKind::Null;
            if (!lx.read_unquoted_scalar(text, kind)) return fail_syntax();
            (void)attach_state_node(parent_sid, key, kind, TomlTableState::Value, hint_slot, hint_hash);
            if constexpr (std::same_as<Clean, SkipSectionTarget>) return true;
            else return serde::detail::decode_scalar_leaf(
                kind, tree_.view_token(text), false, voff, false, val_out, lifetime_, err_);
        }
    }

    std::string_view sv_;
    const char* base_ = nullptr;
    const char* cur_ = nullptr;
    const char* end_ = nullptr;
    const char* safe_end_ = nullptr;
    size_t bom_ = 0;
    bool forbid_views_ = false;
    bool validate_utf8_ = true;
    bool saw_non_ascii_ = false;
    CoreStagingTree& tree_;
    RootT& root_out_;
    serde::detail::ViewLifetime lifetime_;
    PodBuffer<DirectScopeFinalizer> trackers_{};
    std::vector<std::unique_ptr<ErasedMapHolder>> map_holders_{};
    Error err_{};
};

template <typename T>
[[nodiscard]] bool try_drain_toml_direct(
    std::string_view sv, size_t bom, bool forbid_views, bool validate_utf8,
    T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        if constexpr (reflect::field_count_v<Clean> > 0u && reflect::field_count_v<Clean> <= 64u) {
        const auto win = dsl::SafeInputWindow<core::SAFE_SHAPE_READ_MARGIN>::from_stripped(sv, bom);
        const char* const base = win.base;
        const char* const end = win.end;
        const char* const safe_end = win.safe_end;
        const char* p = base;
        while (p < end && *p == '\n') ++p;
        if (p >= end) return false;

        bool saw_non_ascii = false;
        bool deopt = false;
        dialect::DirectSink<T> sink(out, forbid_views);

        auto check_utf8 = [&]() noexcept -> bool {
            if (!validate_utf8 || !saw_non_ascii) return true;
            size_t bad = 0;
            if (!utf8::validate(sv, &bad)) {
                err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
                return false;
            }
            return true;
        };

        if (*p != '[') {
            bool matched = false;
            const bool ok = sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error&) {
                matched = core::try_decode_flat_struct_scope(
                    p, safe_end, saw_non_ascii, "", " = ", "\n", root_obj,
                    [&](const char*& q, const char* lim) noexcept {
                        while (q < lim && *q == '\n') ++q;
                        return q == lim;
                    }, end);
                return matched;
            }, err);
            if (!ok || !matched || p != end) return false;
            if (!check_utf8()) { hard_err = true; return false; }
            return true;
        }

        uint64_t seen_root_mask = 0ULL;
        const bool ok = sink.template enter_object<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& root_obj, Error& re) -> bool {
            while (p < end) {
                while (p < end && *p == '\n') ++p;
                if (p >= end) break;
                if (static_cast<size_t>(end - p) < 4u || *p != '[') { deopt = true; return false; }
                const size_t hdr_off = bom + static_cast<size_t>(p - base);

                if (p[1] == '[') {
                    const char* const s0 = p + 2u;
                    const char* q = s0;
                    while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                    const auto slen = static_cast<size_t>(q - s0);
                    if (slen == 0u || slen > 22u || static_cast<size_t>(end - q) < 3u || q[0] != ']' || q[1] != ']' || q[2] != '\n') {
                        deopt = true; return false;
                    }
                    const std::string_view name(s0, slen);
                    const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(name, false);
                    if (fidx < 0 || (seen_root_mask & (1ULL << fidx)) != 0ULL) { deopt = true; return false; }
                    seen_root_mask |= (1ULL << fidx);
                    p = q + 3u;
                    char aot_hdr[32];
                    aot_hdr[0] = '['; aot_hdr[1] = '[';
                    std::memcpy(aot_hdr + 2u, s0, slen);
                    aot_hdr[2u + slen] = ']'; aot_hdr[3u + slen] = ']'; aot_hdr[4u + slen] = '\n';
                    const size_t aot_hlen = slen + 5u;

                    bool sec_done = false;
                    const dialect::StringToken ktok{name, dialect::StringOrigin::InputBorrowed, hdr_off + 2u};
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_array<false>(0u, hdr_off, [&](auto& arr, Error&) {
                            sec_done = core::try_drain_shaped_struct_seq(
                                p, safe_end, saw_non_ascii, "", " = ", "\n", arr,
                                [&](const char*& rq, const char* lim) noexcept -> core::ShapedSeqStep {
                                    if (rq < lim && *rq != '\n') return core::ShapedSeqStep::Stop;
                                    while (rq < lim && *rq == '\n') ++rq;
                                    if (rq == lim) return core::ShapedSeqStep::FinishedContainer;
                                    if (static_cast<size_t>(lim - rq) >= aot_hlen &&
                                        std::memcmp(rq, aot_hdr, aot_hlen) == 0) [[likely]] {
                                        rq += aot_hlen;
                                        return core::ShapedSeqStep::Continue;
                                    }
                                    return (*rq == '[') ? core::ShapedSeqStep::FinishedContainer : core::ShapedSeqStep::Stop;
                                }, end);
                            return sec_done;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !sec_done) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                    continue;
                }

                const char* const s0_start = p + 1u;
                const char* q = s0_start;
                while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                const auto s0_len = static_cast<size_t>(q - s0_start);
                if (s0_len == 0u || s0_len > 24u || q >= end) { deopt = true; return false; }
                const std::string_view s0(s0_start, s0_len);
                const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(s0, false);
                if (fidx < 0 || (seen_root_mask & (1ULL << fidx)) != 0ULL) { deopt = true; return false; }
                seen_root_mask |= (1ULL << fidx);
                const dialect::StringToken ktok{s0, dialect::StringOrigin::InputBorrowed, hdr_off + 1u};

                if (*q == '.') {
                    const char* const s1 = ++q;
                    while (q < end && core::kIdentByteLut[static_cast<uint8_t>(*q)]) ++q;
                    if (q == s1 || static_cast<size_t>(end - q) < 2u || q[0] != ']' || q[1] != '\n') { deopt = true; return false; }
                    bool map_ok = false;
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) -> bool {
                        using SubTarget = std::remove_cvref_t<typename std::remove_cvref_t<decltype(sub_sink)>::target_type>;
                        if constexpr (!std::is_void_v<SubTarget> && reflect::StringMapLike<SubTarget>) {
                            char pbuf[32];
                            pbuf[0] = '[';
                            std::memcpy(pbuf + 1u, s0.data(), s0_len);
                            pbuf[1u + s0_len] = '.';
                            const char* const before_map = p;
                            const bool r = sub_sink.template enter_object<false>(0u, hdr_off, [&](auto& map_scope, Error& me) {
                                return core::try_drain_keyed_struct_map(
                                    p, safe_end, end, saw_non_ascii, std::string_view(pbuf, s0_len + 2u), " = ", bom, base, map_scope, me);
                            }, se);
                            map_ok = r && (p > before_map);
                            return r;
                        }
                        deopt = true;
                        return false;
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !map_ok) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                } else if (static_cast<size_t>(end - q) >= 2u && q[0] == ']' && q[1] == '\n') {
                    p = q + 2u;
                    bool sec_ok = false;
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_object<false>(0u, hdr_off, [&](auto& sub_obj, Error&) {
                            sec_ok = core::try_decode_flat_struct_scope(
                                p, safe_end, saw_non_ascii, "", " = ", "\n", sub_obj,
                                [&](const char*& rq, const char* lim) noexcept {
                                    if (rq < lim && *rq != '\n') return false;
                                    while (rq < lim && *rq == '\n') ++rq;
                                    return rq == lim || *rq == '[';
                                }, end);
                            return sec_ok;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !sec_ok) { if (re.code == ErrorCode::Ok) deopt = true; return false; }
                } else {
                    deopt = true;
                    return false;
                }
            }
            return p == end;
        }, err);

        if (!ok) {
            if (!deopt && err.code != ErrorCode::Ok) hard_err = true;
            return false;
        }
        if (!check_utf8()) { hard_err = true; return false; }
        return true;
        }
    }
    return false;
}

template <typename T>
[[nodiscard]] Result<void> read_toml_direct(
    std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    bool hard_err = false;
    Error fast_err{};
    if (try_drain_toml_direct(sv, bom, forbid_views, validate_utf8, out, hard_err, fast_err)) return {};
    if (hard_err) return fast_err;
    StringArena arena{};
    auto& scratch = CoreStagingTree::tls_scratch();
    CoreStagingTree state_tree(sv, arena, scratch, NodeKind::Object, static_cast<uint8_t>(TomlTableState::Header));
    TomlDirectEngine<T> engine(sv, bom, forbid_views, validate_utf8, state_tree, out);
    auto res = engine.run();
    scratch.trim_if_huge();
    return res;
}

template <typename T>
[[nodiscard]] Result<void> read_ini_direct(
    std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8) {
    // Single-pass INI direct deserialization over active section path + DirectScopeFinalizer
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    if (validate_utf8) {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in INI"};
    }
    StringArena arena{};
    auto& scratch = CoreStagingTree::tls_scratch();
    CoreStagingTree tree(sv, arena, scratch, NodeKind::Object);
    serde::detail::ViewLifetime lifetime{forbid_views ? std::string_view{} : sv};

    PodBuffer<DirectScopeFinalizer> trackers{};
    std::vector<std::unique_ptr<ErasedMapHolder>> map_holders{};
    auto ensure_tr = [&](uint32_t sid) -> DirectScopeFinalizer& {
        while (trackers.size() <= sid) trackers.push_back(DirectScopeFinalizer{});
        return trackers[sid];
    };
    auto bind_once = [&](uint32_t sid, auto& target) {
        using Clean = std::remove_cvref_t<decltype(target)>;
        if constexpr (!std::same_as<Clean, SkipSectionTarget>) {
            auto& tr = ensure_tr(sid);
            if (tr.ptr != nullptr) return;
            if constexpr (reflect::ReflectableAggregate<Clean>) {
                tr.ptr = &target; tr.fn = &finalize_agg_scope_cold<Clean>;
            } else if constexpr (reflect::StringMapLike<Clean>) {
                auto h = std::make_unique<TypedMapHolder<Clean>>(target, forbid_views);
                tr.ptr = h.get(); tr.fn = &finalize_map_holder_scope;
                map_holders.push_back(std::move(h));
            }
        }
    };

    auto& root_clean = serde::detail::unwrap_all(out);
    bind_once(0u, root_clean);

    auto resolve_key = [&](std::string_view key, char quote, StagingToken& out_tok, Error& err) -> bool {
        if (quote == '"' && key.find('\\') != std::string_view::npos) {
            uint32_t offset = 0;
            char* dst = arena.alloc_raw(key.size(), offset);
            size_t len = 0;
            if (!escape::unescape_backslash_into(key.data(), key.size(), dst, len, true)) {
                err = Error{ErrorCode::InvalidEscape, static_cast<size_t>(key.data() - sv.data()), "invalid quoted INI key escape"};
                return false;
            }
            arena.commit_used(offset, len);
            out_tok = StagingToken{offset, static_cast<uint32_t>(len), true};
            return true;
        }
        out_tok = StagingToken{static_cast<uint32_t>(key.data() - sv.data()), static_cast<uint32_t>(key.size()), false};
        return true;
    };

    auto assign_at_path = [&](auto&& self, const HeaderSeg* segs, size_t nsegs, size_t idx, uint32_t sid,
                              auto& cur_obj_raw, const StagingToken& ktok, NodeKind vkind,
                              std::string_view vsv, bool varena, size_t voff, Error& err) -> bool {
        auto& cur_obj = serde::detail::unwrap_all(cur_obj_raw);
        using Clean = std::remove_cvref_t<decltype(cur_obj)>;
        if constexpr (std::same_as<Clean, SkipSectionTarget>) return true;
        else if constexpr (reflect::is_optional_v<Clean>) {
            if (!cur_obj.has_value()) cur_obj.emplace();
            return self(self, segs, nsegs, idx, sid, *cur_obj, ktok, vkind, vsv, varena, voff, err);
        } else if (idx < nsegs) {
            const auto& seg = segs[idx];
            const std::string_view sk = tree.view_token(seg.tok);
            const size_t sk_off = bom + (seg.tok.arena ? 0u : seg.tok.offset);
            if constexpr (reflect::ReflectableAggregate<Clean>) {
                if constexpr (reflect::field_count_v<Clean> == 0u) return true;
                else {
                    bind_once(sid, cur_obj);
                    const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(sk, false);
                    if (fidx < 0) return true;
                    if (fidx < 64) ensure_tr(sid).seen_mask |= (uint64_t{1} << static_cast<unsigned>(fidx));
                    return reflect::dispatch_field(cur_obj, fidx, [&](auto& fref, auto) {
                        return self(self, segs, nsegs, idx + 1u, seg.scope_id, fref, ktok, vkind, vsv, varena, voff, err);
                    });
                }
            } else if constexpr (reflect::StringMapLike<Clean>) {
                bind_once(sid, cur_obj);
                using KeyT = typename Clean::key_type;
                if constexpr (std::same_as<KeyT, std::string_view>) {
                    if (!lifetime.allows(sk, seg.tok.arena)) {
                        err = Error{ErrorCode::UnbufferedEscapeInView, sk_off, "INI key view requires retained Document"};
                        return false;
                    }
                }
                auto* holder = static_cast<TypedMapHolder<Clean>*>(ensure_tr(sid).ptr);
                typename Clean::mapped_type* vp = nullptr;
                if (holder && holder->scope.reuse_active) {
                    bool dup = false; ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                    if (auto* hit = holder->scope.lookup_reused(sk.data(), sk.size(), false, dup, rv, &kp)) {
                        if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = sk;
                        holder->scope.mark_reused_visited(rv); vp = hit;
                    } else holder->scope.flush_unvisited();
                }
                if (!vp) {
                    if (holder && holder->scope.sc) holder->scope.sc->cached_map = nullptr;
                    auto [it, _] = cur_obj.try_emplace(KeyT(sk));
                    vp = &it->second;
                }
                return self(self, segs, nsegs, idx + 1u, seg.scope_id, *vp, ktok, vkind, vsv, varena, voff, err);
            } else {
                err = Error{ErrorCode::TypeMismatch, sk_off, "INI section collides with scalar target"};
                return false;
            }
        } else {
            const std::string_view fk = tree.view_token(ktok);
            const size_t fk_off = bom + (ktok.arena ? 0u : ktok.offset);
            if constexpr (reflect::ReflectableAggregate<Clean>) {
                if constexpr (reflect::field_count_v<Clean> == 0u) return true;
                else {
                    bind_once(sid, cur_obj);
                    const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(fk, false);
                    if (fidx < 0) return true;
                    if (fidx < 64) ensure_tr(sid).seen_mask |= (uint64_t{1} << static_cast<unsigned>(fidx));
                    return reflect::dispatch_field(cur_obj, fidx, [&](auto& fref, auto) {
                        return serde::detail::decode_scalar_leaf(vkind, vsv, varena, voff, false, fref, lifetime, err);
                    });
                }
            } else if constexpr (reflect::StringMapLike<Clean>) {
                bind_once(sid, cur_obj);
                using KeyT = typename Clean::key_type;
                if constexpr (std::same_as<KeyT, std::string_view>) {
                    if (!lifetime.allows(fk, ktok.arena)) {
                        err = Error{ErrorCode::UnbufferedEscapeInView, fk_off, "INI key view requires retained Document"};
                        return false;
                    }
                }
                auto* holder = static_cast<TypedMapHolder<Clean>*>(ensure_tr(sid).ptr);
                typename Clean::mapped_type* vp = nullptr;
                if (holder && holder->scope.reuse_active) {
                    bool dup = false; ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                    if (auto* hit = holder->scope.lookup_reused(fk.data(), fk.size(), false, dup, rv, &kp)) {
                        if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = fk;
                        holder->scope.mark_reused_visited(rv); vp = hit;
                    } else holder->scope.flush_unvisited();
                }
                if (!vp) {
                    if (holder && holder->scope.sc) holder->scope.sc->cached_map = nullptr;
                    auto [it, _] = cur_obj.try_emplace(KeyT(fk));
                    vp = &it->second;
                }
                return serde::detail::decode_scalar_leaf(vkind, vsv, varena, voff, false, *vp, lifetime, err);
            } else {
                err = Error{ErrorCode::TypeMismatch, fk_off, "INI key assignment into scalar target"};
                return false;
            }
        }
    };

    flexser::detail::SmallStack<HeaderSeg, 32> active_path;
    uint32_t cur_sec = 0u;
    size_t pos = 0;
    Error err{};
    while (pos < sv.size()) {
        const size_t rel = simd::find_byte(sv.data() + pos, sv.size() - pos, '\n');
        const size_t line_end = pos + rel;
        auto line = num::trim_ascii(sv.substr(pos, rel));
        const size_t begin = pos;
        pos = (line_end < sv.size()) ? (line_end + 1u) : sv.size();
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.find('\0') != std::string_view::npos) {
            scratch.trim_if_huge();
            return Error{ErrorCode::InvalidSyntax, bom + begin, "NUL in INI"};
        }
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
            if (bracket == std::string_view::npos || bracket == 1u) {
                scratch.trim_if_huge(); return Error{ErrorCode::InvalidSyntax, bom + begin, "invalid INI section"};
            }
            const auto path = num::trim_ascii(line.substr(1u, bracket - 1u));
            if (path.empty()) { scratch.trim_if_huge(); return Error{ErrorCode::InvalidSyntax, bom + begin, "empty INI section"}; }
            active_path.clear();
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
                if (seg.empty()) {
                    scratch.trim_if_huge();
                    return Error{ErrorCode::InvalidSyntax, static_cast<size_t>(path.data() - sv.data()), "empty INI section segment"};
                }
                if (++depth > 256u) {
                    scratch.trim_if_huge();
                    return Error{ErrorCode::DepthLimitExceeded, static_cast<size_t>(path.data() - sv.data()), "INI section depth exceeded"};
                }
                StagingToken tok{};
                if (!resolve_key(seg, sq, tok, err)) { scratch.trim_if_huge(); return err; }
                auto probe = tree.probe_key(parent, tok);
                if (probe.child != 0u) {
                    if (tree.nodes()[probe.child].kind != NodeKind::Object) {
                        scratch.trim_if_huge();
                        return Error{ErrorCode::InvalidSyntax, bom + begin, "INI section collides with scalar key"};
                    }
                    parent = probe.child;
                } else parent = tree.append_child(parent, tok, NodeKind::Object);
                (void)active_path.push_checked(HeaderSeg{tok, parent, false, 0u}, 257u);
                p = dot + 1u;
            }
            cur_sec = parent;
            continue;
        }
        if (quote || sep == std::string_view::npos) {
            scratch.trim_if_huge(); return Error{ErrorCode::InvalidSyntax, bom + begin, "invalid INI assignment"};
        }
        auto key = num::trim_ascii(line.substr(0, sep));
        if (key.empty()) { scratch.trim_if_huge(); return Error{ErrorCode::InvalidSyntax, bom + begin, "empty INI key"}; }
        const bool qk = key.size() >= 2u && (key.front() == '"' || key.front() == '\'') && key.back() == key.front();
        StagingToken tok{};
        if (!(qk ? resolve_key(key.substr(1u, key.size() - 2u), key.front(), tok, err) : resolve_key(key, '\0', tok, err))) {
            scratch.trim_if_huge(); return err;
        }
        auto value = num::trim_ascii(line.substr(sep + 1u));
        NodeKind kind = NodeKind::String;
        bool in_arena = false;
        size_t val_off = bom + (value.empty() ? begin : static_cast<size_t>(value.data() - sv.data()));
        if (value.size() >= 2u && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
            const char vq = value.front();
            value = value.substr(1u, value.size() - 2u);
            ++val_off;
            if (vq == '"' && value.find('\\') != std::string_view::npos) {
                uint32_t voff = 0;
                char* dst = arena.alloc_raw(value.size() + 4u, voff);
                size_t decoded = 0;
                if (!escape::unescape_backslash_into(value.data(), value.size(), dst, decoded, false)) {
                    scratch.trim_if_huge(); return Error{ErrorCode::InvalidEscape, val_off - 1u, "invalid INI escape"};
                }
                arena.commit_used(voff, decoded);
                value = arena.view(voff, static_cast<uint32_t>(decoded));
                in_arena = true;
            }
        } else if (!value.empty()) kind = flexser::detail::cfg::bare_config_kind(value);

        auto probe = tree.probe_key(cur_sec, tok);
        if (probe.child && tree.nodes()[probe.child].kind == NodeKind::Object) {
            scratch.trim_if_huge(); return Error{ErrorCode::InvalidSyntax, bom + begin, "INI key collides with section"};
        }
        if (!probe.child) (void)tree.append_child(cur_sec, tok, kind);

        if (active_path.size() <= 16u) {
            if (!assign_at_path(assign_at_path, active_path.data(), active_path.size(), 0u, 0u, root_clean,
                                tok, kind, value, in_arena, val_off, err)) {
                scratch.trim_if_huge(); return err;
            }
        }
    }
    for (size_t i = trackers.size(); i > 0u; --i) {
        auto& tr = trackers[i - 1u];
        if (tr.fn && tr.ptr) tr.fn(tr.ptr, tr.seen_mask, tr.vec_len);
    }
    scratch.trim_if_huge();
    return {};
}

struct IniSectionDialect {
    static constexpr Format kFormat = Format::Ini;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return line_detail::parse_ini_dom_compiled(doc, raw_input, validate_utf8);
    }
    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return validate_ini_core(raw_input, validate_utf8);
    }
    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        return read_ini_direct(raw_input, out, forbid_views, validate_utf8);
    }
};

struct TomlSectionDialect {
    static constexpr Format kFormat = Format::Toml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return validate_toml_core(raw_input, validate_utf8);
    }
    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return parse_toml_dom_core(doc, raw_input, validate_utf8);
    }
    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        return read_toml_direct(raw_input, out, forbid_views, validate_utf8);
    }
};

} // namespace flexser::core::section

namespace flexser::core {
using IniSectionDialect = section::IniSectionDialect;
using TomlSectionDialect = section::TomlSectionDialect;
} // namespace flexser::core
