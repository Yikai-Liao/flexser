// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml.hpp — Unified Single-Pass Arena-Backed YAML 1.2 Engine & Emitter
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. YamlLexSession (compiled in src/formats/yaml.cpp) owns YAML 1.2
//          Core Schema classification, directives (%YAML/%TAG/---/...),
//          block scalars (|/>), quoted/plain multiline folding, flow []/{},
//          and zero-allocation source-span anchor/cycle tracking.
//       2. YamlDirectDriver streams directly into DirectSink<T> / ValidateSink
//          with zero Document allocation and zero whole-file fallback, locally
//          draining clean block sequences/structs via core/shape_cache.hpp and
//          resolving *alias and << merge inheritance via source-span replay.
//   - Caller obligations: Standard flexser::yaml::parse / from_yaml / to_yaml.
//   - Failure semantics: Reports exact byte offsets on YAML 1.2 syntax, cyclic
//     or undefined aliases, expansion budget overflow, UTF-8, or view lifetime
//     violations.
// ============================================================================

#include <flexser/core/block_engine.hpp>
#include <flexser/core/facade.hpp>
#include <flexser/core/line_engine.hpp>
#include <flexser/core/shape_cache.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::yaml {

namespace detail {

[[nodiscard]] NodeKind classify_yaml_core_scalar(std::string_view s) noexcept;

[[nodiscard]] FLEXSER_AINLINE bool is_yaml_plain_strictly_string(const char* s0, uint32_t len) noexcept {
    if (len == 0u) [[unlikely]] return false;
    const uint8_t c0 = static_cast<uint8_t>(*s0);
    const uint8_t lo = c0 | 0x20u;
    if (static_cast<uint8_t>(lo - 'a') < 26u) [[likely]] {
        if (len != 4u && len != 5u) [[likely]] return true;
        if (lo != 'n' && lo != 't' && lo != 'f') [[likely]] return true;
    } else if (static_cast<uint8_t>(c0 - '0') <= 9u) {
        return classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
    } else if (c0 != '+' && c0 != '-' && c0 != '.' && c0 != '~') {
        return true;
    }
    return classify_yaml_core_scalar(std::string_view(s0, len)) == NodeKind::String;
}

inline constexpr core::PlainScalarSpec kYamlPlainSpec{
    true, 0u, &is_yaml_plain_strictly_string};

struct YamlTagRef {
    std::string_view direct{};
    uint32_t arena_off = 0;
    uint32_t arena_len = 0;
    [[nodiscard]] constexpr bool empty() const noexcept { return direct.empty() && arena_len == 0u; }
};

struct YamlNodeProps {
    std::string_view anchor{};
    YamlTagRef tag{};
    size_t offset = 0;
};

struct YamlScalarTok {
    std::string_view sv{};
    NodeKind kind = NodeKind::Null;
    bool in_arena = false;
    bool plain_style = false;
    bool is_merge_key = false;
    bool bool_val = false;
    size_t src_off = 0;
};

struct MergeSourceSpan {
    size_t pos = 0;
    int parent_indent = -1;
    bool in_flow = false;
    uint32_t anchor_idx = 0xFFFFFFFFu;
};

class YamlLexSession {
public:
    struct AnchorRec {
        std::string_view name{};
        uint64_t name_w0 = 0;
        uint32_t dom_tape_idx = 0;
        size_t src_pos = 0;
        int parent_indent = -1;
        bool in_flow = false;
        bool open = false;
    };

    struct BLine {
        uint32_t off = 0;
        uint32_t len = 0;
        int sp = 0;
        bool blank = false;
        bool more = false;
    };

    struct TagHandle {
        std::string_view handle{};
        std::string_view prefix{};
    };

    YamlLexSession(std::string_view raw_input, bool validate_utf8, StringArena& arena);

    [[nodiscard]] bool check_bom_and_prolog(Error& out_err);
    [[nodiscard]] bool finish_stream(Error& out_err);
    [[nodiscard]] Error normalize_error(Error e) const noexcept;

    [[nodiscard]] std::string_view src() const noexcept { return src_; }
    [[nodiscard]] const char* base() const noexcept { return src_.data(); }
    [[nodiscard]] const char* end() const noexcept { return src_.data() + src_.size(); }
    [[nodiscard]] const char* safe_end() const noexcept { return safe_end_; }
    [[nodiscard]] size_t pos() const noexcept { return pos_; }
    void set_pos(size_t p) noexcept { pos_ = p; }
    [[nodiscard]] size_t bom() const noexcept { return bom_; }
    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] char peek(size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }
    [[nodiscard]] bool& saw_non_ascii_ref() noexcept { return saw_non_ascii_; }
    [[nodiscard]] size_t& budget_ref() noexcept { return budget_; }

    [[nodiscard]] bool fail(Error& err, ErrorCode c, size_t off, const char* msg) const noexcept {
        err = Error{c, bom_ + off, msg};
        return false;
    }
    [[nodiscard]] bool charge(size_t bytes, size_t off, Error& err) noexcept {
        if (bytes > budget_) return fail(err, ErrorCode::InputTooLarge, off, "YAML expansion budget exceeded");
        budget_ -= bytes;
        return true;
    }

    [[nodiscard]] int current_column() const noexcept;
    [[nodiscard]] bool at_line_start() const noexcept;
    [[nodiscard]] bool at_doc_start_marker() const noexcept;
    [[nodiscard]] bool at_doc_end_marker() const noexcept;
    void skip_inline_ws() noexcept;
    void skip_to_eol() noexcept;
    bool consume_newline() noexcept;
    void skip_blank_and_comments() noexcept;
    void skip_flow_ws() noexcept;
    [[nodiscard]] bool advance_to_block_token(int& out_col, Error& err, int min_tab_free_indent = 0);
    [[nodiscard]] bool starts_block_mapping_at_pos() const noexcept;

    [[nodiscard]] bool parse_properties(YamlNodeProps& props, bool in_flow, Error& err);
    [[nodiscard]] bool parse_alias_name(std::string_view& out_name, size_t& out_off, Error& err);
    [[nodiscard]] uint32_t register_anchor(
        std::string_view name, uint32_t dom_tape_idx, size_t src_pos, int parent_indent, bool in_flow, bool open);
    void close_anchor(uint32_t anchor_id) noexcept {
        if (anchor_id < anchors_.size()) anchors_[anchor_id].open = false;
    }
    [[nodiscard]] const AnchorRec* find_anchor(std::string_view name, uint32_t* out_idx = nullptr) const noexcept;
    [[nodiscard]] const AnchorRec& anchor_at(uint32_t idx) const noexcept { return anchors_[idx]; }

