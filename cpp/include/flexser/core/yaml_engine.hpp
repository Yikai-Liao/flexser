// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/yaml_engine.hpp — Single-Engine SIMD YAML 1.2 Automaton
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. Highway 64B SIMD physical scanners (comment/line skip, space-only
//          indent count preserving YAML 1.2 tab prohibition, plain/quoted span
//          finders) live in `src/core/block_runtime.cpp`.
//       2. EpochSymbolTable appends immutable versioned anchor records so single-
//          pass replay into DirectSink<T> / ValidateSink freezes visible epoch
//          (immune to anchor shadowing) and suppresses nested registration.
//       3. DeferredMergeQueue (`SmallStack<YamlMergeRef, 16>`, unbounded spill)
//          evaluates `<<:` merges at mapping close after explicit keys populate
//          ScopeKeyGuard, lexically skipping overridden keys without type errors.
//   - Caller obligations: Format binding (`formats/yaml.hpp`) forwards options
//     and writer helpers; input size checked via TapeBuilder::check_input_size.
//   - Failure semantics: Cycles, expansion budget overflow, tab indentation,
//     duplicate explicit keys, or schema mismatches abort at exact byte offset.
// ============================================================================

#include "block_engine.hpp"
#include "dialect.hpp"
#include "escape.hpp"
#include "numbers.hpp"
#include "section_engine.hpp"
#include "serde.hpp"
#include "shape_cache.hpp"
#include "simd_scan.hpp"
#include "small_stack.hpp"
#include "staging.hpp"
#include "utf8_dfa.hpp"

#include <stria/flat_map.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace flexser::core::yaml_core {

[[nodiscard]] constexpr bool yaml_ws(char c) noexcept { return c == ' ' || c == '\t'; }
[[nodiscard]] constexpr bool yaml_eol(char c) noexcept { return c == '\n' || c == '\r'; }
[[nodiscard]] constexpr bool is_yaml_true_sv(std::string_view s) noexcept {
    return s.size() == 4u && (s[0] == 't' || s[0] == 'T');
}

// Compiled Highway SIMD & classification helpers in `src/core/block_runtime.cpp`
[[nodiscard]] const char* skip_yaml_to_eol_simd(const char* p, const char* end, bool& saw_non_ascii) noexcept;
[[nodiscard]] size_t count_yaml_spaces_simd(const char* p, const char* end) noexcept;
[[nodiscard]] const char* scan_yaml_plain_simd(const char* p, const char* end, bool in_flow, bool& saw_non_ascii) noexcept;
[[nodiscard]] const char* scan_yaml_quoted_simd(const char* p, const char* end, char q, bool& saw_non_ascii) noexcept;
[[nodiscard]] NodeKind classify_yaml_core_scalar(std::string_view s) noexcept;
[[nodiscard]] bool check_yaml_utf8(std::string_view sv, size_t bom, Error& err) noexcept;

[[nodiscard]] FLEXSER_AINLINE bool is_yaml_plain_strictly_string(const char* s0, uint32_t len) noexcept {
    if (len == 0u) [[unlikely]] return false;
    const uint8_t c0 = static_cast<uint8_t>(*s0), lo = c0 | 0x20u;
    if (static_cast<uint8_t>(lo - 'a') < 26u) [[likely]]
        return (len != 4u && len != 5u) || (lo != 'n' && lo != 't' && lo != 'f') ||
               classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
    if (static_cast<uint8_t>(c0 - '0') > 9u && c0 != '+' && c0 != '-' && c0 != '.' && c0 != '~') return true;
    return classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
}

inline constexpr PlainScalarSpec YAML_PLAIN_SPEC{true, 0u, &is_yaml_plain_strictly_string};

struct YamlTagRef {
    std::string_view direct{};
    uint32_t arena_off = 0, arena_len = 0;
    [[nodiscard]] constexpr bool empty() const noexcept { return direct.empty() && arena_len == 0u; }
};

struct YamlNodeProps {
    std::string_view anchor{};
    YamlTagRef tag{};
};

struct YamlScalarTok {
    std::string_view sv{};
    NodeKind kind = NodeKind::Null;
    bool in_arena = false, plain_style = false, is_merge_key = false, bool_val = false;
    size_t src_off = 0;
};

struct YamlCachedKv {
    std::string_view key{};
    YamlScalarTok val{};
};

struct YamlSymbolRec {
    std::string_view name{};
    uint32_t prev_same_name = 0xFFFFFFFFu;
    uint32_t def_epoch = 0u;
    uint32_t src_pos = 0u;
    int parent_indent = -1;
    bool allow_indentless_seq = false;
    bool in_flow = false;
    bool inline_value = false;
    YamlTagRef tag{};
    uint32_t dom_tape_idx = 0u;
    uint32_t kv_off = 0u;
    uint32_t kv_len = 0u;
    bool has_kv_cache = false;
    bool is_scalar = false;
    bool is_object = false;
    YamlScalarTok scalar_tok{};
    bool open = false;
};

struct YamlMergeRef {
    uint32_t symbol_id = 0xFFFFFFFFu;
    uint32_t inline_pos = 0u;
    uint32_t active_epoch = 0xFFFFFFFFu;
};

struct YamlSkipTarget {};

struct YamlBLine { uint32_t off = 0, len = 0; int sp = 0; bool blank = false, more = false; };

struct YamlTlsScratch {
    StringArena arena{};
    std::string scratch_str{};
    PodBuffer<YamlBLine> blines{};
    std::vector<YamlSymbolRec> symbols{};
    stria::flat_map<std::string_view, uint32_t> symbol_heads{};
    std::vector<YamlCachedKv> cached_kvs{};

    void reset_for_parse() noexcept {
        arena.clear(); arena.shrink_if_huge(262144u);
        scratch_str.clear();
        blines.clear();
        symbols.clear();
        symbol_heads.clear();
        cached_kvs.clear();
    }
};

[[nodiscard]] YamlTlsScratch& tls_yaml_scratch() noexcept;

class YamlLexBase {
public:
    using BLine = YamlBLine;
    struct TagHandle { std::string_view handle{}, prefix{}; };

    YamlLexBase(std::string_view raw_input, std::string_view body_sv, size_t bom,
                bool validate_utf8, StringArena& arena, FastKeyDedupTable& dedup,
                YamlTlsScratch& ys = tls_yaml_scratch()) noexcept;

    [[nodiscard]] Error normalize_error(Error e) const noexcept;
    [[nodiscard]] bool check_prolog(Error& err);
    [[nodiscard]] bool finish_stream(Error& err);

    [[nodiscard]] FLEXSER_AINLINE bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] FLEXSER_AINLINE char peek(size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }
    [[nodiscard]] bool fail(Error& err, ErrorCode c, size_t off, const char* msg) const noexcept {
        err = Error{c, bom_ + off, msg};
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool charge(size_t bytes, size_t off, Error& err) noexcept {
        if (bytes > budget_) return fail(err, ErrorCode::InputTooLarge, off, "YAML expansion budget exceeded");
        budget_ -= bytes;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE int current_column() const noexcept {
        size_t p = pos_;
        while (p > 0 && !yaml_eol(src_[p - 1u])) --p;
        return static_cast<int>(pos_ - p);
    }
    [[nodiscard]] FLEXSER_AINLINE bool line_has_tab_indent() const noexcept {
        size_t p = pos_;
        while (p > 0 && !yaml_eol(src_[p - 1u])) --p;
        while (p < src_.size() && src_[p] == ' ') ++p;
        return p < src_.size() && src_[p] == '\t';
    }
    [[nodiscard]] FLEXSER_AINLINE bool at_line_start() const noexcept { return pos_ == 0 || yaml_eol(src_[pos_ - 1u]); }
    [[nodiscard]] FLEXSER_AINLINE bool at_doc_marker(char m) const noexcept {
        return at_line_start() && pos_ + 3u <= src_.size() &&
               src_[pos_] == m && src_[pos_ + 1u] == m && src_[pos_ + 2u] == m &&
               (pos_ + 3u == src_.size() || yaml_ws(src_[pos_ + 3u]) || yaml_eol(src_[pos_ + 3u]));
    }
    [[nodiscard]] FLEXSER_AINLINE bool at_doc_end_or_start() const noexcept { return at_doc_marker('-') || at_doc_marker('.'); }
    [[nodiscard]] FLEXSER_AINLINE bool at_indicator(char c, bool in_flow = false) const noexcept {
        if (peek() != c) return false;
        if (pos_ + 1u >= src_.size()) return true;
        const char nx = src_[pos_ + 1u];
        return yaml_ws(nx) || yaml_eol(nx) || (in_flow && (nx == ',' || nx == '}' || nx == ']'));
    }

    FLEXSER_AINLINE size_t count_spaces_fast(size_t p) const noexcept {
        const size_t n = src_.size();
        const char* const b = src_.data();
        size_t cur = p;
        while (cur + 8u <= n) {
            const uint64_t x = flexser::detail::load_u64_le(b + cur) ^ 0x2020202020202020ULL;
            if (x != 0ULL) return (cur - p) + static_cast<size_t>(std::countr_zero(x) >> 3);
            cur += 8u;
        }
        while (cur < n && b[cur] == ' ') ++cur;
        return cur - p;
    }

    FLEXSER_AINLINE void skip_inline_ws() noexcept {
        const size_t n = src_.size();
        const char* const b = src_.data();
        while (pos_ < n && (b[pos_] == ' ' || b[pos_] == '\t')) ++pos_;
    }
    void skip_to_eol() noexcept {
        const char* hit = skip_yaml_to_eol_simd(src_.data() + pos_, src_.data() + src_.size(), saw_non_ascii_);
        pos_ = static_cast<size_t>(hit - src_.data());
    }
    FLEXSER_AINLINE bool consume_newline() noexcept {
        if (eof() || !yaml_eol(src_[pos_])) return false;
        if (src_[pos_++] == '\r' && !eof() && src_[pos_] == '\n') ++pos_;
        return true;
    }
    FLEXSER_AINLINE void consume_line_tail() noexcept {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        (void)consume_newline();
    }
    [[nodiscard]] FLEXSER_AINLINE bool finish_line(Error& err, const char* msg) noexcept {
        skip_inline_ws();
        if (!eof() && peek() == '#') skip_to_eol();
        return eof() || consume_newline() || fail(err, ErrorCode::InvalidSyntax, pos_, msg);
    }
    void skip_blank_and_comments() noexcept;
    void skip_flow_ws() noexcept;

    [[nodiscard]] FLEXSER_AINLINE bool advance_to_block_token(int& out_col, Error& err, int min_tab_free = 0) {
        const size_t n = src_.size();
        const char* const b = src_.data();
        if (!at_line_start()) {
            skip_inline_ws();
            if (pos_ < n && b[pos_] == '#') { skip_to_eol(); (void)consume_newline(); }
            else if (pos_ < n && yaml_eol(b[pos_])) { (void)consume_newline(); }
            else {
                if (pos_ >= n) { out_col = -1; return true; }
                out_col = current_column();
                return true;
            }
        }
        for (;;) {
            if (pos_ >= n) { out_col = -1; return true; }
            const size_t ls = pos_;
            pos_ += count_spaces_fast(pos_);
            if (pos_ >= n) { out_col = -1; return true; }
            const char c = b[pos_];
            if (c == '\n') { ++pos_; continue; }
            if (c == '\r') { ++pos_; if (pos_ < n && b[pos_] == '\n') ++pos_; continue; }
            if (c == '#') { skip_to_eol(); if (!consume_newline()) { out_col = -1; return true; } continue; }
            if (c == '\t') [[unlikely]] {
                const int sp = static_cast<int>(pos_ - ls);
                size_t p = pos_;
                while (p < n && yaml_ws(b[p])) ++p;
                if (p >= n) { pos_ = p; out_col = -1; return true; }
                if (b[p] == '#') { pos_ = p; skip_to_eol(); if (!consume_newline()) { out_col = -1; return true; } continue; }
                if (yaml_eol(b[p])) { pos_ = p; (void)consume_newline(); continue; }
                if (sp <= min_tab_free || b[p] == '-' || b[p] == '?' || b[p] == ':')
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "tabs forbidden for YAML indentation");
            }
            out_col = static_cast<int>(pos_ - ls);
            return true;
        }
    }
    [[nodiscard]] bool has_key_colon_ahead(bool in_flow) const noexcept;
    [[nodiscard]] bool parse_properties(YamlNodeProps& props, bool in_flow, Error& err);
    [[nodiscard]] bool parse_alias_name(std::string_view& out_name, size_t& out_off, Error& err);

    [[nodiscard]] uint32_t register_symbol(const YamlSymbolRec& rec);
    void close_symbol(uint32_t id, bool is_obj = false) noexcept {
        if (id < symbols_.size()) {
            symbols_[id].open = false;
            if (is_obj) symbols_[id].is_object = true;
        }
    }
    [[nodiscard]] YamlSymbolRec* find_visible_symbol(std::string_view name) noexcept;
    [[nodiscard]] uint32_t find_visible_symbol_id(std::string_view name) const noexcept;
    [[nodiscard]] uint32_t current_epoch_snapshot() const noexcept {
        const auto cur = static_cast<uint32_t>(symbols_.size());
        return (max_visible_epoch_ < cur) ? max_visible_epoch_ : cur;
    }

    [[nodiscard]] bool apply_scalar_tag(YamlScalarTok& tok, const YamlTagRef& tr, size_t off, Error& err) const noexcept;
    [[nodiscard]] bool validate_container_tag(NodeKind kind, const YamlTagRef& tr, size_t off, Error& err) const noexcept;
    [[nodiscard]] bool parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool parse_block_scalar_into(int parent_indent, std::string& dst, Error& err);
    [[nodiscard]] bool parse_block_scalar(int parent_indent, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool parse_quoted_or_plain(int ind, bool in_flow, bool stop_colon, YamlScalarTok& tok, Error& err) {
        return (peek() == '"' || peek() == '\'')
            ? parse_quoted_scalar(peek(), ind, in_flow, tok, err)
            : parse_plain_scalar(ind, in_flow, stop_colon, tok, err);
    }
    [[nodiscard]] FLEXSER_AINLINE bool try_lex_fast_bare_key(bool in_flow, YamlScalarTok& out) noexcept {
        const size_t n = src_.size();
        if (pos_ + 2u >= n) return false;
        const char* const b = src_.data();
        if (b[pos_] == '<' && b[pos_ + 1u] == '<' && b[pos_ + 2u] == ':') [[unlikely]] {
            const char nx = (pos_ + 3u < n) ? b[pos_ + 3u] : ' ';
            if (!yaml_ws(nx) && !yaml_eol(nx) && !(in_flow && (nx == ',' || nx == '}'))) return false;
            out = {std::string_view(b + pos_, 2u), NodeKind::String, false, true, true, false, bom_ + pos_};
            pos_ += 2u;
            return true;
        }
        if ((static_cast<uint8_t>((b[pos_] | 0x20) - 'a') > 25u) && b[pos_] != '_') return false;
        size_t p = pos_ + 1u;
        while (p < n && kIdentByteLut[static_cast<uint8_t>(b[p])]) ++p;
        if (p >= n || b[p] != ':') return false;
        const char nx = (p + 1u < n) ? b[p + 1u] : ' ';
        if (!yaml_ws(nx) && !yaml_eol(nx) && !(in_flow && (nx == ',' || nx == '}'))) return false;
        out = {std::string_view(b + pos_, p - pos_), NodeKind::String, false, true, false, false, bom_ + pos_};
        pos_ = p;
        return true;
    }
    [[nodiscard]] bool parse_key_scalar(int map_indent, bool in_flow, YamlScalarTok& ktok, Error& err);

    void resolve_tok_span(const YamlScalarTok& tok, uint32_t& out_off, uint32_t& out_len, bool& out_arena) const noexcept;
    [[nodiscard]] bool check_and_insert_map_key(ScopeKeyGuard& guard, uint32_t koff, uint32_t klen, bool karena, size_t err_off, Error& err);
    [[nodiscard]] bool try_insert_map_key(ScopeKeyGuard& guard, uint32_t koff, uint32_t klen, bool karena);

    [[nodiscard]] bool skip_flow_braces(Error& err);
    [[nodiscard]] bool skip_one_flow_val(Error& err);
    [[nodiscard]] bool collect_merge_sources(
        int map_indent, bool in_flow, size_t depth,
        flexser::detail::SmallStack<YamlMergeRef, 16>& merges, Error& err);

protected:
    [[nodiscard]] YamlScalarTok make_arena_tok(size_t off, bool plain);

    std::string_view raw_input_{};
    std::string_view src_{};
    size_t bom_ = 0, pos_ = 0, budget_ = 0;
    bool validate_utf8_ = true, saw_non_ascii_ = false, dedup_init_ = false;
    bool suppress_symbol_reg_ = false;
    uint32_t max_visible_epoch_ = 0xFFFFFFFFu;
    StringArena& arena_;
    FastKeyDedupTable& dedup_;
    uint32_t next_scope_id_ = 0;
    std::string& scratch_str_;
    PodBuffer<BLine>& blines_;
    std::vector<YamlSymbolRec>& symbols_;
    stria::flat_map<std::string_view, uint32_t>& symbol_heads_;
    std::vector<YamlCachedKv>& cached_kvs_;
    std::array<TagHandle, 16> tag_handles_{};
    size_t num_tag_handles_ = 2u;
};

[[nodiscard]] Result<void> validate_yaml_core(std::string_view raw_input, bool validate_utf8);
[[nodiscard]] Result<void> parse_yaml_dom_core(Document& doc, std::string_view raw_input, bool validate_utf8);
void write_yaml_dom_core(flexser::detail::ByteSink& sink, const Document& doc);

template <typename RootT>
class YamlDirectEngine : public YamlLexBase {
public:
    YamlDirectEngine(
        std::string_view raw_input, std::string_view body_sv, size_t bom,
        bool forbid_views, bool validate_utf8,
        StringArena& arena, FastKeyDedupTable& dedup, RootT& out,
        YamlTlsScratch& ys = tls_yaml_scratch()) noexcept
        : YamlLexBase(raw_input, body_sv, bom, validate_utf8, arena, dedup, ys),
          safe_end_(body_sv.size() >= SAFE_SHAPE_READ_MARGIN
                        ? (body_sv.data() + body_sv.size() - SAFE_SHAPE_READ_MARGIN)
                        : body_sv.data()),
          forbid_views_(forbid_views),
          lifetime_(forbid_views ? std::string_view{} : body_sv),
          root_out_(out) {}

    [[nodiscard]] Result<void> run() {
        Error err{};
        if (!check_prolog(err)) return normalize_error(err);
        int col = -1;
        if (!advance_to_block_token(col, err, -1)) return normalize_error(err);
        if (eof() || at_doc_marker('.')) {
            if (!emit_null_target(root_out_, bom_ + pos_, err)) return normalize_error(err);
        } else if (!parse_block_node(root_out_, -1, true, 0u, err)) {
            return normalize_error(err);
        }
        if (!finish_stream(err)) return normalize_error(err);
        return {};
    }

private:
    struct ReplayGuard {
        YamlDirectEngine& eng;
        size_t saved_pos;
        uint32_t saved_epoch;
        bool saved_suppress;
        uint32_t sym_id;
        ~ReplayGuard() {
            eng.pos_ = saved_pos;
            eng.max_visible_epoch_ = saved_epoch;
            eng.suppress_symbol_reg_ = saved_suppress;
            if (sym_id < eng.symbols_.size()) eng.symbols_[sym_id].open = false;
        }
    };

    template <typename T>
    [[nodiscard]] bool emit_null_target(T& raw_dst, size_t err_off, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (std::same_as<Clean, YamlSkipTarget>) return true;
        else if constexpr (reflect::is_optional_v<Clean>) { dst.reset(); return true; }
        else {
            err = Error{ErrorCode::MissingField, err_off, "unexpected null in YAML target"};
            return false;
        }
    }

    template <typename T>
    [[nodiscard]] bool decode_tok_into(T& raw_dst, const YamlScalarTok& tok, Error& err) {
        if (tok.kind == NodeKind::Null) return emit_null_target(raw_dst, tok.src_off, err);
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (std::same_as<Clean, YamlSkipTarget>) return true;
        else return serde::detail::decode_scalar_leaf(
            tok.kind, tok.sv, tok.in_arena, tok.src_off, false, dst, lifetime_, err);
    }

    template <typename T>
    [[nodiscard]] bool emit_tagged_scalar_target(
        T& dst, YamlScalarTok& tok, const YamlNodeProps& props, size_t poff, Error& err) {
        if (!apply_scalar_tag(tok, props.tag, poff, err)) return false;
        if (!props.anchor.empty()) {
            YamlSymbolRec rec{};
            rec.name = props.anchor;
            rec.src_pos = static_cast<uint32_t>(poff);
            rec.tag = props.tag;
            rec.is_scalar = true;
            rec.scalar_tok = tok;
            (void)register_symbol(rec);
        }
        return decode_tok_into(dst, tok, err);
    }

    template <typename T>
    [[nodiscard]] bool replay_alias_into(T& dst, Error& err) {
        std::string_view aname{};
        size_t aoff = 0;
        if (!parse_alias_name(aname, aoff, err)) return false;
        const uint32_t sid = find_visible_symbol_id(aname);
        if (sid == 0xFFFFFFFFu || symbols_[sid].open)
            return fail(err, ErrorCode::InvalidSyntax, aoff, "invalid or cyclic YAML alias");
        const YamlSymbolRec snap = symbols_[sid];
        if (!charge(sizeof(TapeNode) + (snap.is_scalar ? snap.scalar_tok.sv.size() : 16u), aoff, err)) return false;
        if (snap.is_scalar) return decode_tok_into(dst, snap.scalar_tok, err);

        symbols_[sid].open = true;
        ReplayGuard rg{*this, pos_, max_visible_epoch_, suppress_symbol_reg_, sid};
        pos_ = snap.src_pos;
        max_visible_epoch_ = snap.def_epoch;
        suppress_symbol_reg_ = true;
        const YamlNodeProps replay_props{{}, snap.tag};
        if (snap.in_flow) {
            return (peek() == '[')
                ? parse_flow_sequence(dst, 1u, replay_props, err)
                : parse_flow_mapping(dst, 1u, replay_props, err);
        }
        return snap.is_object
            ? parse_block_mapping(dst, snap.parent_indent, 1u, replay_props, err)
            : parse_block_sequence(dst, snap.parent_indent, 1u, replay_props, err);
    }

    template <typename T, typename ParseValFn>
    [[nodiscard]] bool dispatch_map_kv(
        T& raw_map, uint64_t& seen_mask, size_t& expected_idx, bool& ordered,
        section::TypedMapHolder<std::conditional_t<reflect::StringMapLike<std::remove_cvref_t<decltype(serde::detail::unwrap_all(raw_map))>>,
            std::remove_cvref_t<decltype(serde::detail::unwrap_all(raw_map))>, std::map<std::string, int>>>* map_holder,
        const YamlScalarTok& ktok, ParseValFn&& parse_val, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_map);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (std::same_as<Clean, YamlSkipTarget>) {
            YamlSkipTarget skip{};
            return parse_val(skip, err);
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            if constexpr (reflect::field_count_v<Clean> == 0u) {
                YamlSkipTarget skip{};
                return parse_val(skip, err);
            } else {
                using KeyMap = reflect::CompileTimeKeyMap<Clean>;
                int fidx = -1;
                if (ordered && expected_idx < KeyMap::kFields &&
                    flexser::detail::fast_eq(ktok.sv, KeyMap::kNames[expected_idx])) [[likely]] {
                    fidx = static_cast<int>(expected_idx++);
                } else {
                    ordered = false;
                    fidx = KeyMap::lookup(ktok.sv, false);
                }
                if (fidx < 0) {
                    YamlSkipTarget skip{};
                    return parse_val(skip, err);
                }
                if (fidx < 64) seen_mask |= (uint64_t{1} << static_cast<unsigned>(fidx));
                return reflect::dispatch_field(dst, fidx, [&](auto& fref, auto) {
                    return parse_val(serde::detail::unwrap_all(fref), err);
                });
            }
        } else if constexpr (reflect::StringMapLike<Clean>) {
            using KeyT = typename Clean::key_type;
            using ValT = typename Clean::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!lifetime_.allows(ktok.sv, ktok.in_arena)) {
                    err = Error{ErrorCode::UnbufferedEscapeInView, ktok.src_off, "YAML map key view requires retained Document"};
                    return false;
                }
            }
            const std::string_view ksv = ktok.sv.empty() ? std::string_view{} : ktok.sv;
            if (map_holder && map_holder->scope.reuse_active) {
                bool dup = false; ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                if (ValT* vp = map_holder->scope.lookup_reused(ksv.data(), ksv.size(), false, dup, rv, &kp)) {
                    if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = ksv;
                    map_holder->scope.mark_reused_visited(rv);
                    return parse_val(serde::detail::unwrap_all(*vp), err);
                }
                map_holder->scope.flush_unvisited();
            }
            if (map_holder && map_holder->scope.sc) map_holder->scope.sc->cached_map = nullptr;
            const KeyT kobj(ksv);
            if constexpr (requires { dst.try_emplace(kobj); }) {
                auto [it, ins] = dst.try_emplace(kobj);
                if (!ins) it->second = ValT{};
                return parse_val(serde::detail::unwrap_all(it->second), err);
            } else {
                auto& slot = dst[kobj];
                slot = ValT{};
                return parse_val(serde::detail::unwrap_all(slot), err);
            }
        } else {
            err = Error{ErrorCode::TypeMismatch, ktok.src_off, "expected struct or map target for YAML mapping"};
            return false;
        }
    }

    template <typename T>
    using MapHolderPtrFor = section::TypedMapHolder<std::conditional_t<
        reflect::StringMapLike<std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<T&>()))>>,
        std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<T&>()))>,
        std::map<std::string, int>>>*;

    template <typename T, typename ParseValFn, typename SkipValFn>
    [[nodiscard]] FLEXSER_AINLINE bool dispatch_checked_map_kv(
        T& raw_map, ScopeKeyGuard& guard, uint64_t& seen_mask,
        size_t& expected_idx, bool& ordered, MapHolderPtrFor<T> map_holder,
        bool is_merge_replay, const YamlScalarTok& ktok,
        ParseValFn&& parse_val, SkipValFn&& skip_val, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_map);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (!std::same_as<Clean, YamlSkipTarget> && reflect::ReflectableAggregate<Clean>) {
            constexpr size_t N = reflect::field_count_v<Clean>;
            if constexpr (N > 0u && N <= 64u) {
                using KeyMap = reflect::CompileTimeKeyMap<Clean>;
                int fidx = -1;
                if (ordered && expected_idx < KeyMap::kFields &&
                    flexser::detail::fast_eq(ktok.sv, KeyMap::kNames[expected_idx])) [[likely]] {
                    fidx = static_cast<int>(expected_idx++);
                } else {
                    ordered = false;
                    fidx = KeyMap::lookup(ktok.sv, false);
                }
                if (fidx >= 0) [[likely]] {
                    const uint64_t bit = uint64_t{1} << static_cast<unsigned>(fidx);
                    if ((seen_mask & bit) != 0ULL) [[unlikely]] {
                        if (!is_merge_replay) {
                            err = Error{ErrorCode::InvalidSyntax, ktok.src_off, "duplicate YAML mapping key"};
                            return false;
                        }
                        return skip_val(err);
                    }
                    seen_mask |= bit;
                    return reflect::dispatch_field(dst, fidx, [&](auto& fref, auto) {
                        return parse_val(serde::detail::unwrap_all(fref), err);
                    });
                }
            }
        }
        uint32_t mk_off = 0, mk_len = 0; bool mk_arena = false;
        resolve_tok_span(ktok, mk_off, mk_len, mk_arena);
        if (!try_insert_map_key(guard, mk_off, mk_len, mk_arena)) {
            if (!is_merge_replay) {
                err = Error{ErrorCode::InvalidSyntax, ktok.src_off, "duplicate YAML mapping key"};
                return false;
            }
            return skip_val(err);
        }
        if constexpr (!std::same_as<Clean, YamlSkipTarget> && reflect::ReflectableAggregate<Clean>) {
            if constexpr (reflect::field_count_v<Clean> <= 64u) {
                YamlSkipTarget skip{};
                return parse_val(skip, err);
            }
        }
        return dispatch_map_kv(raw_map, seen_mask, expected_idx, ordered, map_holder, ktok,
                               std::forward<ParseValFn>(parse_val), err);
    }

    template <typename T>
    [[nodiscard]] bool apply_direct_merges(
        T& raw_map, ScopeKeyGuard& guard, uint64_t& seen_mask,
        size_t& expected_idx, bool& ordered, MapHolderPtrFor<T> map_holder,
        const flexser::detail::SmallStack<YamlMergeRef, 16>& merges, size_t depth, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_map);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        for (size_t i = 0; i < merges.size(); ++i) {
            const YamlMergeRef mref = merges[i];
            if (mref.symbol_id != 0xFFFFFFFFu) {
                if (mref.symbol_id >= symbols_.size() || symbols_[mref.symbol_id].open || !symbols_[mref.symbol_id].is_object)
                    return fail(err, ErrorCode::InvalidSyntax, pos_, "invalid YAML merge target");
                const YamlSymbolRec snap = symbols_[mref.symbol_id];
                if (!charge(sizeof(TapeNode) * 2u, pos_, err)) return false;
                if (snap.has_kv_cache) [[likely]] {
                    if constexpr (std::same_as<Clean, YamlSkipTarget>) {
                        continue;
                    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
                        if constexpr (reflect::field_count_v<Clean> > 0u && reflect::field_count_v<Clean> <= 64u) {
                            using KeyMap = reflect::CompileTimeKeyMap<Clean>;
                            constexpr uint64_t ALL_MASK = (reflect::field_count_v<Clean> == 64u)
                                ? ~0ULL : ((uint64_t{1} << reflect::field_count_v<Clean>) - 1ULL);
                            if ((seen_mask & ALL_MASK) == ALL_MASK) continue;
                            for (uint32_t ki = 0; ki < snap.kv_len; ++ki) {
                                const YamlCachedKv& kv = cached_kvs_[snap.kv_off + ki];
                                const int fidx = KeyMap::lookup(kv.key, false);
                                if (fidx < 0) continue;
                                const uint64_t bit = uint64_t{1} << static_cast<unsigned>(fidx);
                                if ((seen_mask & bit) != 0ULL) continue;
                                seen_mask |= bit;
                                const bool ok = reflect::dispatch_field(dst, fidx, [&](auto& fref, auto) {
                                    return decode_tok_into(serde::detail::unwrap_all(fref), kv.val, err);
                                });
                                if (!ok) return false;
                            }
                            continue;
                        }
                    }
                }
                symbols_[mref.symbol_id].open = true;
                ReplayGuard rg{*this, pos_, max_visible_epoch_, suppress_symbol_reg_, mref.symbol_id};
                pos_ = snap.src_pos;
                max_visible_epoch_ = snap.def_epoch;
                suppress_symbol_reg_ = true;
                const YamlNodeProps rp{{}, snap.tag};
                const bool ok = snap.in_flow
                    ? parse_flow_mapping_entries(raw_map, guard, seen_mask, expected_idx, ordered, map_holder, true, depth + 1u, rp, err)
                    : parse_block_mapping_entries(raw_map, guard, seen_mask, expected_idx, ordered, map_holder, true, snap.parent_indent, depth + 1u, rp, err);
                if (!ok) return false;
            } else {
                if (!charge(sizeof(TapeNode) * 2u, mref.inline_pos, err)) return false;
                ReplayGuard rg{*this, pos_, max_visible_epoch_, suppress_symbol_reg_, 0xFFFFFFFFu};
                pos_ = mref.inline_pos;
                max_visible_epoch_ = mref.active_epoch;
                suppress_symbol_reg_ = true;
                YamlNodeProps p{};
                if (!parse_properties(p, true, err) ||
                    !parse_flow_mapping_entries(raw_map, guard, seen_mask, expected_idx, ordered, map_holder, true, depth + 1u, p, err))
                    return false;
            }
        }
        return true;
    }

    template <typename T>
    [[nodiscard]] bool parse_compact_flow_seq_map(T& raw_map, size_t depth, Error& err) {
        YamlScalarTok ktok{"", NodeKind::Null, false, true, false, false, bom_ + pos_};
        if (peek() != ':') {
            if (!parse_key_scalar(0, true, ktok, err)) return false;
            skip_flow_ws();
            if (peek() != ':') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':'");
        }
        ++pos_;
        skip_flow_ws();
        uint64_t seen_mask = 0; size_t exp_idx = 0; bool ordered = true;
        auto& dst = serde::detail::unwrap_all(raw_map);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (reflect::StringMapLike<Clean>) dst.clear();
        const bool ok = dispatch_map_kv(raw_map, seen_mask, exp_idx, ordered, MapHolderPtrFor<T>{nullptr}, ktok,
            [&](auto& fdst, Error& fe) -> bool {
                if (peek() == ',' || peek() == ']') return emit_null_target(fdst, bom_ + pos_, fe);
                return parse_flow_node(fdst, depth + 1u, false, fe);
            }, err);
        if (!ok) return false;
        if constexpr (!std::same_as<Clean, YamlSkipTarget> && reflect::ReflectableAggregate<Clean>) {
            section::finalize_agg_scope_cold<Clean>(&dst, seen_mask, 0u);
        }
        return true;
    }

    template <typename T>
    [[nodiscard]] bool parse_flow_sequence(
        T& raw_dst, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        uint32_t aid = 0xFFFFFFFFu;
        if (!props.anchor.empty()) {
            YamlSymbolRec rec{};
            rec.name = props.anchor; rec.src_pos = static_cast<uint32_t>(soff);
            rec.in_flow = true; rec.tag = props.tag; rec.open = true;
            aid = register_symbol(rec);
        }

        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        pos_ = soff + 1u;
        skip_flow_ws();

        auto parse_elem_at = [&](auto& elem_dst) -> bool {
            skip_flow_ws();
            if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '['");
            if (peek() == ':' || has_key_colon_ahead(true)) {
                auto& ed = serde::detail::unwrap_all(elem_dst);
                using EC = std::remove_cvref_t<decltype(ed)>;
                if constexpr (!std::same_as<EC, YamlSkipTarget> && !reflect::ReflectableAggregate<EC> &&
                              !reflect::StringMapLike<EC> && !reflect::is_optional_v<EC>) {
                    return fail(err, ErrorCode::TypeMismatch, pos_, "expected object element for YAML compact flow mapping");
                } else if constexpr (reflect::is_optional_v<EC>) {
                    if (!ed.has_value()) ed.emplace();
                    return parse_compact_flow_seq_map(*ed, depth + 1u, err);
                } else {
                    return parse_compact_flow_seq_map(ed, depth + 1u, err);
                }
            }
            return parse_flow_node(elem_dst, depth + 1u, false, err);
        };

        if constexpr (std::same_as<Clean, YamlSkipTarget>) {
            if (peek() != ']') {
                for (;;) {
                    if (!charge(1u, soff, err)) return false;
                    YamlSkipTarget skip{};
                    if (!parse_elem_at(skip)) return false;
                    skip_flow_ws();
                    if (peek() == ']') break;
                    if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
                    ++pos_; skip_flow_ws();
                    if (peek() == ']') break;
                }
            }
        } else if constexpr (reflect::is_optional_v<Clean>) {
            if (!dst.has_value()) dst.emplace();
            pos_ = soff;
            if (aid != 0xFFFFFFFFu) close_symbol(aid, false);
            return parse_flow_sequence(*dst, depth, YamlNodeProps{{}, props.tag}, err);
        } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            using ElemT = typename Clean::value_type;
            size_t idx = 0;
            if constexpr (std::is_integral_v<ElemT> && !std::same_as<ElemT, bool>) {
                while (!eof() && peek() != ']') {
                    const char c = peek();
                    if ((static_cast<uint8_t>(c - '0') > 9u && c != '-') || !charge(1u, soff, err)) break;
                    const size_t save_p = pos_;
                    size_t q = pos_ + (c == '-');
                    while (q < src_.size() && static_cast<uint8_t>(src_[q] - '0') <= 9u) ++q;
                    if (q == pos_ + (c == '-') || (q < src_.size() && src_[q] != ',' && src_[q] != ']' && !yaml_ws(src_[q]) && !yaml_eol(src_[q]))) {
                        pos_ = save_p; break;
                    }
                    const auto parsed = num::parse_scalar<ElemT>(src_.substr(pos_, q - pos_));
                    if (!parsed) { pos_ = save_p; break; }
                    pos_ = q;
                    skip_flow_ws();
                    if (peek() != ',' && peek() != ']') { pos_ = save_p; break; }
                    if (idx < dst.size()) dst[idx++] = *parsed;
                    else { dst.push_back(*parsed); ++idx; }
                    if (peek() == ',') { ++pos_; skip_flow_ws(); if (peek() == ']') break; }
                }
            }
            if (peek() != ']') {
                for (;;) {
                    if (!charge(1u, soff, err)) return false;
                    if (idx < dst.size()) {
                        if (!parse_elem_at(dst[idx++])) return false;
                    } else {
                        dst.emplace_back();
                        if (!parse_elem_at(dst.back())) { dst.pop_back(); return false; }
                        ++idx;
                    }
                    skip_flow_ws();
                    if (peek() == ']') break;
                    if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
                    ++pos_; skip_flow_ws();
                    if (peek() == ']') break;
                }
            }
            if (dst.size() > idx) dst.resize(idx);
        } else if constexpr (reflect::is_std_array_v<Clean>) {
            constexpr size_t N = std::tuple_size_v<Clean>;
            size_t idx = 0;
            if (peek() != ']') {
                for (;;) {
                    if (!charge(1u, soff, err)) return false;
                    if (idx >= N) return fail(err, ErrorCode::TypeMismatch, pos_, "fixed std::array length exceeded");
                    if (!parse_elem_at(dst[idx++])) return false;
                    skip_flow_ws();
                    if (peek() == ']') break;
                    if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or ']' in YAML flow sequence");
                    ++pos_; skip_flow_ws();
                    if (peek() == ']') break;
                }
            }
            if (idx != N) return fail(err, ErrorCode::TypeMismatch, soff, "fixed std::array length mismatch");
        } else {
            return fail(err, ErrorCode::TypeMismatch, soff, "expected sequence target for YAML flow sequence");
        }
        ++pos_;
        if (aid != 0xFFFFFFFFu) close_symbol(aid, false);
        return true;
    }

    template <typename T>
    [[nodiscard]] bool parse_flow_mapping_entries(
        T& raw_map, ScopeKeyGuard& guard, uint64_t& seen_mask,
        size_t& exp_idx, bool& ordered, MapHolderPtrFor<T> map_holder,
        bool is_merge_replay, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t moff = pos_;
        if (!validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        pos_ = moff + 1u;
        skip_flow_ws();
        flexser::detail::SmallStack<YamlMergeRef, 16> merges;
        if (peek() != '}') {
            for (;;) {
                if (!charge(1u, moff, err)) return false;
                skip_flow_ws();
                if (eof()) return fail(err, ErrorCode::UnexpectedEof, pos_, "unclosed YAML '{'");
                if (at_indicator('?')) { ++pos_; skip_flow_ws(); }
                YamlScalarTok ktok{};
                if (peek() == ':') ktok = {"", NodeKind::Null, false, true, false, false, bom_ + pos_};
                else if (!parse_key_scalar(0, true, ktok, err)) return false;
                skip_flow_ws();
                const bool has_colon = (peek() == ':');
                if (has_colon) { ++pos_; skip_flow_ws(); }

                if (ktok.is_merge_key && has_colon) {
                    if (!collect_merge_sources(-1, true, depth + 1u, merges, err)) return false;
                } else {
                    const bool ok = dispatch_checked_map_kv(
                        raw_map, guard, seen_mask, exp_idx, ordered, map_holder, is_merge_replay, ktok,
                        [&](auto& fdst, Error& fe) -> bool {
                            if (!has_colon || peek() == ',' || peek() == '}')
                                return emit_null_target(fdst, bom_ + pos_, fe);
                            return parse_flow_node(fdst, depth + 1u, false, fe);
                        },
                        [&](Error& fe) -> bool {
                            if (has_colon && peek() != ',' && peek() != '}') {
                                YamlSkipTarget skip{};
                                return parse_flow_node(skip, depth + 1u, false, fe);
                            }
                            return true;
                        }, err);
                    if (!ok) return false;
                }
                skip_flow_ws();
                if (peek() == '}') break;
                if (peek() != ',') return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ',' or '}' in YAML flow mapping");
                ++pos_; skip_flow_ws();
                if (peek() == '}') break;
            }
        }
        ++pos_;
        return apply_direct_merges(raw_map, guard, seen_mask, exp_idx, ordered, map_holder, merges, depth, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_flow_mapping(
        T& raw_dst, size_t depth, const YamlNodeProps& props, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!dst.has_value()) dst.emplace();
            return parse_flow_mapping(*dst, depth, props, err);
        } else if constexpr (!std::same_as<Clean, YamlSkipTarget> && !reflect::ReflectableAggregate<Clean> &&
                             !reflect::StringMapLike<Clean>) {
            return fail(err, ErrorCode::TypeMismatch, pos_, "expected struct or map target for YAML flow mapping");
        } else {
            uint32_t aid = 0xFFFFFFFFu;
            if (!props.anchor.empty()) {
                YamlSymbolRec rec{};
                rec.name = props.anchor; rec.src_pos = static_cast<uint32_t>(pos_);
                rec.in_flow = true; rec.is_object = true; rec.tag = props.tag; rec.open = true;
                aid = register_symbol(rec);
            }
            ScopeKeyGuard guard{};
            guard.init(++next_scope_id_);
            uint64_t seen_mask = 0; size_t exp_idx = 0; bool ordered = true;
            std::unique_ptr<std::remove_pointer_t<MapHolderPtrFor<T>>> holder_storage;
            MapHolderPtrFor<T> holder_ptr = nullptr;
            if constexpr (reflect::StringMapLike<Clean>) {
                holder_storage = std::make_unique<section::TypedMapHolder<Clean>>(dst, forbid_views_);
                holder_ptr = holder_storage.get();
            }
            const bool ok = parse_flow_mapping_entries(raw_dst, guard, seen_mask, exp_idx, ordered, holder_ptr, false, depth, props, err);
            if (aid != 0xFFFFFFFFu) close_symbol(aid, true);
            if (!ok) return false;
            if constexpr (!std::same_as<Clean, YamlSkipTarget> && reflect::ReflectableAggregate<Clean>)
                section::finalize_agg_scope_cold<Clean>(&dst, seen_mask, 0u);
            else if constexpr (reflect::StringMapLike<Clean>)
                holder_ptr->flush();
            return true;
        }
    }

    template <typename T>
    [[nodiscard]] bool parse_flow_node(T& dst, size_t depth, bool is_key, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_flow_ws();
        if (peek() == '*') return replay_alias_into(dst, err);
        const size_t foff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, true, err)) return false;
        skip_flow_ws();
        if (peek() == '[') return parse_flow_sequence(dst, depth, props, err);
        if (peek() == '{') return parse_flow_mapping(dst, depth, props, err);

        YamlScalarTok tok{"", NodeKind::Null, false, true, false, false, bom_ + foff};
        if (!eof() && peek() != ',' && peek() != ']' && peek() != '}' && !(is_key && peek() == ':')) {
            if (!parse_quoted_or_plain(0, true, is_key, tok, err)) return false;
        }
        return emit_tagged_scalar_target(dst, tok, props, foff, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_block_sequence(
        T& raw_dst, int seq_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        const size_t soff = pos_;
        if (!validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;

        if constexpr (reflect::is_optional_v<Clean>) {
            if (!dst.has_value()) dst.emplace();
            return parse_block_sequence(*dst, seq_indent, depth, props, err);
        } else if constexpr (!std::same_as<Clean, YamlSkipTarget> &&
                             !(reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) &&
                             !reflect::is_std_array_v<Clean>) {
            return fail(err, ErrorCode::TypeMismatch, soff, "expected sequence target for YAML block sequence");
        } else {
            uint32_t aid = 0xFFFFFFFFu;
            if (!props.anchor.empty()) {
                YamlSymbolRec rec{};
                rec.name = props.anchor; rec.src_pos = static_cast<uint32_t>(soff);
                rec.parent_indent = seq_indent; rec.tag = props.tag; rec.open = true;
                aid = register_symbol(rec);
            }

            size_t idx = 0;
            bool first_iter = true;
            auto parse_one_item = [&](auto& item_dst, size_t doff) -> bool {
                const size_t ws_start = pos_;
                skip_inline_ws();
                if (eof() || yaml_eol(peek()) || peek() == '#') {
                    consume_line_tail();
                    int cc = -1;
                    if (!advance_to_block_token(cc, err, seq_indent)) return false;
                    if (cc <= seq_indent || (cc == 0 && at_doc_end_or_start()))
                        return emit_null_target(item_dst, bom_ + doff, err);
                    return parse_block_node(item_dst, seq_indent, false, depth + 1u, err);
                }
                using ItemClean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(item_dst))>;
                if constexpr (!std::same_as<ItemClean, YamlSkipTarget> &&
                              (reflect::ReflectableAggregate<ItemClean> || reflect::StringMapLike<ItemClean>)) {
                    const size_t save_k = pos_;
                    YamlScalarTok probe{};
                    const bool is_fast_kv = try_lex_fast_bare_key(false, probe);
                    pos_ = save_k;
                    if (is_fast_kv) [[likely]] {
                        bool only_spaces = true;
                        for (size_t si = ws_start; si < pos_; ++si) {
                            if (src_[si] != ' ') { only_spaces = false; break; }
                        }
                        if (only_spaces) [[likely]] {
                            const int item_col = seq_indent + 1 + static_cast<int>(pos_ - ws_start);
                            return parse_block_mapping(item_dst, item_col, depth + 1u, {}, err);
                        }
                    }
                }
                return parse_block_node(item_dst, seq_indent, false, depth + 1u, err);
            };

            while (!eof()) {
                int col = seq_indent;
                if (!first_iter || at_line_start()) {
                    if (!advance_to_block_token(col, err, seq_indent)) return false;
                }
                first_iter = false;
                if (col < seq_indent || (col == 0 && at_doc_end_or_start())) break;
                if (col != seq_indent || !at_indicator('-')) {
                    if (col > seq_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "unexpected indentation in YAML block sequence");
                    break;
                }

                // Intra-automaton fast shaped burst for contiguous regular items; seamlessly resumes on complex items!
                if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
                    using ElemT = typename Clean::value_type;
                    if constexpr (can_stamp_flat_struct<ElemT>()) {
                        if (seq_indent >= 0 && seq_indent <= 22 && pos_ + 3u < src_.size() &&
                            src_[pos_] == '-' && src_[pos_ + 1u] == ' ' &&
                            kIdentByteLut[static_cast<uint8_t>(src_[pos_ + 2u])]) {
                            const char* p = src_.data() + pos_;
                            const char* const end_p = src_.data() + src_.size();
                            char next_lead[28], cont_lead[28];
                            next_lead[0] = '\n';
                            std::memset(next_lead + 1, ' ', static_cast<size_t>(seq_indent + 2));
                            cont_lead[0] = '\n';
                            std::memset(cont_lead + 1, ' ', static_cast<size_t>(seq_indent));
                            cont_lead[seq_indent + 1] = '-';
                            cont_lead[seq_indent + 2] = ' ';
                            const auto cont_len = static_cast<size_t>(seq_indent + 3);
                            LinePrefixCont cont{};
                            cont.init(cont_lead, cont_len, static_cast<size_t>(seq_indent + 1));
                            typename dialect::DirectSink<Clean>::template SeqScope<Clean, true> seq_scope{dst, idx, forbid_views_};
                            const char* const p_before = p;
                            (void)try_drain_shaped_struct_seq<YAML_PLAIN_SPEC>(
                                p, safe_end_, saw_non_ascii_, "- ", ": ", std::string_view(next_lead, cont_len), seq_scope,
                                [&](const char*& q, const char* lim) noexcept -> ShapedSeqStep {
                                    if (cont.try_consume(q, lim)) [[likely]] return ShapedSeqStep::Continue;
                                    if (q >= lim || *q != '\n') return ShapedSeqStep::Stop;
                                    const char* sp_p = q + 1u;
                                    while (sp_p < lim && *sp_p == '\n') ++sp_p;
                                    if (sp_p == lim) { q = sp_p; return ShapedSeqStep::FinishedContainer; }
                                    const char* const ls = sp_p;
                                    while (sp_p < lim && *sp_p == ' ') ++sp_p;
                                    const int ind = static_cast<int>(sp_p - ls);
                                    if (ind == seq_indent && static_cast<size_t>(lim - sp_p) >= 2u && sp_p[0] == '-' && sp_p[1] == ' ') {
                                        q = sp_p;
                                        return ShapedSeqStep::Continue;
                                    }
                                    if (ind < seq_indent && *sp_p != '#') { q = ls; return ShapedSeqStep::FinishedContainer; }
                                    return ShapedSeqStep::Stop;
                                }, end_p);
                            if (p > p_before && seq_scope.idx > idx) {
                                idx = seq_scope.idx;
                                pos_ = static_cast<size_t>(p - src_.data());
                                if (pos_ < src_.size() && src_[pos_] == '\n') ++pos_;
                                first_iter = true;
                                continue;
                            }
                        }
                    }
                }

                if (!charge(1u, pos_, err)) return false;
                const size_t doff = pos_++;
                if constexpr (std::same_as<Clean, YamlSkipTarget>) {
                    YamlSkipTarget skip{};
                    if (!parse_one_item(skip, doff)) return false;
                } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
                    if (idx < dst.size()) {
                        if (!parse_one_item(dst[idx++], doff)) return false;
                    } else {
                        dst.emplace_back();
                        if (!parse_one_item(dst.back(), doff)) { dst.pop_back(); return false; }
                        ++idx;
                    }
                } else {
                    constexpr size_t N = std::tuple_size_v<Clean>;
                    if (idx >= N) return fail(err, ErrorCode::TypeMismatch, doff, "fixed std::array length exceeded");
                    if (!parse_one_item(dst[idx++], doff)) return false;
                }
            }
            if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
                if (dst.size() > idx) dst.resize(idx);
            } else if constexpr (reflect::is_std_array_v<Clean>) {
                if (idx != std::tuple_size_v<Clean>) return fail(err, ErrorCode::TypeMismatch, soff, "fixed std::array length mismatch");
            }
            if (aid != 0xFFFFFFFFu) close_symbol(aid, false);
            return true;
        }
    }

    template <typename T>
    [[nodiscard]] bool parse_block_mapping_entries(
        T& raw_map, ScopeKeyGuard& guard, uint64_t& seen_mask,
        size_t& exp_idx, bool& ordered, MapHolderPtrFor<T> map_holder,
        bool is_merge_replay, int map_indent, size_t depth, const YamlNodeProps& props,
        Error& err, uint32_t anchor_id = 0xFFFFFFFFu) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        if (!validate_container_tag(NodeKind::Object, props.tag, pos_, err)) return false;
        flexser::detail::SmallStack<YamlMergeRef, 16> merges;
        const uint32_t kv_start = static_cast<uint32_t>(cached_kvs_.size());
        bool can_cache_kv = (anchor_id != 0xFFFFFFFFu && !suppress_symbol_reg_);
        bool first = true;

        while (!eof()) {
            int col = map_indent;
            if (!first) {
                if (!advance_to_block_token(col, err, map_indent)) return false;
                if (col < map_indent || (col == 0 && at_doc_end_or_start())) break;
                if (col != map_indent) return fail(err, ErrorCode::InvalidSyntax, pos_, "bad indentation in YAML block mapping");
            }
            first = false;
            if (!charge(1u, pos_, err)) return false;

            YamlScalarTok ktok{};
            if (at_indicator('?')) {
                const size_t qoff = pos_++;
                skip_inline_ws();
                if (eof() || yaml_eol(peek()) || peek() == '#') {
                    consume_line_tail();
                    int kc = -1;
                    if (!advance_to_block_token(kc, err, map_indent)) return false;
                    if (kc > map_indent) {
                        if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                        consume_line_tail();
                    } else ktok = {"", NodeKind::Null, false, true, false, false, bom_ + qoff};
                } else {
                    if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                    consume_line_tail();
                }
                int vc = -1;
                if (!advance_to_block_token(vc, err, map_indent)) return false;
                if (vc == map_indent && at_indicator(':')) {
                    ++pos_;
                } else {
                    can_cache_kv = false;
                    const bool ok = dispatch_checked_map_kv(
                        raw_map, guard, seen_mask, exp_idx, ordered, map_holder, is_merge_replay, ktok,
                        [&](auto& fdst, Error& fe) { return emit_null_target(fdst, bom_ + qoff, fe); },
                        [&](Error&) { return true; }, err);
                    if (!ok) return false;
                    continue;
                }
            } else {
                if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                skip_inline_ws();
                if (!at_indicator(':')) return fail(err, ErrorCode::InvalidSyntax, pos_, "expected ':' after YAML mapping key");
                ++pos_;
            }

            if (ktok.is_merge_key) {
                can_cache_kv = false;
                if (!collect_merge_sources(map_indent, false, depth + 1u, merges, err)) return false;
            } else {
                const bool ok = dispatch_checked_map_kv(
                    raw_map, guard, seen_mask, exp_idx, ordered, map_holder, is_merge_replay, ktok,
                    [&](auto& fdst, Error& fe) -> bool {
                        if (can_cache_kv) [[unlikely]] {
                            skip_inline_ws();
                            const char vc0 = peek();
                            if (!eof() && !yaml_eol(vc0) && vc0 != '#' && vc0 != '[' && vc0 != '{' &&
                                vc0 != '*' && vc0 != '&' && vc0 != '!' && vc0 != '|' && vc0 != '>') {
                                YamlScalarTok vtok{};
                                const size_t voff = pos_;
                                if (!parse_quoted_or_plain(map_indent + 1, false, false, vtok, fe) ||
                                    !finish_line(fe, "trailing token in YAML scalar") ||
                                    !apply_scalar_tag(vtok, {}, voff, fe)) return false;
                                if (!ktok.in_arena && !vtok.in_arena) cached_kvs_.push_back({ktok.sv, vtok});
                                else can_cache_kv = false;
                                return decode_tok_into(fdst, vtok, fe);
                            }
                            can_cache_kv = false;
                        }
                        return parse_mapping_value_after_colon(fdst, map_indent, depth + 1u, fe);
                    },
                    [&](Error& fe) -> bool {
                        can_cache_kv = false;
                        YamlSkipTarget skip{};
                        return parse_mapping_value_after_colon(skip, map_indent, depth + 1u, fe);
                    }, err);
                if (!ok) return false;
            }
        }
        if (can_cache_kv && anchor_id < symbols_.size()) {
            symbols_[anchor_id].kv_off = kv_start;
            symbols_[anchor_id].kv_len = static_cast<uint32_t>(cached_kvs_.size()) - kv_start;
            symbols_[anchor_id].has_kv_cache = true;
        }
        return apply_direct_merges(raw_map, guard, seen_mask, exp_idx, ordered, map_holder, merges, depth, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_block_mapping(
        T& raw_dst, int map_indent, size_t depth, const YamlNodeProps& props, Error& err) {
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!dst.has_value()) dst.emplace();
            return parse_block_mapping(*dst, map_indent, depth, props, err);
        } else if constexpr (!std::same_as<Clean, YamlSkipTarget> && !reflect::ReflectableAggregate<Clean> &&
                             !reflect::StringMapLike<Clean>) {
            return fail(err, ErrorCode::TypeMismatch, pos_, "expected struct or map target for YAML block mapping");
        } else {
            uint32_t aid = 0xFFFFFFFFu;
            if (!props.anchor.empty()) {
                YamlSymbolRec rec{};
                rec.name = props.anchor; rec.src_pos = static_cast<uint32_t>(pos_);
                rec.parent_indent = map_indent; rec.is_object = true; rec.tag = props.tag; rec.open = true;
                aid = register_symbol(rec);
            }
            ScopeKeyGuard guard{};
            guard.init(++next_scope_id_);
            uint64_t seen_mask = 0; size_t exp_idx = 0; bool ordered = true;
            std::unique_ptr<std::remove_pointer_t<MapHolderPtrFor<T>>> holder_storage;
            MapHolderPtrFor<T> holder_ptr = nullptr;
            if constexpr (reflect::StringMapLike<Clean>) {
                holder_storage = std::make_unique<section::TypedMapHolder<Clean>>(dst, forbid_views_);
                holder_ptr = holder_storage.get();
            }
            const bool ok = parse_block_mapping_entries(raw_dst, guard, seen_mask, exp_idx, ordered, holder_ptr, false, map_indent, depth, props, err, aid);
            if (aid != 0xFFFFFFFFu) close_symbol(aid, true);
            if (!ok) return false;
            if constexpr (!std::same_as<Clean, YamlSkipTarget> && reflect::ReflectableAggregate<Clean>)
                section::finalize_agg_scope_cold<Clean>(&dst, seen_mask, 0u);
            else if constexpr (reflect::StringMapLike<Clean>)
                holder_ptr->flush();
            return true;
        }
    }

    template <typename T>
    [[nodiscard]] bool enter_block_map_at(
        T& dst, int parent_indent, int col, size_t depth, const YamlNodeProps& props, size_t eoff, Error& err) {
        if (line_has_tab_indent()) return fail(err, ErrorCode::InvalidSyntax, eoff, "tabs forbidden for YAML indentation");
        return (col > parent_indent)
            ? parse_block_mapping(dst, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block mapping");
    }

    template <typename T>
    [[nodiscard]] bool enter_block_seq_at(
        T& dst, int parent_indent, bool allow_indentless_seq, int col, size_t depth,
        const YamlNodeProps& props, size_t eoff, Error& err) {
        if (line_has_tab_indent()) return fail(err, ErrorCode::InvalidSyntax, eoff, "tabs forbidden for YAML indentation");
        return (col > parent_indent || (allow_indentless_seq && col == parent_indent))
            ? parse_block_sequence(dst, col, depth, props, err)
            : fail(err, ErrorCode::InvalidSyntax, eoff, "under-indented YAML block sequence");
    }

    template <typename T>
    [[nodiscard]] bool parse_mapping_value_after_colon(T& dst, int map_indent, size_t depth, Error& err) {
        skip_inline_ws();
        const size_t val_off = pos_;
        if (eof() || yaml_eol(peek()) || peek() == '#') {
            consume_line_tail();
            int vc = -1;
            if (!advance_to_block_token(vc, err, map_indent)) return false;
            if (vc < 0 || vc < map_indent || (vc == 0 && at_doc_end_or_start()) ||
                (vc == map_indent && !at_indicator('-'))) {
                return emit_null_target(dst, bom_ + val_off, err);
            }
            return parse_block_node(dst, map_indent, true, depth, err);
        }
        return parse_inline_or_nested_value(dst, map_indent, depth, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_after_newline_props(
        T& dst, int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        consume_line_tail();
        int nc = -1;
        if (!advance_to_block_token(nc, err, parent_indent)) return false;
        if (nc < 0 || nc <= parent_indent || (nc == 0 && at_doc_end_or_start())) {
            if (nc == parent_indent && allow_indentless_seq && at_indicator('-'))
                return parse_block_sequence(dst, nc, depth, props, err);
            YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, bom_ + poff};
            return emit_tagged_scalar_target(dst, ntok, props, poff, err);
        }
        return parse_block_node_with_props(dst, parent_indent, allow_indentless_seq, depth, props, poff, err);
    }

    [[nodiscard]] FLEXSER_AINLINE bool next_line_cannot_continue_plain(size_t nl_pos, int parent_indent) const noexcept {
        size_t p = nl_pos + 1u;
        if (nl_pos < src_.size() && src_[nl_pos] == '\r' && p < src_.size() && src_[p] == '\n') ++p;
        if (p >= src_.size()) return true;
        const size_t sp = count_spaces_fast(p);
        if (static_cast<int>(sp) > parent_indent || p + sp >= src_.size()) return false;
        const char nx = src_[p + sp];
        return nx != '\n' && nx != '\r' && nx != '\t';
    }

    template <typename T>
    [[nodiscard]] bool parse_inline_or_nested_value(T& raw_dst, int parent_indent, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        skip_inline_ws();
        auto& dst = serde::detail::unwrap_all(raw_dst);
        using Clean = std::remove_cvref_t<decltype(dst)>;
        const char c0 = peek();

        if (c0 == '"' && (src_.data() + pos_ + 1u) < safe_end_) {
            if constexpr (std::same_as<Clean, std::string> || std::same_as<Clean, std::string_view>) {
                const char* q = src_.data() + pos_ + 1u;
                uint32_t qlen = 0;
                if (scan_clean_quoted_swar<'"'>(q, qlen, saw_non_ascii_) && *q == '\n') [[likely]] {
                    if (assign_clean_slice_reg(src_.data() + pos_ + 1u, qlen, forbid_views_, dst)) {
                        pos_ = static_cast<size_t>((q + 1u) - src_.data());
                        return true;
                    }
                }
            }
        } else if ((c0 == '|' || c0 == '>') && !std::same_as<Clean, YamlSkipTarget>) {
            if constexpr (std::same_as<Clean, std::string>) {
                return parse_block_scalar_into(parent_indent, dst, err);
            }
        } else if ((src_.data() + pos_) < safe_end_ &&
                   !kDisallowedPlainFirstLut[static_cast<uint8_t>(c0)]) {
            const char* q = src_.data() + pos_;
            uint32_t plen = 0;
            if (scan_plain_line_swar(q, plen, saw_non_ascii_)) [[likely]] {
                const size_t nl_idx = static_cast<size_t>(q - src_.data());
                if (next_line_cannot_continue_plain(nl_idx, parent_indent)) [[likely]] {
                    const char* const s0 = src_.data() + pos_;
                    if constexpr (std::same_as<Clean, std::string> || std::same_as<Clean, std::string_view>) {
                        if (is_yaml_plain_strictly_string(s0, plen) &&
                            assign_clean_slice_reg(s0, plen, forbid_views_, dst)) [[likely]] {
                            pos_ = nl_idx + 1u;
                            return true;
                        }
                    } else if constexpr (std::is_integral_v<Clean> && !std::same_as<Clean, bool>) {
                        if (auto v = num::parse_scalar<Clean>(std::string_view(s0, plen))) [[likely]] {
                            dst = *v;
                            pos_ = nl_idx + 1u;
                            return true;
                        }
                    } else if constexpr (std::is_floating_point_v<Clean>) {
                        if (auto v = num::parse_scalar<Clean>(std::string_view(s0, plen))) [[likely]] {
                            dst = *v;
                            pos_ = nl_idx + 1u;
                            return true;
                        }
                    } else if constexpr (std::same_as<Clean, bool>) {
                        const std::string_view sv(s0, plen);
                        if (sv == "true" || sv == "True" || sv == "TRUE") { dst = true; pos_ = nl_idx + 1u; return true; }
                        if (sv == "false" || sv == "False" || sv == "FALSE") { dst = false; pos_ = nl_idx + 1u; return true; }
                    }
                }
            }
        }

        if (c0 == '*')
            return replay_alias_into(raw_dst, err) && finish_line(err, "trailing chars after YAML alias");
        const size_t poff = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        skip_inline_ws();
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(raw_dst, parent_indent, true, depth, props, poff, err);
        if (peek() == '[' || peek() == '{') {
            const bool ok = (peek() == '[')
                ? parse_flow_sequence(raw_dst, depth, props, err)
                : parse_flow_mapping(raw_dst, depth, props, err);
            return ok && finish_line(err, "trailing chars after YAML flow collection");
        }
        YamlScalarTok stok{};
        if (peek() == '|' || peek() == '>') {
            if (!parse_block_scalar(parent_indent, stok, err)) return false;
        } else if (!parse_quoted_or_plain(parent_indent + 1, false, false, stok, err) ||
                   !finish_line(err, "trailing token in YAML scalar")) {
            return false;
        }
        return emit_tagged_scalar_target(raw_dst, stok, props, poff, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_block_node_with_props(
        T& dst, int parent_indent, bool allow_indentless_seq, size_t depth,
        const YamlNodeProps& props, size_t poff, Error& err) {
        const int col = current_column();
        if (at_indicator('-'))
            return enter_block_seq_at(dst, parent_indent, allow_indentless_seq, col, depth, props, pos_, err);
        if (has_key_colon_ahead(false))
            return enter_block_map_at(dst, parent_indent, col, depth, props, pos_, err);
        pos_ = poff;
        return parse_inline_or_nested_value(dst, parent_indent, depth, err);
    }

    template <typename T>
    [[nodiscard]] bool parse_block_node(
        T& dst, int parent_indent, bool allow_indentless_seq, size_t depth, Error& err) {
        if (depth > 256u) return fail(err, ErrorCode::DepthLimitExceeded, pos_, "YAML depth exceeded");
        int col = -1;
        if (!advance_to_block_token(col, err, parent_indent)) return false;
        if (col < 0 || at_doc_end_or_start()) return emit_null_target(dst, bom_ + pos_, err);
        if (has_key_colon_ahead(false))
            return enter_block_map_at(dst, parent_indent, col, depth, {}, pos_, err);
        if (peek() == '*') {
            const size_t aoff = pos_;
            std::string_view aname{};
            size_t dummy = 0;
            if (!parse_alias_name(aname, dummy, err)) return false;
            skip_inline_ws();
            pos_ = aoff;
            if (at_indicator(':'))
                return enter_block_map_at(dst, parent_indent, col, depth, {}, aoff, err);
            if (!replay_alias_into(dst, err)) return false;
            consume_line_tail();
            return true;
        }
        const size_t saved = pos_;
        YamlNodeProps props{};
        if (!parse_properties(props, false, err)) return false;
        if (props.anchor.empty() && props.tag.empty())
            return parse_block_node_with_props(dst, parent_indent, allow_indentless_seq, depth, props, saved, err);
        skip_inline_ws();
        if (at_indicator(':') || has_key_colon_ahead(false)) {
            pos_ = saved;
            return enter_block_map_at(dst, parent_indent, col, depth, {}, saved, err);
        }
        if (eof() || yaml_eol(peek()) || peek() == '#')
            return parse_after_newline_props(dst, parent_indent, allow_indentless_seq, depth, props, saved, err);
        if (at_indicator('-'))
            return enter_block_seq_at(dst, parent_indent, allow_indentless_seq, col, depth, props, saved, err);
        pos_ = saved;
        return parse_inline_or_nested_value(dst, parent_indent, depth, err);
    }

    const char* safe_end_ = nullptr;
    bool forbid_views_ = false;
    serde::detail::ViewLifetime lifetime_;
    RootT& root_out_;
};

template <typename ArrScopeT>
[[nodiscard]] inline bool drain_yaml_block_seq(
    const char*& p, const char* safe_end, const char* end, bool& saw_non_ascii, int seq_indent, ArrScopeT& arr) {
    char next_lead[28], cont_lead[28];
    next_lead[0] = '\n';
    std::memset(next_lead + 1, ' ', static_cast<size_t>(seq_indent + 2));
    cont_lead[0] = '\n';
    std::memset(cont_lead + 1, ' ', static_cast<size_t>(seq_indent));
    cont_lead[seq_indent + 1] = '-';
    cont_lead[seq_indent + 2] = ' ';
    const auto cont_len = static_cast<size_t>(seq_indent + 3);
    LinePrefixCont cont{};
    cont.init(cont_lead, cont_len, static_cast<size_t>(seq_indent + 1));
    return try_drain_shaped_struct_seq<YAML_PLAIN_SPEC>(
        p, safe_end, saw_non_ascii, "- ", ": ", std::string_view(next_lead, cont_len), arr,
        [&](const char*& q, const char* lim) noexcept -> ShapedSeqStep {
            if (cont.try_consume(q, lim)) [[likely]] return ShapedSeqStep::Continue;
            if (q >= lim || *q != '\n') return ShapedSeqStep::Stop;
            const char* sp_p = q + 1u;
            while (sp_p < lim && *sp_p == '\n') ++sp_p;
            if (sp_p == lim) { q = sp_p; return ShapedSeqStep::FinishedContainer; }
            const char* const ls = sp_p;
            while (sp_p < lim && *sp_p == ' ') ++sp_p;
            const int ind = static_cast<int>(sp_p - ls);
            if (ind == seq_indent && static_cast<size_t>(lim - sp_p) >= 2u && sp_p[0] == '-' && sp_p[1] == ' ') {
                q = sp_p;
                return ShapedSeqStep::Continue;
            }
            if (ind == 0 && *sp_p != '-') { q = ls; return ShapedSeqStep::FinishedContainer; }
            return ShapedSeqStep::Stop;
        }, end);
}

template <typename T>
[[nodiscard]] FLEXSER_AINLINE bool try_drain_yaml_root_seq_map(
    std::string_view raw_input, bool forbid_views, bool validate_utf8, T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        if constexpr (reflect::field_count_v<Clean> > 0u && reflect::field_count_v<Clean> <= 64u) {
        const auto win = dsl::SafeInputWindow<SAFE_SHAPE_READ_MARGIN>::from_raw(raw_input);
        if (!win.has_safe_zone()) return false;
        const std::string_view sv = win.view();
        const size_t bom = win.bom;
        const char* const base = win.base;
        const char* const end = win.end;
        const char* const safe_end = win.safe_end;
        const char* p = base;
        if ((static_cast<uint8_t>((*p | 0x20) - 'a') > 25u) && *p != '_') return false;
        while (p < safe_end && kIdentByteLut[static_cast<uint8_t>(*p)]) ++p;
        if (static_cast<size_t>(safe_end - p) < 3u || p[0] != ':' || p[1] != '\n') return false;
        const std::string_view key_sv(base, static_cast<size_t>(p - base));
        p += 2u;
        const char* const item_ls = p;
        while (p < safe_end && *p == ' ') ++p;
        const int seq_indent = static_cast<int>(p - item_ls);
        if (seq_indent < 0 || seq_indent > 22 || static_cast<size_t>(safe_end - p) < 3u ||
            p[0] != '-' || p[1] != ' ') return false;

        bool saw_non_ascii = false, finished = false;
        dialect::DirectSink<T> sink(out, forbid_views);
        const dialect::StringToken ktok{key_sv, dialect::StringOrigin::InputBorrowed, bom};
        const bool ok = sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error& re) {
            return root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                return sub_sink.template enter_array<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& arr, Error&) {
                    char next_lead[28];
                    next_lead[0] = '\n';
                    std::memset(next_lead + 1, ' ', static_cast<size_t>(seq_indent + 2));
                    char cont_lead[28];
                    cont_lead[0] = '\n';
                    std::memset(cont_lead + 1, ' ', static_cast<size_t>(seq_indent));
                    cont_lead[seq_indent + 1] = '-';
                    cont_lead[seq_indent + 2] = ' ';
                    const auto cont_len = static_cast<size_t>(seq_indent + 3);
                    LinePrefixCont cont{};
                    cont.init(cont_lead, cont_len, static_cast<size_t>(seq_indent + 1));
                    finished = try_drain_shaped_struct_seq<YAML_PLAIN_SPEC>(
                        p, safe_end, saw_non_ascii, "- ", ": ",
                        std::string_view(next_lead, cont_len), arr,
                        [&](const char*& q, const char* lim) noexcept -> ShapedSeqStep {
                            if (cont.try_consume(q, lim)) [[likely]] return ShapedSeqStep::Continue;
                            if (q >= lim || *q != '\n') return ShapedSeqStep::Stop;
                            const char* const nl = q + 1u;
                            if (nl == lim) { q = nl; return ShapedSeqStep::FinishedContainer; }
                            const char* sp_p = nl;
                            while (sp_p < lim && *sp_p == ' ') ++sp_p;
                            if (static_cast<int>(sp_p - nl) == seq_indent &&
                                static_cast<size_t>(lim - sp_p) >= 2u && sp_p[0] == '-' && sp_p[1] == ' ') {
                                q = sp_p;
                                return ShapedSeqStep::Continue;
                            }
                            return ShapedSeqStep::Stop;
                        }, end);
                    return true;
                }, se);
            }, [](Error&) noexcept { return false; }, re);
        }, err);
        if (!ok || !finished || p != end) return false;
        if (validate_utf8 && saw_non_ascii && !check_yaml_utf8(sv, bom, err)) { hard_err = true; return false; }
        return true;
        }
    }
    return false;
}

template <typename T>
[[nodiscard]] __attribute__((noinline)) bool try_drain_yaml_direct(
    std::string_view raw_input, bool forbid_views, bool validate_utf8, T& out, bool& hard_err, Error& err) {
    hard_err = false;
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    const auto win = dsl::SafeInputWindow<SAFE_SHAPE_READ_MARGIN>::from_raw(raw_input);
    const std::string_view sv = win.view();
    const size_t bom = win.bom;
    const char* const base = win.base;
    const char* const end = win.end;
    const char* const safe_end = win.safe_end;
    const char* p = base;
    while (p < end && *p == '\n') ++p;
    if (p >= end) return false;

    bool saw_non_ascii = false;
    dialect::DirectSink<T> sink(out, forbid_views);

    if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
        if (static_cast<size_t>(end - p) < 2u || p[0] != '-' || p[1] != ' ') return false;
        bool finished = false;
        const bool ok = sink.template enter_array<false>(0u, bom, [&](auto& arr, Error&) {
            finished = drain_yaml_block_seq(p, safe_end, end, saw_non_ascii, 0, arr);
            return finished;
        }, err);
        if (!ok || !finished || p != end) return false;
        if (validate_utf8 && saw_non_ascii && !check_yaml_utf8(sv, bom, err)) { hard_err = true; return false; }
        return true;
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        if constexpr (reflect::field_count_v<Clean> > 0u && reflect::field_count_v<Clean> <= 64u) {
        bool flat_ok = false;
        (void)sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error&) {
            flat_ok = try_decode_flat_struct_scope<YAML_PLAIN_SPEC>(
                p, safe_end, saw_non_ascii, "", ": ", "\n", root_obj,
                [&](const char*& q, const char* lim) noexcept {
                    while (q < lim && *q == '\n') ++q;
                    return q == lim;
                }, end);
            return flat_ok;
        }, err);
        if (flat_ok && p == end) {
            if (validate_utf8 && saw_non_ascii && !check_yaml_utf8(sv, bom, err)) { hard_err = true; return false; }
            return true;
        }

        p = base;
        while (p < end && *p == '\n') ++p;
        saw_non_ascii = false;
        bool deopt = false;
        uint64_t seen_root_mask = 0ULL;
        const bool ok = sink.template enter_object<false>(0u, bom, [&](auto& root_obj, Error& re) -> bool {
            while (p < end) {
                while (p < end && *p == '\n') ++p;
                if (p >= end) break;
                const char* const k0 = p;
                if ((static_cast<uint8_t>((*p | 0x20) - 'a') > 25u) && *p != '_') { deopt = true; return false; }
                while (p < end && kIdentByteLut[static_cast<uint8_t>(*p)]) ++p;
                if (p == k0 || static_cast<size_t>(end - p) < 2u || p[0] != ':' || p[1] != '\n') { deopt = true; return false; }
                const std::string_view key_sv(k0, static_cast<size_t>(p - k0));
                const int fidx = reflect::CompileTimeKeyMap<Clean>::lookup(key_sv, false);
                if (fidx < 0 || (seen_root_mask & (1ULL << fidx)) != 0ULL) { deopt = true; return false; }
                seen_root_mask |= (1ULL << fidx);
                const size_t koff = bom + static_cast<size_t>(k0 - base);
                p += 2u;
                const char* const item_ls = p;
                while (p < end && *p == ' ') ++p;
                const int ind = static_cast<int>(p - item_ls);
                if (ind < 0 || ind > 22 || p >= end) { deopt = true; return false; }

                const dialect::StringToken ktok{key_sv, dialect::StringOrigin::InputBorrowed, koff};
                bool field_ok = false;
                if (static_cast<size_t>(end - p) >= 2u && p[0] == '-' && p[1] == ' ') {
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_array<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& arr, Error&) {
                            field_ok = drain_yaml_block_seq(p, safe_end, end, saw_non_ascii, ind, arr);
                            return field_ok;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !field_ok) { deopt = true; return false; }
                } else if (ind > 0) {
                    p = item_ls;
                    char fl[24], nl[25];
                    std::memset(fl, ' ', static_cast<size_t>(ind));
                    nl[0] = '\n';
                    std::memset(nl + 1, ' ', static_cast<size_t>(ind));
                    const bool k_ok = root_obj.on_key(ktok, [&](auto& sub_sink, Error& se) {
                        return sub_sink.template enter_object<false>(0u, bom + static_cast<size_t>(p - base), [&](auto& sub_obj, Error&) {
                            field_ok = try_decode_flat_struct_scope<YAML_PLAIN_SPEC>(
                                p, safe_end, saw_non_ascii,
                                std::string_view(fl, static_cast<size_t>(ind)), ": ",
                                std::string_view(nl, static_cast<size_t>(ind + 1)), sub_obj,
                                [&](const char*& rq, const char* lim) noexcept {
                                    if (rq < lim && *rq != '\n') return false;
                                    while (rq < lim && *rq == '\n') ++rq;
                                    return rq == lim || *rq != ' ';
                                }, end);
                            return field_ok;
                        }, se);
                    }, [&](Error&) noexcept { deopt = true; return false; }, re);
                    if (!k_ok || !field_ok) { deopt = true; return false; }
                } else {
                    deopt = true;
                    return false;
                }
            }
            return p == end;
        }, err);
        if (!ok || deopt || p != end) return false;
        if (validate_utf8 && saw_non_ascii && !check_yaml_utf8(sv, bom, err)) { hard_err = true; return false; }
        return true;
        }
    }
    return false;
}