    [[nodiscard]] bool parse_quoted_scalar(char q, int min_cont_indent, bool in_flow, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool parse_block_scalar(int parent_indent, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool parse_plain_scalar(int min_cont_indent, bool in_flow, bool stop_at_colon, YamlScalarTok& out, Error& err);
    [[nodiscard]] bool apply_scalar_tag(YamlScalarTok& tok, const YamlTagRef& tag, size_t off, Error& err) const noexcept;
    [[nodiscard]] bool validate_container_tag(NodeKind kind, const YamlTagRef& tag, size_t off, Error& err) const noexcept;

    [[nodiscard]] FLEXSER_AINLINE bool try_lex_fast_bare_key(bool in_flow, YamlScalarTok& out) noexcept {
        const size_t n = src_.size();
        if (pos_ + 2u >= n) return false;
        const char* const b = src_.data();
        const char c0 = b[pos_];
        if (c0 == '<' && b[pos_ + 1u] == '<' && b[pos_ + 2u] == ':') {
            const bool sep = (pos_ + 3u == n) || b[pos_ + 3u] == ' ' || b[pos_ + 3u] == '\t' ||
                             b[pos_ + 3u] == '\n' || b[pos_ + 3u] == '\r' ||
                             (in_flow && (b[pos_ + 3u] == ',' || b[pos_ + 3u] == '}'));
            if (!sep) return false;
            out = YamlScalarTok{std::string_view(b + pos_, 2u), NodeKind::String, false, true, true, false, bom_ + pos_};
            pos_ += 2u;
            return true;
        }
        if ((static_cast<uint8_t>((c0 | 0x20) - 'a') > 25u) && c0 != '_') return false;
        size_t p = pos_ + 1u;
        while (p < n && simd::is_ident_char(b[p])) ++p;
        if (p >= n || b[p] != ':') return false;
        const bool sep = (p + 1u == n) || b[p + 1u] == ' ' || b[p + 1u] == '\t' ||
                         b[p + 1u] == '\n' || b[p + 1u] == '\r' ||
                         (in_flow && (b[p + 1u] == ',' || b[p + 1u] == '}'));
        if (!sep) return false;
        out = YamlScalarTok{std::string_view(b + pos_, p - pos_), NodeKind::String, false, true, false, false, bom_ + pos_};
        pos_ = p;
        return true;
    }

private:
    std::string_view raw_input_{};
    std::string_view src_{};
    const char* safe_end_ = nullptr;
    size_t bom_ = 0;
    size_t pos_ = 0;
    size_t budget_ = 0;
    bool validate_utf8_ = true;
    bool saw_non_ascii_ = false;
    StringArena& arena_;
    std::string scratch_str_{};
    PodBuffer<BLine> blines_{};
    std::vector<AnchorRec> anchors_{};
    std::array<TagHandle, 16> tag_handles_{};
    size_t num_tag_handles_ = 0;
};

struct LongKeyRec {
    uint32_t scope_id = 0;
    uint32_t off = 0;
    uint32_t len = 0;
    bool in_arena = false;
};

class YamlDirectDriver {
public:
    static constexpr size_t kMaxStaticDepth = 16u;
    static constexpr size_t kMaxRuntimeDepth = 256u;

    YamlDirectDriver(YamlLexSession& s, StringArena& arena, core::FastKeyDedupTable& dedup) noexcept
        : s_(s), arena_(arena), dedup_(dedup) {}

    template <typename Sink>
    [[nodiscard]] bool run_root(Sink& sink, Error& err) {
        int col = -1;
        if (!s_.advance_to_block_token(col, err)) return false;
        if (s_.eof() || s_.at_doc_end_marker()) {
            return sink.on_null(s_.bom() + s_.pos(), err);
        }
        return parse_block_node<0u>(sink, -1, true, 0u, err);
    }

private:
    [[nodiscard]] std::string_view view_saved_key(uint32_t off, uint32_t len, bool in_arena) const noexcept {
        return in_arena ? arena_.view(off, len) : std::string_view(s_.base() + off, len);
    }

    [[nodiscard]] bool insert_scope_key(
        core::ScopeKeyGuard& guard, std::string_view ksv, bool in_arena, size_t koff_src, Error& err) {
        uint32_t off = 0;
        if (in_arena) {
            off = static_cast<uint32_t>(ksv.data() - arena_.base());
        } else {
            off = static_cast<uint32_t>(ksv.data() - s_.base());
        }
        const char* kptr = in_arena ? (arena_.base() + off) : (s_.base() + off);
        const char* kend = in_arena ? (arena_.base() + arena_.size()) : s_.end();
        const auto res = guard.insert_unique(kptr, ksv.size(), kend, dedup_, dedup_init_, s_.src().size());
        if (res == core::KeyCheckResult::DuplicateExact) {
            err = Error{ErrorCode::InvalidSyntax, koff_src, "duplicate YAML mapping key"};
            return false;
        }
        if (res == core::KeyCheckResult::PossibleLongDuplicate) {
            for (size_t i = 0; i < long_keys_.size(); ++i) {
                const auto& lk = long_keys_[i];
                if (lk.scope_id == guard.scope_id && lk.len == ksv.size() &&
                    flexser::detail::fast_eq(view_saved_key(lk.off, lk.len, lk.in_arena), ksv)) {
                    err = Error{ErrorCode::InvalidSyntax, koff_src, "duplicate YAML mapping key"};
                    return false;
                }
            }
        }
        if (ksv.size() > 8u) {
            long_keys_.push_back(LongKeyRec{guard.scope_id, off, static_cast<uint32_t>(ksv.size()), in_arena});
        }
        return true;
    }

    template <typename Sink>
    [[nodiscard]] bool emit_scalar_to_sink(Sink& sink, const YamlScalarTok& tok, Error& err) {
        switch (tok.kind) {
            case NodeKind::Null:  return sink.on_null(tok.src_off, err);
            case NodeKind::Bool:  return sink.on_bool(tok.bool_val, tok.src_off, err);
            case NodeKind::Int: {
                const auto iv = num::parse_i64(tok.sv);
                if (iv) return sink.on_i64(*iv, tok.src_off, err);
                const auto uv = num::parse_u64(tok.sv);
                if (uv) return sink.on_u64(*uv, tok.src_off, err);
                return s_.fail(err, ErrorCode::InvalidSyntax, tok.src_off - s_.bom(), "YAML integer overflow");
            }
            case NodeKind::Float: {
                double dv = 0.0;
                if (tok.sv == ".nan" || tok.sv == ".NaN" || tok.sv == ".NAN") dv = std::numeric_limits<double>::quiet_NaN();
                else if (tok.sv == ".inf" || tok.sv == ".Inf" || tok.sv == ".INF" ||
                         tok.sv == "+.inf" || tok.sv == "+.Inf" || tok.sv == "+.INF") dv = std::numeric_limits<double>::infinity();
                else if (tok.sv == "-.inf" || tok.sv == "-.Inf" || tok.sv == "-.INF") dv = -std::numeric_limits<double>::infinity();
                else {
                    const auto pv = num::parse_f64(tok.sv);
                    if (!pv) return s_.fail(err, ErrorCode::InvalidSyntax, tok.src_off - s_.bom(), "invalid YAML float");
                    dv = *pv;
                }
                return sink.on_f64(dv, tok.src_off, err);
            }
            default: {
                const dialect::StringToken st{
                    tok.sv,
                    tok.in_arena ? dialect::StringOrigin::ScratchUnescaped : dialect::StringOrigin::InputBorrowed,
                    tok.src_off};
                return sink.on_string(st, err);
            }
        }
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool replay_alias_to_sink(
        Sink& sink, size_t alias_off, uint32_t anchor_idx, size_t rt_depth, Error& err) {
        if (rt_depth > kMaxRuntimeDepth)
            return s_.fail(err, ErrorCode::DepthLimitExceeded, alias_off, "YAML alias nesting depth exceeded");
        const auto& rec = s_.anchor_at(anchor_idx);
        if (rec.open) return s_.fail(err, ErrorCode::InvalidSyntax, alias_off, "cyclic YAML alias");
        if (!s_.charge(32u, alias_off, err)) return false;
        const size_t saved = s_.pos();
        s_.set_pos(rec.src_pos);
        const bool ok = rec.in_flow
            ? parse_flow_node<Depth>(sink, rt_depth + 1u, false, err, true)
            : parse_inline_or_nested_value<Depth>(sink, rec.parent_indent, rt_depth + 1u, err, true);
        s_.set_pos(saved);
        return ok;
    }

    [[nodiscard]] bool collect_merge_value(
        int map_indent, bool in_flow, size_t rt_depth,
        std::array<MergeSourceSpan, 16>& merges, size_t& nmerges, Error& err) {
        if (rt_depth > kMaxRuntimeDepth)
            return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML merge depth exceeded");
        if (in_flow) s_.skip_flow_ws();
        else s_.skip_inline_ws();

        auto push_alias = [&](Error& e) -> bool {
            std::string_view aname{};
            size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, e)) return false;
            uint32_t aidx = 0;
            const auto* rec = s_.find_anchor(aname, &aidx);
            if (!rec) return s_.fail(e, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias in merge");
            if (rec->open) return s_.fail(e, ErrorCode::InvalidSyntax, aoff, "cyclic YAML alias in merge");
            if (nmerges < merges.size()) merges[nmerges++] = MergeSourceSpan{rec->src_pos, rec->parent_indent, rec->in_flow, aidx};
            return true;
        };

        if (!in_flow && (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#')) {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int col = -1;
            if (!s_.advance_to_block_token(col, err, map_indent)) return false;
            if (col < 0) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "empty YAML merge value");
            if (s_.peek() == '-' && (s_.pos() + 1u >= s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                const int seq_ind = col;
                while (!s_.eof()) {
                    int ic = -1;
                    if (!s_.advance_to_block_token(ic, err, seq_ind - 1)) return false;
                    if (ic != seq_ind || s_.at_doc_start_marker() || s_.at_doc_end_marker() || s_.peek() != '-') break;
                    s_.set_pos(s_.pos() + 1u);
                    s_.skip_inline_ws();
                    if (s_.peek() == '*') {
                        if (!push_alias(err)) return false;
                    } else {
                        const size_t mp = s_.pos();
                        if (nmerges < merges.size()) merges[nmerges++] = MergeSourceSpan{mp, seq_ind, false, 0xFFFFFFFFu};
                        dialect::ValidateSink vs{};
                        if (!parse_inline_or_nested_value<kMaxStaticDepth>(vs, seq_ind, rt_depth + 1u, err)) return false;
                    }
                }
                return true;
            }
        }
        if (s_.peek() == '*') return push_alias(err);
        if (s_.peek() == '[') {
            s_.set_pos(s_.pos() + 1u);
            s_.skip_flow_ws();
            while (!s_.eof() && s_.peek() != ']') {
                if (s_.peek() == '*') {
                    if (!push_alias(err)) return false;
                } else if (s_.peek() == '{') {
                    const size_t mp = s_.pos();
                    if (nmerges < merges.size()) merges[nmerges++] = MergeSourceSpan{mp, -1, true, 0xFFFFFFFFu};
                    dialect::ValidateSink vs{};
                    if (!parse_flow_node<kMaxStaticDepth>(vs, rt_depth + 1u, false, err)) return false;
                } else {
                    return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML merge sequence item must be mapping");
                }
                s_.skip_flow_ws();
                if (s_.peek() == ',') { s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws(); }
            }
            if (s_.peek() != ']') return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "unclosed '[' in YAML merge");
            s_.set_pos(s_.pos() + 1u);
            return true;
        }
        const size_t mp = s_.pos();
        if (nmerges < merges.size()) merges[nmerges++] = MergeSourceSpan{mp, map_indent, in_flow, 0xFFFFFFFFu};
        dialect::ValidateSink vs{};
        return in_flow
            ? parse_flow_node<kMaxStaticDepth>(vs, rt_depth + 1u, false, err)
            : parse_inline_or_nested_value<kMaxStaticDepth>(vs, map_indent, rt_depth + 1u, err);
    }

    template <size_t Depth, typename ObjScope>
    [[nodiscard]] bool replay_merge_span(
        ObjScope& dst_obj, core::ScopeKeyGuard& dst_guard,
        const MergeSourceSpan& ms, size_t rt_depth, Error& err) {
        if (rt_depth > kMaxRuntimeDepth)
            return s_.fail(err, ErrorCode::DepthLimitExceeded, ms.pos, "YAML merge depth exceeded");
        if (!s_.charge(32u, ms.pos, err)) return false;
        const size_t saved = s_.pos();
        s_.set_pos(ms.pos);
        bool ok = false;
        YamlNodeProps props{};
        if (s_.parse_properties(props, ms.in_flow, err)) {
            if (ms.in_flow) s_.skip_flow_ws();
            else {
                int col = -1;
                if (!s_.eof() && (s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#')) {
                    if (s_.peek() == '#') s_.skip_to_eol();
                    (void)s_.consume_newline();
                }
                if (!s_.advance_to_block_token(col, err)) { s_.set_pos(saved); return false; }
            }
            if (s_.peek() == '{') {
                ok = parse_flow_mapping_into<Depth>(dst_obj, &dst_guard, rt_depth + 1u, props, err);
            } else if (!ms.in_flow && s_.starts_block_mapping_at_pos()) {
                ok = parse_block_mapping_into<Depth>(dst_obj, &dst_guard, s_.current_column(), rt_depth + 1u, props, err);
            } else {
                ok = s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML merge target is not a mapping");
            }
        }
        s_.set_pos(saved);
        return ok;
    }

    [[nodiscard]] bool parse_key_scalar(int map_indent, bool in_flow, YamlScalarTok& ktok, Error& err) {
        if (s_.try_lex_fast_bare_key(in_flow, ktok)) [[likely]] return true;
        if (s_.peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, err)) return false;
            uint32_t aidx = 0;
            const auto* rec = s_.find_anchor(aname, &aidx);
            if (!rec || rec->open) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "invalid alias key");
            const size_t saved = s_.pos();
            s_.set_pos(rec->src_pos);
            const bool ok = parse_key_scalar(rec->parent_indent, rec->in_flow, ktok, err);
            s_.set_pos(saved);
            return ok;
        }
        YamlNodeProps kprops{};
        const size_t koff = s_.pos();
        const size_t span_before_props = s_.pos();
        (void)span_before_props;
        if (!s_.parse_properties(kprops, in_flow, err)) return false;
        const size_t val_pos = s_.pos();
        uint32_t aid = 0xFFFFFFFFu;
        if (!kprops.anchor.empty()) aid = s_.register_anchor(kprops.anchor, 0u, val_pos, map_indent, in_flow, false);
        if (in_flow) s_.skip_flow_ws();
        else s_.skip_inline_ws();
        if (s_.eof() || (!in_flow && (s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#')) ||
            (in_flow && (s_.peek() == ':' || s_.peek() == ',' || s_.peek() == '}'))) {
            ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + koff};
            return s_.apply_scalar_tag(ktok, kprops.tag, koff, err);
        }
        if (s_.peek() == '[' || s_.peek() == '{')
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "YAML mapping key must be scalar");
        const bool ok = (s_.peek() == '"' || s_.peek() == '\'')
            ? s_.parse_quoted_scalar(s_.peek(), in_flow ? 0 : (map_indent + 1), in_flow, ktok, err)
            : s_.parse_plain_scalar(in_flow ? 0 : (map_indent + 1), in_flow, true, ktok, err);
        if (!ok) return false;
        (void)aid;
        return s_.apply_scalar_tag(ktok, kprops.tag, koff, err);
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_flow_sequence(Sink& sink, size_t rt_depth, const YamlNodeProps& props, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t soff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        s_.set_pos(s_.pos() + 1u);
        s_.skip_flow_ws();
        if constexpr (Depth < kMaxStaticDepth) {
            return sink.template enter_array<false>(0u, s_.bom() + soff, [&](auto& arr, Error& ae) -> bool {
                if (s_.peek() == ']') { s_.set_pos(s_.pos() + 1u); return true; }
                for (;;) {
                    if (!s_.charge(1u, soff, ae)) return false;
                    s_.skip_flow_ws();
                    if (s_.eof()) return s_.fail(ae, ErrorCode::UnexpectedEof, s_.pos(), "unclosed YAML '['");
                    if (!arr.next_element([&](auto& esink, Error& ee) -> bool {
                            const size_t e_pos = s_.pos();
                            if (s_.peek() == ':') {
                                return esink.template enter_object<false>(0u, s_.bom() + e_pos, [&](auto& mobj, Error& me) {
                                    s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws();
                                    return mobj.on_key(
                                        dialect::StringToken{"", dialect::StringOrigin::InputBorrowed, s_.bom() + e_pos},
                                        [&](auto& vs, Error& ve) {
                                            if (s_.peek() == ',' || s_.peek() == ']') return vs.on_null(s_.bom() + s_.pos(), ve);
                                            return parse_flow_node<Depth + 1u>(vs, rt_depth + 1u, false, ve);
                                        },
                                        [&](Error& se) {
                                            if (s_.peek() == ',' || s_.peek() == ']') return true;
                                            dialect::ValidateSink dvs{};
                                            return parse_flow_node<kMaxStaticDepth>(dvs, rt_depth + 1u, false, se);
                                        }, me);
                                }, ee);
                            }
                            return parse_flow_node<Depth + 1u>(esink, rt_depth + 1u, false, ee);
                        }, ae)) return false;
                    s_.skip_flow_ws();
                    if (s_.peek() == ']') { s_.set_pos(s_.pos() + 1u); return true; }
                    if (s_.peek() == ',') {
                        s_.set_pos(s_.pos() + 1u);
                        s_.skip_flow_ws();
                        if (s_.peek() == ']') { s_.set_pos(s_.pos() + 1u); return true; }
                        continue;
                    }
                    return s_.fail(ae, ErrorCode::InvalidSyntax, s_.pos(), "expected ',' or ']' in YAML flow sequence");
                }
            }, err);
        } else {
            dialect::ValidateSink vs{};
            return parse_flow_sequence<0u>(vs, rt_depth, props, err);
        }
    }

    [[nodiscard]] bool merged_guard_contains(const core::ScopeKeyGuard& guard, std::string_view ksv, bool in_arena) const noexcept {
        const char* kptr = ksv.data();
        const char* kend = in_arena ? (arena_.base() + arena_.size()) : s_.end();
        if (!guard.contains(kptr, ksv.size(), kend, dedup_)) return false;
        if (ksv.size() <= 8u) return true;
        for (size_t i = 0; i < long_keys_.size(); ++i) {
            const auto& lk = long_keys_[i];
            if (lk.scope_id == guard.scope_id && lk.len == ksv.size() &&
                flexser::detail::fast_eq(view_saved_key(lk.off, lk.len, lk.in_arena), ksv)) {
                return true;
            }
        }
        return false;
    }

    template <size_t Depth, typename ObjScope, typename ParseValFn, typename SkipValFn>
    [[nodiscard]] bool dispatch_map_kv(
        ObjScope& obj, core::ScopeKeyGuard& active_guard, bool is_merge_replay,
        const YamlScalarTok& ktok, ParseValFn&& parse_val, SkipValFn&& skip_val, Error& err) {
        const dialect::StringToken st_key{
            ktok.sv,
            ktok.in_arena ? dialect::StringOrigin::ScratchUnescaped : dialect::StringOrigin::InputBorrowed,
            ktok.src_off};
        if (is_merge_replay) {
            if (merged_guard_contains(active_guard, ktok.sv, ktok.in_arena)) {
                return skip_val(err);
            }
            if (!insert_scope_key(active_guard, ktok.sv, ktok.in_arena, ktok.src_off, err)) return false;
            return dialect::dispatch_merged_key(obj, st_key, std::forward<ParseValFn>(parse_val),
                                                std::forward<SkipValFn>(skip_val), err);
        }
        if (!insert_scope_key(active_guard, ktok.sv, ktok.in_arena, ktok.src_off, err)) return false;
        return obj.on_key(st_key, std::forward<ParseValFn>(parse_val), std::forward<SkipValFn>(skip_val), err);
    }

    template <size_t Depth, typename ObjScope>
    [[nodiscard]] bool parse_flow_mapping_into(
        ObjScope& obj, core::ScopeKeyGuard* merge_guard,
        size_t rt_depth, const YamlNodeProps& props, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t moff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;
        s_.set_pos(s_.pos() + 1u);
        s_.skip_flow_ws();

        core::ScopeKeyGuard own_guard{};
        if (!merge_guard) own_guard.init(++next_scope_id_);
        core::ScopeKeyGuard& g = merge_guard ? *merge_guard : own_guard;
        const bool is_replay = (merge_guard != nullptr);

        std::array<MergeSourceSpan, 16> merges;
        size_t nmerges = 0;

        if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); return true; }
        for (;;) {
            if (!s_.charge(1u, moff, err)) return false;
            s_.skip_flow_ws();
            if (s_.eof()) return s_.fail(err, ErrorCode::UnexpectedEof, s_.pos(), "unclosed YAML '{'");
            if (s_.peek() == '?' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws();
            }
            YamlScalarTok ktok{};
            if (s_.peek() == ':') {
                ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + s_.pos()};
            } else {
                if (!parse_key_scalar(0, true, ktok, err)) return false;
            }
            s_.skip_flow_ws();
            const bool has_colon = (s_.peek() == ':');
            if (has_colon) { s_.set_pos(s_.pos() + 1u); s_.skip_flow_ws(); }