template <typename T>
[[nodiscard]] __attribute__((noinline)) Result<void> read_yaml_direct_slow(
    std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8) {
    bool hard_err = false;
    Error fast_err{};
    if (try_drain_yaml_direct(raw_input, forbid_views, validate_utf8, out, hard_err, fast_err)) return {};
    if (hard_err) return fast_err;
    std::string_view body_sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(body_sv);
    auto& ys = tls_yaml_scratch();
    ys.reset_for_parse();
    auto& scratch = CoreStagingTree::tls_scratch();
    YamlDirectEngine<T> engine(raw_input, body_sv, bom, forbid_views, validate_utf8, ys.arena, scratch.fast_dedup, out, ys);
    auto res = engine.run();
    scratch.fast_dedup.release_if_huge(262144u);
    return res;
}

template <typename T>
[[nodiscard]] Result<void> read_yaml_direct(
    std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) [[unlikely]] return size_err;
    bool hard_err = false;
    Error fast_err{};
    if (try_drain_yaml_root_seq_map(raw_input, forbid_views, validate_utf8, out, hard_err, fast_err)) [[likely]] return {};
    if (hard_err) [[unlikely]] return fast_err;
    return read_yaml_direct_slow(raw_input, out, forbid_views, validate_utf8);
}

struct YamlCoreDialect {
    static constexpr Format kFormat = Format::Yaml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view raw_input, bool validate_utf8 = true) {
        return validate_yaml_core(raw_input, validate_utf8);
    }
    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return parse_yaml_dom_core(doc, raw_input, validate_utf8);
    }
    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, bool validate_utf8 = true) {
        return read_yaml_direct(raw_input, out, forbid_views, validate_utf8);
    }
};

} // namespace flexser::core::yaml_core

namespace flexser::core {
using YamlCoreDialect = yaml_core::YamlCoreDialect;
} // namespace flexser::core