            if (ktok.is_merge_key && has_colon) {
                if (!collect_merge_value(-1, true, rt_depth + 1u, merges, nmerges, err)) return false;
            } else {
                auto pval = [&](auto& vs, Error& ve) -> bool {
                    if (!has_colon || s_.peek() == ',' || s_.peek() == '}') return vs.on_null(s_.bom() + s_.pos(), ve);
                    return parse_flow_node<Depth>(vs, rt_depth + 1u, false, ve);
                };
                auto sval = [&](Error& se) -> bool {
                    if (!has_colon || s_.peek() == ',' || s_.peek() == '}') return true;
                    dialect::ValidateSink dvs{};
                    return parse_flow_node<kMaxStaticDepth>(dvs, rt_depth + 1u, false, se);
                };
                if (!dispatch_map_kv<Depth>(obj, g, is_replay, ktok, pval, sval, err)) return false;
            }
            s_.skip_flow_ws();
            if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); break; }
            if (s_.peek() == ',') {
                s_.set_pos(s_.pos() + 1u);
                s_.skip_flow_ws();
                if (s_.peek() == '}') { s_.set_pos(s_.pos() + 1u); break; }
                continue;
            }
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ',' or '}' in YAML flow mapping");
        }
        for (size_t i = 0; i < nmerges; ++i) {
            if (!replay_merge_span<Depth>(obj, g, merges[i], rt_depth + 1u, err)) return false;
        }
        return true;
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_flow_node(Sink& sink, size_t rt_depth, bool is_key, Error& err, bool from_alias = false) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        s_.skip_flow_ws();
        if (s_.peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, err)) return false;
            uint32_t aidx = 0;
            if (!s_.find_anchor(aname, &aidx)) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
            return replay_alias_to_sink<Depth>(sink, aoff, aidx, rt_depth + 1u, err);
        }
        const size_t span_start = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, true, err)) return false;
        s_.skip_flow_ws();

        const bool is_container = (s_.peek() == '[' || s_.peek() == '{');
        uint32_t aid = 0xFFFFFFFFu;
        if (!from_alias && !props.anchor.empty()) {
            aid = s_.register_anchor(props.anchor, 0u, span_start, -1, true, is_container);
        }

        bool ok = false;
        if (s_.peek() == '[') {
            ok = parse_flow_sequence<Depth>(sink, rt_depth, props, err);
        } else if (s_.peek() == '{') {
            if constexpr (Depth < kMaxStaticDepth) {
                ok = sink.template enter_object<false>(0u, s_.bom() + s_.pos(), [&](auto& mobj, Error& me) {
                    return parse_flow_mapping_into<Depth + 1u>(mobj, nullptr, rt_depth, props, me);
                }, err);
            } else {
                dialect::ValidateSink::ObjectScope vobj{};
                ok = parse_flow_mapping_into<kMaxStaticDepth>(vobj, nullptr, rt_depth, props, err);
            }
        } else if (s_.eof() || s_.peek() == ',' || s_.peek() == ']' || s_.peek() == '}' || (is_key && s_.peek() == ':')) {
            YamlScalarTok tok{"", NodeKind::Null, false, true, false, false, s_.bom() + span_start};
            ok = s_.apply_scalar_tag(tok, props.tag, span_start, err) && emit_scalar_to_sink(sink, tok, err);
        } else {
            YamlScalarTok tok{};
            const bool parsed = (s_.peek() == '"' || s_.peek() == '\'')
                ? s_.parse_quoted_scalar(s_.peek(), 0, true, tok, err)
                : s_.parse_plain_scalar(0, true, is_key, tok, err);
            ok = parsed && s_.apply_scalar_tag(tok, props.tag, span_start, err) && emit_scalar_to_sink(sink, tok, err);
        }
        if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
        return ok;
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_block_sequence(
        Sink& sink, int seq_indent, size_t rt_depth, const YamlNodeProps& props, uint32_t open_aid, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t soff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Array, props.tag, soff, err)) return false;
        if constexpr (Depth < kMaxStaticDepth) {
            const bool ok = sink.template enter_array<false>(0u, s_.bom() + soff, [&](auto& arr, Error& ae) -> bool {
                char next_lead_buf[28];
                next_lead_buf[0] = '\n';
                const bool can_fast_ind = (seq_indent >= 0 && seq_indent <= 22);
                if (can_fast_ind) std::memset(next_lead_buf + 1, ' ', static_cast<size_t>(seq_indent + 2));
                const std::string_view next_lead_sv(next_lead_buf, can_fast_ind ? static_cast<size_t>(seq_indent + 3) : 0u);

                while (!s_.eof()) {
                    int col = -1;
                    if (!s_.advance_to_block_token(col, ae, seq_indent - 1)) return false;
                    if (col < seq_indent) return true;
                    if (col == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker())) return true;
                    if (col != seq_indent || s_.peek() != '-' ||
                        !(s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                        if (col > seq_indent) return s_.fail(ae, ErrorCode::InvalidSyntax, s_.pos(), "unexpected indentation in YAML block sequence");
                        return true;
                    }

                    // Local fast-path: drain contiguous clean struct items, stepping out cleanly on complex items!
                    if (can_fast_ind && s_.base() + s_.pos() < s_.safe_end()) {
                        const char* p = s_.base() + s_.pos();
                        const bool finished = core::try_drain_shaped_struct_seq<kYamlPlainSpec>(
                            p, s_.safe_end(), s_.saw_non_ascii_ref(), "- ", ": ", next_lead_sv, arr,
                            [&](const char*& q) noexcept -> core::ShapedSeqStep {
                                if (*q != '\n') return core::ShapedSeqStep::Stop;
                                const char* const nl = q + 1u;
                                if (nl == s_.end()) { q = nl; return core::ShapedSeqStep::FinishedContainer; }
                                const char* sp_p = nl;
                                while (sp_p < s_.end() && *sp_p == ' ') ++sp_p;
                                const int sp = static_cast<int>(sp_p - nl);
                                if (sp == seq_indent && sp_p + 1 < s_.end() && sp_p[0] == '-' && sp_p[1] == ' ') {
                                    q = sp_p;
                                    return core::ShapedSeqStep::Continue;
                                }
                                if ((sp < seq_indent || (sp == seq_indent && sp_p < s_.end() && *sp_p != '-')) &&
                                    sp_p < s_.end() && *sp_p != '\n' && *sp_p != '\r' && *sp_p != '#' && *sp_p != '\t') {
                                    q = nl;
                                    return core::ShapedSeqStep::FinishedContainer;
                                }
                                return core::ShapedSeqStep::Stop;
                            });
                        s_.set_pos(static_cast<size_t>(p - s_.base()));
                        if (finished) return true;
                        if (s_.eof()) return true;
                        if (!s_.advance_to_block_token(col, ae, seq_indent - 1)) return false;
                        if (col != seq_indent || s_.peek() != '-') return true;
                    }

                    if (!s_.charge(1u, s_.pos(), ae)) return false;
                    const size_t dash_off = s_.pos();
                    s_.set_pos(dash_off + 1u);
                    if (!arr.next_element([&](auto& esink, Error& ee) -> bool {
                            s_.skip_inline_ws();
                            if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
                                if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                                (void)s_.consume_newline();
                                int ccol = -1;
                                if (!s_.advance_to_block_token(ccol, ee, seq_indent)) return false;
                                if (ccol <= seq_indent || (ccol == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                                    return esink.on_null(s_.bom() + dash_off, ee);
                                }
                                return parse_block_node<Depth + 1u>(esink, seq_indent, false, rt_depth + 1u, ee);
                            }
                            return parse_block_node<Depth + 1u>(esink, seq_indent, false, rt_depth + 1u, ee);
                        }, ae)) return false;
                }
                return true;
            }, err);
            if (open_aid != 0xFFFFFFFFu) s_.close_anchor(open_aid);
            return ok;
        } else {
            dialect::ValidateSink vs{};
            return parse_block_sequence<0u>(vs, seq_indent, rt_depth, props, open_aid, err);
        }
    }

    template <size_t Depth, typename ObjScope>
    [[nodiscard]] bool parse_block_mapping_into(
        ObjScope& obj, core::ScopeKeyGuard* merge_guard,
        int map_indent, size_t rt_depth, const YamlNodeProps& props, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        const size_t moff = s_.pos();
        if (!s_.validate_container_tag(NodeKind::Object, props.tag, moff, err)) return false;

        if (!merge_guard && map_indent >= 0 && map_indent <= 22 && s_.base() + s_.pos() < s_.safe_end()) {
            char next_lead[28];
            next_lead[0] = '\n';
            std::memset(next_lead + 1, ' ', static_cast<size_t>(map_indent));
            const char* p = s_.base() + s_.pos();
            if (core::try_decode_flat_struct_scope<kYamlPlainSpec>(
                    p, s_.safe_end(), s_.saw_non_ascii_ref(), "", ": ",
                    std::string_view(next_lead, static_cast<size_t>(map_indent + 1)), obj,
                    [&](const char*& q) noexcept -> bool {
                        if (q < s_.end() && *q != '\n') return false;
                        const char* nl = (q < s_.end()) ? (q + 1u) : q;
                        const char* sp_p = nl;
                        while (sp_p < s_.end() && *sp_p == ' ') ++sp_p;
                        const int sp = static_cast<int>(sp_p - nl);
                        if (nl == s_.end() || (sp < map_indent && sp_p < s_.end() &&
                                               *sp_p != '\n' && *sp_p != '\r' && *sp_p != '#' && *sp_p != '\t')) {
                            q = nl;
                            return true;
                        }
                        return false;
                    })) {
                s_.set_pos(static_cast<size_t>(p - s_.base()));
                return true;
            }
        }

        core::ScopeKeyGuard own_guard{};
        if (!merge_guard) own_guard.init(++next_scope_id_);
        core::ScopeKeyGuard& g = merge_guard ? *merge_guard : own_guard;
        const bool is_replay = (merge_guard != nullptr);

        std::array<MergeSourceSpan, 16> merges;
        size_t nmerges = 0;

        bool first = true;
        while (!s_.eof()) {
            int col = map_indent;
            if (!first) {
                if (!s_.advance_to_block_token(col, err, map_indent - 1)) return false;
                if (col < map_indent) break;
                if (col == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker())) break;
                if (col != map_indent) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "bad indentation in YAML block mapping");
            }
            first = false;
            if (!s_.charge(1u, s_.pos(), err)) return false;

            YamlScalarTok ktok{};
            if (s_.peek() == '?' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                const size_t qoff = s_.pos();
                s_.set_pos(qoff + 1u);
                s_.skip_inline_ws();
                if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
                    if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
                    (void)s_.consume_newline();
                    int kc = -1;
                    if (!s_.advance_to_block_token(kc, err, map_indent - 1)) return false;
                    if (kc > map_indent) {
                        if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                    } else {
                        ktok = YamlScalarTok{"", NodeKind::Null, false, true, false, false, s_.bom() + qoff};
                    }
                } else {
                    if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                }
                int vc = -1;
                if (!s_.advance_to_block_token(vc, err, map_indent - 1)) return false;
                if (vc == map_indent && s_.peek() == ':' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    s_.set_pos(s_.pos() + 1u);
                } else {
                    auto pnull = [&](auto& vs, Error& ve) { return vs.on_null(ktok.src_off, ve); };
                    auto snull = [](Error&) noexcept { return true; };
                    if (!dispatch_map_kv<Depth>(obj, g, is_replay, ktok, pnull, snull, err)) return false;
                    continue;
                }
            } else {
                if (!parse_key_scalar(map_indent, false, ktok, err)) return false;
                s_.skip_inline_ws();
                if (s_.peek() != ':' || !(s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r'))
                    return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "expected ':' after YAML mapping key");
                s_.set_pos(s_.pos() + 1u);
            }

            if (ktok.is_merge_key) {
                if (!collect_merge_value(map_indent, false, rt_depth + 1u, merges, nmerges, err)) return false;
            } else {
                auto pval = [&](auto& vs, Error& ve) {
                    return parse_mapping_value_after_colon<Depth>(vs, map_indent, rt_depth + 1u, ve);
                };
                auto sval = [&](Error& se) {
                    dialect::ValidateSink dvs{};
                    return parse_mapping_value_after_colon<kMaxStaticDepth>(dvs, map_indent, rt_depth + 1u, se);
                };
                if (!dispatch_map_kv<Depth>(obj, g, is_replay, ktok, pval, sval, err)) return false;
            }
        }
        for (size_t i = 0; i < nmerges; ++i) {
            if (!replay_merge_span<Depth>(obj, g, merges[i], rt_depth + 1u, err)) return false;
        }
        return true;
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_mapping_value_after_colon(Sink& sink, int map_indent, size_t rt_depth, Error& err) {
        s_.skip_inline_ws();
        const size_t val_off = s_.pos();
        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int vc = -1;
            if (!s_.advance_to_block_token(vc, err, map_indent - 1)) return false;
            if (vc < 0 || vc < map_indent || (vc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker())))
                return sink.on_null(s_.bom() + val_off, err);
            if (vc == map_indent) {
                if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r'))
                    return parse_block_node<Depth>(sink, map_indent, true, rt_depth, err);
                return sink.on_null(s_.bom() + val_off, err);
            }
            return parse_block_node<Depth>(sink, map_indent, true, rt_depth, err);
        }
        return parse_inline_or_nested_value<Depth>(sink, map_indent, rt_depth, err);
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_inline_or_nested_value(
        Sink& sink, int parent_indent, size_t rt_depth, Error& err, bool from_alias = false) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        s_.skip_inline_ws();
        if (s_.peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, err)) return false;
            uint32_t aidx = 0;
            if (!s_.find_anchor(aname, &aidx)) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
            if (!replay_alias_to_sink<Depth>(sink, aoff, aidx, rt_depth + 1u, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline()) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML alias");
            return true;
        }

        const size_t span_start = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, false, err)) return false;
        s_.skip_inline_ws();

        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int nc = -1;
            if (!s_.advance_to_block_token(nc, err, parent_indent)) return false;
            if (nc < 0 || nc <= parent_indent || (nc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                if (nc == parent_indent && s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    uint32_t aid = (!from_alias && !props.anchor.empty()) ? s_.register_anchor(props.anchor, 0u, span_start, parent_indent, false, true) : 0xFFFFFFFFu;
                    return parse_block_sequence<Depth>(sink, nc, rt_depth, props, aid, err);
                }
                uint32_t aid = (!from_alias && !props.anchor.empty()) ? s_.register_anchor(props.anchor, 0u, span_start, parent_indent, false, false) : 0xFFFFFFFFu;
                (void)aid;
                YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, s_.bom() + span_start};
                return s_.apply_scalar_tag(ntok, props.tag, span_start, err) && emit_scalar_to_sink(sink, ntok, err);
            }
            uint32_t aid = (!from_alias && !props.anchor.empty()) ? s_.register_anchor(props.anchor, 0u, span_start, parent_indent, false, true) : 0xFFFFFFFFu;
            return parse_block_node_with_props<Depth>(sink, parent_indent, true, rt_depth, props, aid, err);
        }

        if (s_.peek() == '[' || s_.peek() == '{') {
            uint32_t aid = (!from_alias && !props.anchor.empty()) ? s_.register_anchor(props.anchor, 0u, span_start, parent_indent, false, true) : 0xFFFFFFFFu;
            bool ok = false;
            if (s_.peek() == '[') {
                ok = parse_flow_sequence<Depth>(sink, rt_depth, props, err);
            } else if constexpr (Depth < kMaxStaticDepth) {
                ok = sink.template enter_object<false>(0u, s_.bom() + s_.pos(), [&](auto& mobj, Error& me) {
                    return parse_flow_mapping_into<Depth + 1u>(mobj, nullptr, rt_depth, props, me);
                }, err);
            } else {
                dialect::ValidateSink::ObjectScope vobj{};
                ok = parse_flow_mapping_into<kMaxStaticDepth>(vobj, nullptr, rt_depth, props, err);
            }
            if (aid != 0xFFFFFFFFu) s_.close_anchor(aid);
            if (!ok) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline()) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML flow collection");
            return true;
        }

        uint32_t aid = (!from_alias && !props.anchor.empty()) ? s_.register_anchor(props.anchor, 0u, span_start, parent_indent, false, false) : 0xFFFFFFFFu;
        (void)aid;
        if (s_.peek() == '|' || s_.peek() == '>') {
            YamlScalarTok btok{};
            return s_.parse_block_scalar(parent_indent, btok, err) &&
                   s_.apply_scalar_tag(btok, props.tag, span_start, err) &&
                   emit_scalar_to_sink(sink, btok, err);
        }

        YamlScalarTok stok{};
        const char qc = s_.peek();
        if (qc == '"' || qc == '\'') {
            if (!s_.parse_quoted_scalar(qc, parent_indent + 1, false, stok, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline()) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "trailing chars after YAML quoted value");
        } else {
            if (!s_.parse_plain_scalar(parent_indent + 1, false, false, stok, err)) return false;
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            if (!s_.eof() && !s_.consume_newline()) return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "invalid ':' or trailing token in YAML scalar");
        }
        return s_.apply_scalar_tag(stok, props.tag, span_start, err) && emit_scalar_to_sink(sink, stok, err);
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_block_node_with_props(
        Sink& sink, int parent_indent, bool allow_indentless_seq, size_t rt_depth,
        const YamlNodeProps& props, uint32_t open_aid, Error& err) {
        const int col = s_.current_column();
        if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            if (col > parent_indent || (allow_indentless_seq && col == parent_indent)) {
                return parse_block_sequence<Depth>(sink, col, rt_depth, props, open_aid, err);
            }
            if (open_aid != 0xFFFFFFFFu) s_.close_anchor(open_aid);
            return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "under-indented YAML block sequence");
        }
        if (s_.starts_block_mapping_at_pos()) {
            if (col <= parent_indent) {
                if (open_aid != 0xFFFFFFFFu) s_.close_anchor(open_aid);
                return s_.fail(err, ErrorCode::InvalidSyntax, s_.pos(), "under-indented YAML block mapping");
            }
            bool ok = false;
            if constexpr (Depth < kMaxStaticDepth) {
                ok = sink.template enter_object<false>(0u, s_.bom() + s_.pos(), [&](auto& mobj, Error& me) {
                    return parse_block_mapping_into<Depth + 1u>(mobj, nullptr, col, rt_depth, props, me);
                }, err);
            } else {
                dialect::ValidateSink::ObjectScope vobj{};
                ok = parse_block_mapping_into<kMaxStaticDepth>(vobj, nullptr, col, rt_depth, props, err);
            }
            if (open_aid != 0xFFFFFFFFu) s_.close_anchor(open_aid);
            return ok;
        }
        if (open_aid != 0xFFFFFFFFu) s_.close_anchor(open_aid);
        return parse_inline_or_nested_value<Depth>(sink, parent_indent, rt_depth, err, true);
    }

    template <size_t Depth, typename Sink>
    [[nodiscard]] bool parse_block_node(
        Sink& sink, int parent_indent, bool allow_indentless_seq, size_t rt_depth, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail(err, ErrorCode::DepthLimitExceeded, s_.pos(), "YAML depth exceeded");
        int col = -1;
        if (!s_.advance_to_block_token(col, err, parent_indent)) return false;
        if (col < 0 || s_.at_doc_start_marker() || s_.at_doc_end_marker())
            return sink.on_null(s_.bom() + s_.pos(), err);
        if (s_.starts_block_mapping_at_pos()) {
            YamlNodeProps empty_p{};
            return parse_block_node_with_props<Depth>(sink, parent_indent, allow_indentless_seq, rt_depth, empty_p, 0xFFFFFFFFu, err);
        }
        if (s_.peek() == '*') {
            std::string_view aname{}; size_t aoff = 0;
            if (!s_.parse_alias_name(aname, aoff, err)) return false;
            uint32_t aidx = 0;
            if (!s_.find_anchor(aname, &aidx)) return s_.fail(err, ErrorCode::InvalidSyntax, aoff, "undefined YAML alias");
            s_.skip_inline_ws();
            if (!s_.eof() && s_.peek() == ':') {
                // Alias used as first key of a block mapping!
                s_.set_pos(aoff);
                YamlNodeProps empty_p{};
                if constexpr (Depth < kMaxStaticDepth) {
                    return sink.template enter_object<false>(0u, s_.bom() + aoff, [&](auto& mobj, Error& me) {
                        return parse_block_mapping_into<Depth + 1u>(mobj, nullptr, col, rt_depth, empty_p, me);
                    }, err);
                } else {
                    dialect::ValidateSink::ObjectScope vobj{};
                    return parse_block_mapping_into<kMaxStaticDepth>(vobj, nullptr, col, rt_depth, empty_p, err);
                }
            }
            if (!replay_alias_to_sink<Depth>(sink, aoff, aidx, rt_depth + 1u, err)) return false;
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            return true;
        }
        const size_t saved = s_.pos();
        YamlNodeProps props{};
        if (!s_.parse_properties(props, false, err)) return false;
        if (props.anchor.empty() && props.tag.empty()) {
            return parse_block_node_with_props<Depth>(sink, parent_indent, allow_indentless_seq, rt_depth, props, 0xFFFFFFFFu, err);
        }
        s_.skip_inline_ws();
        if (!s_.eof() && s_.peek() == ':' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            s_.set_pos(saved);
            YamlNodeProps empty_p{};
            if constexpr (Depth < kMaxStaticDepth) {
                return sink.template enter_object<false>(0u, s_.bom() + saved, [&](auto& mobj, Error& me) {
                    return parse_block_mapping_into<Depth + 1u>(mobj, nullptr, col, rt_depth, empty_p, me);
                }, err);
            } else {
                dialect::ValidateSink::ObjectScope vobj{};
                return parse_block_mapping_into<kMaxStaticDepth>(vobj, nullptr, col, rt_depth, empty_p, err);
            }
        }
        if (s_.eof() || s_.peek() == '\n' || s_.peek() == '\r' || s_.peek() == '#') {
            if (!s_.eof() && s_.peek() == '#') s_.skip_to_eol();
            (void)s_.consume_newline();
            int nc = -1;
            if (!s_.advance_to_block_token(nc, err, parent_indent)) return false;
            if (nc < 0 || nc <= parent_indent || (nc == 0 && (s_.at_doc_start_marker() || s_.at_doc_end_marker()))) {
                if (nc == parent_indent && allow_indentless_seq && s_.peek() == '-' &&
                    (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
                    const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, 0u, saved, parent_indent, false, true) : 0xFFFFFFFFu;
                    return parse_block_sequence<Depth>(sink, nc, rt_depth, props, aid, err);
                }
                const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, 0u, saved, parent_indent, false, false) : 0xFFFFFFFFu;
                (void)aid;
                YamlScalarTok ntok{"", NodeKind::Null, false, true, false, false, s_.bom() + saved};
                return s_.apply_scalar_tag(ntok, props.tag, saved, err) && emit_scalar_to_sink(sink, ntok, err);
            }
            const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, 0u, saved, parent_indent, false, true) : 0xFFFFFFFFu;
            return parse_block_node_with_props<Depth>(sink, parent_indent, allow_indentless_seq, rt_depth, props, aid, err);
        }
        if (s_.starts_block_mapping_at_pos()) {
            s_.set_pos(saved);
            YamlNodeProps empty_p{};
            if constexpr (Depth < kMaxStaticDepth) {
                return sink.template enter_object<false>(0u, s_.bom() + saved, [&](auto& mobj, Error& me) {
                    return parse_block_mapping_into<Depth + 1u>(mobj, nullptr, col, rt_depth, empty_p, me);
                }, err);
            } else {
                dialect::ValidateSink::ObjectScope vobj{};
                return parse_block_mapping_into<kMaxStaticDepth>(vobj, nullptr, col, rt_depth, empty_p, err);
            }
        }
        if (s_.peek() == '-' && (s_.pos() + 1u == s_.src().size() || s_.peek(1) == ' ' || s_.peek(1) == '\t' || s_.peek(1) == '\n' || s_.peek(1) == '\r')) {
            const uint32_t aid = !props.anchor.empty() ? s_.register_anchor(props.anchor, 0u, saved, parent_indent, false, true) : 0xFFFFFFFFu;
            return parse_block_sequence<Depth>(sink, col, rt_depth, props, aid, err);
        }
        s_.set_pos(saved);
        return parse_inline_or_nested_value<Depth>(sink, parent_indent, rt_depth, err);
    }

    YamlLexSession& s_;
    StringArena& arena_;
    core::FastKeyDedupTable& dedup_;
    PodBuffer<LongKeyRec> long_keys_{};
    uint32_t next_scope_id_ = 0;
    bool dedup_init_ = false;
};

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup);

[[nodiscard]] constexpr bool accept_yaml_bare_key(char c) noexcept {
    return simd::is_ident_char(c) && static_cast<uint8_t>(c - '0') > 9u && c != '-';
}

inline constexpr core::KeyFrameSpec kYamlKeySpec{"", ": ", '\0', &accept_yaml_bare_key};

inline constexpr std::array<uint8_t, 256> kYamlSpecialLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (char c : std::string_view(":#\"'\n\r")) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}();

[[nodiscard]] inline bool needs_yaml_quotes(std::string_view text) noexcept {
    if (text.empty() || text == "<<" || text == "null" || text == "Null" || text == "NULL" ||
        text == "true" || text == "True" || text == "TRUE" ||
        text == "false" || text == "False" || text == "FALSE") return true;
    const auto first = static_cast<uint8_t>(text.front());
    if (first <= 0x20 || static_cast<uint8_t>(text.back()) <= 0x20 ||
        std::string_view(R"yaml(!&*{}[],#|>@`%:"'?-+~.0123456789)yaml").find(text.front()) != std::string_view::npos)
        return true;
    for (char c : text) {
        const auto byte = static_cast<uint8_t>(c);
        if (byte < 0x20 || byte == 0x7f || kYamlSpecialLut[byte] != 0u) return true;
    }
    return false;
}

inline void put_yaml_scalar(flexser::detail::ByteSink& sink, std::string_view text) {
    if (!needs_yaml_quotes(text)) { sink.put_sv(text); return; }
    static constexpr char kDelSeq[4] = {'\\', 'x', '7', 'f'};
    flexser::detail::cfg::put_escaped_with_7f(sink, text, std::string_view(kDelSeq, 4u));
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent);

template <typename F>
void emit_yaml_kv(flexser::detail::ByteSink& sink, std::string_view fname, const char* pre_lit, uint8_t pre_len,
                  const F& raw_f, size_t indent, bool& first_in_seq, bool in_seq) {
    const auto& f = serde::detail::unwrap_all(raw_f);
    using FC = std::remove_cvref_t<decltype(f)>;
    if constexpr (reflect::is_optional_v<FC>) {
        if (!f.has_value()) {
            if (!in_seq || !first_in_seq) sink.put_spaces(indent);
            first_in_seq = false;
            if (pre_len > 0 && fname.front() != '\0') { sink.put_raw(pre_lit, pre_len); sink.put_raw("null\n", 5); }
            else { put_yaml_scalar(sink, fname); sink.put_raw(": null\n", 7); }
            return;
        }
        emit_yaml_kv(sink, fname, pre_lit, pre_len, *f, indent, first_in_seq, in_seq);
    } else {
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        auto emit_key_colon = [&](bool with_space) {
            if (pre_len > 0) {
                sink.put_raw(pre_lit, with_space ? pre_len : (pre_len - 1u));
            } else {
                put_yaml_scalar(sink, fname);
                if (with_space) sink.put_2chars(':', ' ');
                else sink.put_char(':');
            }
        };
        if constexpr (reflect::ReflectableAggregate<FC> || reflect::is_string_map_v<FC>) {
            emit_key_colon(false); sink.put_char('\n'); encode_yaml_value(sink, f, indent + 2u);
        } else if constexpr (reflect::is_vector_v<FC>) {
            if (f.size() == 0) { emit_key_colon(true); sink.put_raw("[]\n", 3); }
            else { emit_key_colon(false); sink.put_char('\n'); encode_yaml_value(sink, f, indent + 2u); }
        } else {
            emit_key_colon(true); encode_yaml_value(sink, f, indent); sink.put_char('\n');
        }
    }
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (reflect::is_optional_v<Clean>) {
        if (v.has_value()) encode_yaml_value(sink, *v, indent);
        else sink.put_raw("null", 4);
    } else if constexpr (std::is_same_v<Clean, bool>) sink.put_bool(v);
    else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) sink.put_i64(static_cast<int64_t>(v));
    else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) sink.put_u64(static_cast<uint64_t>(v));
    else if constexpr (std::is_floating_point_v<Clean>) {
        if (std::isnan(v)) sink.put_sv(".nan");
        else if (std::isinf(v)) sink.put_sv(v < 0 ? "-.inf" : ".inf");
        else sink.put_f64(v);
    } else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        put_yaml_scalar(sink, std::string_view(v));
    } else if constexpr (reflect::is_vector_v<Clean>) {
        if (v.size() == 0) { sink.put_sv("[]"); return; }
        using ElemT = typename Clean::value_type;
        for (const auto& item : v) {
            sink.put_spaces(indent);
            sink.put_2chars('-', ' ');
            if constexpr (reflect::ReflectableAggregate<ElemT>) {
                bool first = true;
                reflect::for_each_field(item, [&](std::string_view fn, const auto& f, auto ic) {
                    constexpr auto& ent = core::PreFormattedKeys<ElemT, kYamlKeySpec>::kEntries[decltype(ic)::value];
                    emit_yaml_kv(sink, fn, ent.bytes.data(), ent.len, f, indent + 2u, first, true);
                });
            } else if constexpr (reflect::is_vector_v<ElemT> || reflect::is_string_map_v<ElemT>) {
                sink.put_char('\n'); encode_yaml_value(sink, item, indent + 2u);
            } else {
                encode_yaml_value(sink, static_cast<const ElemT&>(item), indent + 2u); sink.put_char('\n');
            }
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, val] : v) {
            bool first = false;
            emit_yaml_kv(sink, k, nullptr, 0, val, indent, first, false);
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(v, [&](std::string_view fn, const auto& f, auto ic) {
            bool first = false;
            constexpr auto& ent = core::PreFormattedKeys<Clean, kYamlKeySpec>::kEntries[decltype(ic)::value];
            emit_yaml_kv(sink, fn, ent.bytes.data(), ent.len, f, indent, first, false);
        });
    }
}

} // namespace detail

struct YamlDialect {
    static constexpr Format kFormat = Format::Yaml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        auto& scratch = core::CoreStagingTree::tls_scratch();
        auto res = detail::parse_into_scratch(doc, raw_input, validate_utf8, scratch.fast_dedup);
        scratch.trim_if_huge();
        return res;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        if (!TapeBuilder::check_input_size(raw_input.size(), err)) return false;
        StringArena arena;
        auto& scratch = core::CoreStagingTree::tls_scratch();
        detail::YamlLexSession session(raw_input, validate_utf8, arena);
        if (!session.check_bom_and_prolog(err)) {
            err = session.normalize_error(err);
            scratch.trim_if_huge();
            return false;
        }
        detail::YamlDirectDriver drv(session, arena, scratch.fast_dedup);
        if (!drv.run_root(sink, err) || !session.finish_stream(err)) {
            err = session.normalize_error(err);
            scratch.trim_if_huge();
            return false;
        }
        scratch.trim_if_huge();
        return true;
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(YamlDialect, bool, true)

[[nodiscard]] std::string write_string(const Document& doc);

template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    detail::encode_yaml_value(sink, val, 0u);
    return sink.to_string();
}

} // namespace flexser::yaml
