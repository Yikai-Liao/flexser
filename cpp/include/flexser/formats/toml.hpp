// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/toml.hpp — Unified Single-Pass Zero-Fallback TOML 1.0 Engine & Emitter
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. Compiled TOML 1.0 lexer & TableState validator (DirectSession)
//          handles comments, basic/literal/multiline strings, escapes,
//          radix/underscore numbers, and RFC 3339 timestamps.
//       2. TomlDirectDriver streams directly into DirectSink<T> / ValidateSink
//          in one forward pass with zero whole-file pre-scan and zero rollback,
//          locally accelerating clean [map.key] and [[aot]] runs via core
//          shape_cache.hpp drainers and stepping seamlessly through complex
//          sections and fields.
//   - Caller obligations: Standard flexser::toml::parse / from_toml / to_toml.
//   - Failure semantics: Reports exact byte offsets on TOML 1.0 syntax, table
//     redefinition, UTF-8, or zero-copy lifetime violations.
// ============================================================================

#include <flexser/core/block_engine.hpp>
#include <flexser/core/facade.hpp>
#include <flexser/core/line_engine.hpp>
#include <flexser/core/shape_cache.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::toml {

namespace detail {

enum class PathStepKind : uint8_t {
    TraverseObject = 0,
    TraverseLastElement = 1,
    OpenHeaderObject = 2,
    AppendAotElement = 3,
};

struct KeySeg {
    std::string_view sv{};
    uint32_t off = 0;
    uint32_t len = 0;
    bool in_arena = false;
    size_t src_off = 0;
};

struct PathStep {
    KeySeg seg{};
    PathStepKind kind = PathStepKind::TraverseObject;
    bool first_visit = false;
    uint32_t table_id = 0;
};

struct ScalarTok {
    std::string_view sv{};
    NodeKind kind = NodeKind::Null;
    bool in_arena = false;
    bool bool_val = false;
    int64_t i64_val = 0;
    double f64_val = 0.0;
    size_t src_off = 0;
};

class DirectSession {
public:
    DirectSession(std::string_view sv, size_t bom, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);
    ~DirectSession() noexcept;

    [[nodiscard]] const char* base() const noexcept { return base_; }
    [[nodiscard]] const char* cur() const noexcept { return cur_; }
    [[nodiscard]] const char* end() const noexcept { return end_; }
    [[nodiscard]] const char* safe_end() const noexcept { return safe_end_; }
    void set_cur(const char* p) noexcept { cur_ = p; }
    [[nodiscard]] bool& saw_non_ascii_ref() noexcept { return saw_non_ascii_; }
    [[nodiscard]] size_t cur_src_off() const noexcept { return bom_ + static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] size_t bom_offset_of(const char* p) const noexcept { return bom_ + static_cast<size_t>(p - base_); }

    void skip_spaces() noexcept {
        while (cur_ < end_ && (*cur_ == ' ' || *cur_ == '\t')) ++cur_;
    }
    [[nodiscard]] bool consume_char(char c) noexcept {
        if (cur_ < end_ && *cur_ == c) { ++cur_; return true; }
        return false;
    }
    [[nodiscard]] bool fail_here(Error& err, const char* msg, ErrorCode code = ErrorCode::InvalidSyntax) const noexcept {
        err = Error{code, cur_src_off(), msg};
        return false;
    }

    [[nodiscard]] bool skip_lines(Error& err) noexcept;
    [[nodiscard]] bool end_statement(Error& err) noexcept;

    [[nodiscard]] bool peek_two_bare_header(std::string_view& out_s0) const noexcept;
    [[nodiscard]] bool open_fast_map_parent(
        std::string_view s0, size_t src_off, uint32_t& out_s0_tid, bool& out_first_visit, Error& err);
    [[nodiscard]] bool commit_fast_subtable(
        uint32_t s0_tid, std::string_view s1, const char* hdr_ptr, Error& err);
    [[nodiscard]] bool commit_fast_subtable_id(
        uint32_t s0_tid, std::string_view s1, const char* hdr_ptr, uint32_t& out_tid, Error& err);
    void record_fast_aot_elem(uint32_t aot_tid) noexcept;

    [[nodiscard]] bool read_and_resolve_header(
        PathStep* steps, size_t& out_nsteps, size_t max_steps,
        bool& out_is_aot, uint32_t& out_leaf_tid, Error& err);

    [[nodiscard]] int try_read_single_bare_lhs(
        uint32_t base_tid, KeySeg& out_leaf_key, Error& err);
    [[nodiscard]] bool read_and_resolve_lhs(
        uint32_t base_tid, PathStep* prefix_steps, size_t& out_nprefix,
        KeySeg& out_leaf_key, size_t max_steps, Error& err);

    [[nodiscard]] uint32_t alloc_inline_table_id();
    [[nodiscard]] bool read_scalar(ScalarTok& out, Error& err);
    [[nodiscard]] bool finalize(Error& err) noexcept;

private:
    const char* base_ = nullptr;
    const char* cur_ = nullptr;
    const char* end_ = nullptr;
    const char* safe_end_ = nullptr;
    size_t bom_ = 0;
    bool validate_utf8_ = true;
    bool saw_non_ascii_ = false;
    StringArena arena_{};
    core::CoreStagingTree::Scratch& scratch_;
    core::CoreStagingTree tree_;
};

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);

void write_dom_toml(flexser::detail::ByteSink& sink, Node obj, std::string prefix);

inline constexpr core::KeyFrameSpec kTomlKeySpec{"", " = ", '\0', &flexser::detail::cfg::accept_bare_ident};

inline void put_toml_quoted(flexser::detail::ByteSink& sink, std::string_view text) {
    flexser::detail::cfg::put_escaped_with_7f(sink, text, "\\u007f");
}

[[nodiscard]] inline std::string toml_key(std::string_view text) {
    if (!text.empty() && simd::ident_prefix(text) == text.size()) return std::string(text);
    flexser::detail::ByteSink sink(128u);
    put_toml_quoted(sink, text);
    return sink.to_string();
}

template <typename T>
constexpr bool is_array_of_tables() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean>) return is_array_of_tables<typename Clean::value_type>();
    else if constexpr (reflect::is_vector_v<Clean>) return reflect::ReflectableAggregate<typename Clean::value_type>;
    else return false;
}

template <typename T>
void encode_toml_val(flexser::detail::ByteSink& sink, const T& raw_v) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_same_v<Clean, bool>) sink.put_bool(v);
    else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) sink.put_i64(static_cast<int64_t>(v));
    else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) sink.put_u64(static_cast<uint64_t>(v));
    else if constexpr (std::is_floating_point_v<Clean>) sink.put_f64<num::FloatStyle::ForceDecimal, num::NonFiniteStyle::LowerInfNan>(v);
    else if constexpr (std::is_convertible_v<Clean, std::string_view>) put_toml_quoted(sink, std::string_view(v));
    else if constexpr (reflect::is_vector_v<Clean>) {
        sink.put_char('[');
        bool first = true;
        for (const typename Clean::value_type& item : v) {
            if (!first) sink.put_2chars(',', ' ');
            first = false;
            encode_toml_val(sink, item);
        }
        sink.put_char(']');
    }
}

template <typename T>
void encode_toml_table(flexser::detail::ByteSink& sink, const T& raw_obj, std::string_view prefix) {
    using flexser::detail::cfg::is_table_like;
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj) {
            if constexpr (!is_table_like<decltype(v)>() && !is_array_of_tables<decltype(v)>()) {
                sink.put_sv(toml_key(k)); sink.put_raw(" = ", 3); encode_toml_val(sink, v); sink.put_char('\n');
            }
        }
        for (const auto& [k, v] : obj) {
            if constexpr (is_table_like<decltype(v)>()) {
                const std::string sub = prefix.empty() ? toml_key(k) : (std::string(prefix) + "." + toml_key(k));
                if (sink.size() > 0) sink.put_char('\n');
                sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                encode_toml_table(sink, v, sub);
            }
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto ic) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (!is_table_like<FC>() && !is_array_of_tables<FC>()) {
                constexpr auto& ent = core::PreFormattedKeys<Clean, kTomlKeySpec>::kEntries[decltype(ic)::value];
                auto emit_k = [&]() {
                    if constexpr (ent.len > 0) sink.put_raw(ent.bytes.data(), ent.len);
                    else { sink.put_sv(toml_key(fn)); sink.put_raw(" = ", 3); }
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) { emit_k(); encode_toml_val(sink, *f); sink.put_char('\n'); }
                } else {
                    emit_k(); encode_toml_val(sink, f); sink.put_char('\n');
                }
            }
        });
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_rename(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (is_table_like<FC>()) {
                const std::string sub = prefix.empty() ? toml_key(fn) : (std::string(prefix) + "." + toml_key(fn));
                if constexpr (reflect::is_optional_v<FC>) {
                    if (!f.has_value()) return;
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                    encode_toml_table(sink, *f, sub);
                } else {
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                    encode_toml_table(sink, f, sub);
                }
            } else if constexpr (is_array_of_tables<FC>()) {
                const std::string sub = prefix.empty() ? toml_key(fn) : (std::string(prefix) + "." + toml_key(fn));
                for (const auto& item : f) {
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_raw("[[", 2); sink.put_sv(sub); sink.put_raw("]]\n", 3);
                    encode_toml_table(sink, item, sub);
                }
            }
        });
    }
}

[[nodiscard]] FLEXSER_AINLINE dialect::StringToken to_str_tok(const KeySeg& k) noexcept {
    return dialect::StringToken{
        k.sv,
        k.in_arena ? dialect::StringOrigin::ScratchUnescaped : dialect::StringOrigin::InputBorrowed,
        k.src_off};
}

class TomlDirectDriver {
public:
    static constexpr size_t kMaxStaticDepth = 16u;
    static constexpr size_t kMaxRuntimeDepth = 256u;

    explicit TomlDirectDriver(DirectSession& s) noexcept : s_(s) {}

    template <size_t Depth = 0, typename Sink>
    [[nodiscard]] bool parse_value(Sink& sink, size_t rt_depth, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail_here(err, "TOML nesting depth exceeded", ErrorCode::DepthLimitExceeded);
        s_.skip_spaces();
        if (s_.cur() >= s_.end()) return s_.fail_here(err, "unexpected EOF in TOML value", ErrorCode::UnexpectedEof);
        const char ch = *s_.cur();
        if (ch == '[') {
            if constexpr (Depth < kMaxStaticDepth) {
                const size_t arr_off = s_.cur_src_off();
                (void)s_.consume_char('[');
                return sink.template enter_array<false>(0u, arr_off, [&](auto& arr, Error& ae) -> bool {
                    if (!s_.skip_lines(ae)) return false;
                    while (!s_.consume_char(']')) {
                        if (!arr.next_element([&](auto& esink, Error& ee) {
                                return parse_value<Depth + 1u>(esink, rt_depth + 1u, ee);
                            }, ae)) return false;
                        if (!s_.skip_lines(ae)) return false;
                        if (s_.consume_char(']')) return true;
                        if (!s_.consume_char(',') || !s_.skip_lines(ae))
                            return s_.fail_here(ae, "expected ',' or ']' in TOML array");
                    }
                    return true;
                }, err);
            } else {
                dialect::ValidateSink vs{};
                return parse_value_validate(vs, rt_depth, err);
            }
        }
        if (ch == '{') {
            if constexpr (Depth < kMaxStaticDepth) {
                const size_t tbl_off = s_.cur_src_off();
                (void)s_.consume_char('{');
                const uint32_t inl_tid = s_.alloc_inline_table_id();
                return sink.template enter_object<false>(0u, tbl_off, [&](auto& obj, Error& oe) -> bool {
                    s_.skip_spaces();
                    if (s_.consume_char('}')) return true;
                    for (;;) {
                        if (!parse_assignment<Depth + 1u>(obj, inl_tid, rt_depth + 1u, oe)) return false;
                        s_.skip_spaces();
                        if (s_.consume_char('}')) return true;
                        if (!s_.consume_char(',')) return s_.fail_here(oe, "expected ',' or '}' in TOML inline table");
                        s_.skip_spaces();
                    }
                }, err);
            } else {
                dialect::ValidateSink vs{};
                return parse_value_validate(vs, rt_depth, err);
            }
        }
        ScalarTok tok{};
        if (!s_.read_scalar(tok, err)) return false;
        switch (tok.kind) {
            case NodeKind::Bool:  return sink.on_bool(tok.bool_val, tok.src_off, err);
            case NodeKind::Int:   return sink.on_i64(tok.i64_val, tok.src_off, err);
            case NodeKind::Float: return sink.on_f64(tok.f64_val, tok.src_off, err);
            default: {
                const dialect::StringToken st{
                    tok.sv,
                    tok.in_arena ? dialect::StringOrigin::ScratchUnescaped : dialect::StringOrigin::InputBorrowed,
                    tok.src_off};
                return sink.on_string(st, err);
            }
        }
    }

    [[nodiscard]] bool parse_value_validate(dialect::ValidateSink& vs, size_t rt_depth, Error& err) {
        if (rt_depth > kMaxRuntimeDepth) return s_.fail_here(err, "TOML nesting depth exceeded", ErrorCode::DepthLimitExceeded);
        s_.skip_spaces();
        if (s_.cur() >= s_.end()) return s_.fail_here(err, "unexpected EOF in TOML value", ErrorCode::UnexpectedEof);
        if (s_.consume_char('[')) {
            if (!s_.skip_lines(err)) return false;
            while (!s_.consume_char(']')) {
                if (!parse_value_validate(vs, rt_depth + 1u, err) || !s_.skip_lines(err)) return false;
                if (s_.consume_char(']')) return true;
                if (!s_.consume_char(',') || !s_.skip_lines(err))
                    return s_.fail_here(err, "expected ',' or ']' in TOML array");
            }
            return true;
        }
        if (s_.consume_char('{')) {
            const uint32_t inl_tid = s_.alloc_inline_table_id();
            dialect::ValidateSink::ObjectScope obj{};
            s_.skip_spaces();
            if (s_.consume_char('}')) return true;
            for (;;) {
                if (!parse_assignment<kMaxStaticDepth>(obj, inl_tid, rt_depth + 1u, err)) return false;
                s_.skip_spaces();
                if (s_.consume_char('}')) return true;
                if (!s_.consume_char(',')) return s_.fail_here(err, "expected ',' or '}' in TOML inline table");
                s_.skip_spaces();
            }
        }
        ScalarTok tok{};
        return s_.read_scalar(tok, err);
    }

    template <size_t Depth = 0, typename ObjScope>
    [[nodiscard]] bool parse_dotted_lhs(
        ObjScope& obj, const PathStep* steps, size_t idx, size_t nsteps,
        const KeySeg& leaf_key, size_t rt_depth, Error& err) {
        if (idx == nsteps) {
            return obj.on_key(
                to_str_tok(leaf_key),
                [&](auto& vsink, Error& ve) { return parse_value<Depth>(vsink, rt_depth, ve); },
                [&](Error& se) { dialect::ValidateSink vs{}; return parse_value_validate(vs, rt_depth, se); },
                err);
        }
        if constexpr (Depth < kMaxStaticDepth) {
            const PathStep& st = steps[idx];
            return obj.on_key(
                to_str_tok(st.seg),
                [&](auto& sub_sink, Error& se) {
                    auto body = [&](auto& sub_obj, Error& soe) {
                        return parse_dotted_lhs<Depth + 1u>(sub_obj, steps, idx + 1u, nsteps, leaf_key, rt_depth + 1u, soe);
                    };
                    return st.first_visit
                        ? sub_sink.template enter_object<false>(0u, st.seg.src_off, body, se)
                        : sub_sink.template enter_object<true>(0u, st.seg.src_off, body, se);
                },
                [&](Error& se) { dialect::ValidateSink vs{}; return parse_value_validate(vs, rt_depth, se); },
                err);
        } else {
            dialect::ValidateSink vs{};
            return parse_value_validate(vs, rt_depth, err);
        }
    }

    template <size_t Depth = 0, typename ObjScope>
    [[nodiscard]] bool parse_assignment(ObjScope& obj, uint32_t table_id, size_t rt_depth, Error& err) {
        KeySeg leaf_key{};
        const int fast_lhs = s_.try_read_single_bare_lhs(table_id, leaf_key, err);
        if (fast_lhs < 0) return false;
        if (fast_lhs > 0) [[likely]] {
            return obj.on_key(
                to_str_tok(leaf_key),
                [&](auto& vsink, Error& ve) { return parse_value<Depth>(vsink, rt_depth, ve); },
                [&](Error& se) { dialect::ValidateSink vs{}; return parse_value_validate(vs, rt_depth, se); },
                err);
        }
        std::array<PathStep, 64> prefix_steps;
        size_t nprefix = 0;
        if (!s_.read_and_resolve_lhs(table_id, prefix_steps.data(), nprefix, leaf_key, prefix_steps.size(), err))
            return false;
        return parse_dotted_lhs<Depth>(obj, prefix_steps.data(), 0u, nprefix, leaf_key, rt_depth, err);
    }

    template <typename ObjScope>
    [[nodiscard]] bool parse_section_body(ObjScope& obj, uint32_t table_id, bool first_visit, Error& err) {
        if (first_visit && s_.cur() < s_.safe_end()) {
            const char* p = s_.cur();
            if (core::try_decode_flat_struct_scope(
                    p, s_.safe_end(), s_.saw_non_ascii_ref(), "", " = ", "\n", obj,
                    [&](const char*& q) noexcept -> bool {
                        if (q < s_.end() && *q != '\n') return false;
                        const char* qn = (q < s_.end()) ? (q + 1u) : q;
                        while (qn < s_.end() && *qn == '\n') ++qn;
                        if (qn < s_.end() && *qn != '[') return false;
                        q = qn;
                        return true;
                    })) {
                s_.set_cur(p);
                return true;
            }
        }
        for (;;) {
            if (!s_.skip_lines(err)) return false;
            if (s_.cur() >= s_.end() || *s_.cur() == '[') return true;
            if (!parse_assignment<0u>(obj, table_id, 1u, err)) return false;
            if (!s_.end_statement(err)) return false;
        }
    }

    [[nodiscard]] bool skip_section_body(uint32_t table_id, Error& err) {
        dialect::ValidateSink::ObjectScope vobj{};
        return parse_section_body(vobj, table_id, false, err);
    }

    template <size_t Depth = 0, typename ObjScope>
    [[nodiscard]] bool dispatch_header_steps(
        ObjScope& obj, const PathStep* steps, size_t idx, size_t nsteps,
        uint32_t leaf_tid, Error& err) {
        if constexpr (Depth < kMaxStaticDepth) {
            const PathStep& st = steps[idx];
            const bool is_last = (idx + 1u == nsteps);
            return obj.on_key(
                to_str_tok(st.seg),
                [&](auto& sub_sink, Error& se) -> bool {
                    if (is_last) {
                        if (st.kind == PathStepKind::OpenHeaderObject) {
                            auto body = [&](auto& sub_obj, Error& soe) {
                                return parse_section_body(sub_obj, leaf_tid, st.first_visit, soe);
                            };
                            return st.first_visit
                                ? sub_sink.template enter_object<false>(0u, st.seg.src_off, body, se)
                                : sub_sink.template enter_object<true>(0u, st.seg.src_off, body, se);
                        }
                        // AppendAotElement: parse current element, then fast-drain contiguous [[seg]] siblings!
                        auto arr_body = [&](auto& arr, Error& ae) -> bool {
                            if (!arr.next_element([&](auto& esink, Error& ee) {
                                    return esink.template enter_object<false>(0u, st.seg.src_off, [&](auto& eobj, Error& eoe) {
                                        return parse_section_body(eobj, leaf_tid, true, eoe);
                                    }, ee);
                                }, ae)) return false;
                            if (nsteps == 1u && !st.seg.in_arena && st.seg.sv.size() <= 24u && s_.cur() < s_.safe_end()) {
                                char hdr_buf[32];
                                hdr_buf[0] = '['; hdr_buf[1] = '[';
                                std::memcpy(hdr_buf + 2u, st.seg.sv.data(), st.seg.sv.size());
                                const size_t hlen = st.seg.sv.size() + 5u;
                                hdr_buf[hlen - 3u] = ']'; hdr_buf[hlen - 2u] = ']'; hdr_buf[hlen - 1u] = '\n';
                                const char* p = s_.cur();
                                (void)core::try_drain_shaped_struct_seq(
                                    p, s_.safe_end(), s_.saw_non_ascii_ref(),
                                    std::string_view(hdr_buf, hlen), " = ", "\n", arr,
                                    [&](const char*& q) noexcept -> core::ShapedSeqStep {
                                        if (*q != '\n') return core::ShapedSeqStep::Stop;
                                        const char* qn = q + 1u;
                                        while (qn < s_.end() && *qn == '\n') ++qn;
                                        if (qn < s_.end() && *qn != '[') return core::ShapedSeqStep::Stop;
                                        s_.record_fast_aot_elem(st.table_id);
                                        q = qn;
                                        return (q == s_.end()) ? core::ShapedSeqStep::FinishedContainer : core::ShapedSeqStep::Continue;
                                    });
                                s_.set_cur(p);
                            }
                            return true;
                        };
                        return st.first_visit
                            ? sub_sink.template enter_array<false>(0u, st.seg.src_off, arr_body, se)
                            : sub_sink.template enter_array<true>(0u, st.seg.src_off, arr_body, se);
                    }
                    if (st.kind == PathStepKind::TraverseLastElement) {
                        return sub_sink.enter_last_element(st.seg.src_off, [&](auto& elem_sink, Error& ee) {
                            return elem_sink.template enter_object<true>(0u, st.seg.src_off, [&](auto& elem_obj, Error& eoe) {
                                return dispatch_header_steps<Depth + 1u>(elem_obj, steps, idx + 1u, nsteps, leaf_tid, eoe);
                            }, ee);
                        }, se);
                    }
                    auto body = [&](auto& sub_obj, Error& soe) {
                        return dispatch_header_steps<Depth + 1u>(sub_obj, steps, idx + 1u, nsteps, leaf_tid, soe);
                    };
                    return st.first_visit
                        ? sub_sink.template enter_object<false>(0u, st.seg.src_off, body, se)
                        : sub_sink.template enter_object<true>(0u, st.seg.src_off, body, se);
                },
                [&](Error& se) { return skip_section_body(leaf_tid, se); },
                err);
        } else {
            return skip_section_body(leaf_tid, err);
        }
    }

    template <typename RootObjScope>
    [[nodiscard]] bool try_fast_root_map(RootObjScope& root_obj, std::string_view s0, Error& err) {
        if (s0.size() > 24u || s_.cur() >= s_.safe_end()) return true;
        const size_t hdr_off = s_.cur_src_off();
        const dialect::StringToken ktok{s0, dialect::StringOrigin::InputBorrowed, hdr_off + 1u};
        return root_obj.on_key(
            ktok,
            [&](auto& sub_sink, Error& se) -> bool {
                using SubTarget = std::remove_cvref_t<typename std::remove_cvref_t<decltype(sub_sink)>::target_type>;
                if constexpr (!std::is_void_v<SubTarget> && reflect::StringMapLike<SubTarget>) {
                    uint32_t s0_tid = 0;
                    bool first_visit = false;
                    if (!s_.open_fast_map_parent(s0, hdr_off, s0_tid, first_visit, se)) return false;
                    char prefix_buf[32];
                    prefix_buf[0] = '[';
                    std::memcpy(prefix_buf + 1u, s0.data(), s0.size());
                    prefix_buf[1u + s0.size()] = '.';
                    const std::string_view hprefix(prefix_buf, s0.size() + 2u);
                    auto map_body = [&](auto& map_scope, Error& me) -> bool {
                        const char* p = s_.cur();
                        const bool ok = core::try_drain_keyed_struct_map(
                            p, s_.safe_end(), s_.end(), s_.saw_non_ascii_ref(),
                            hprefix, " = ", first_visit && map_scope.map.empty(), map_scope,
                            [&](std::string_view k1, const char* hp, Error& ce) {
                                return s_.commit_fast_subtable(s0_tid, k1, hp, ce);
                            },
                            [&](std::string_view k1_sv, const char* hdr_p, const char* after_rbr,
                                bool map_tracks_dups, auto& mscope, const char*& next_p, Error& ce) -> int {
                                s_.set_cur(after_rbr);
                                if (!s_.end_statement(ce)) return -1;
                                uint32_t k1_tid = 0;
                                if (map_tracks_dups) {
                                    using KeyT = typename std::remove_cvref_t<decltype(mscope.map)>::key_type;
                                    const bool dup = [&]() {
                                        if constexpr (requires { mscope.map.find(k1_sv); }) {
                                            return mscope.map.find(k1_sv) != mscope.map.end();
                                        } else {
                                            return mscope.map.find(KeyT(k1_sv)) != mscope.map.end();
                                        }
                                    }();
                                    if (dup) {
                                        ce = Error{ErrorCode::InvalidSyntax, s_.bom_offset_of(hdr_p), "duplicate TOML table"};
                                        return -1;
                                    }
                                    if (!s_.commit_fast_subtable_id(s0_tid, k1_sv, hdr_p, k1_tid, ce)) return -1;
                                } else {
                                    if (!s_.commit_fast_subtable_id(s0_tid, k1_sv, hdr_p, k1_tid, ce)) return -1;
                                }
                                const dialect::StringToken k1_tok{
                                    k1_sv, dialect::StringOrigin::InputBorrowed, s_.bom_offset_of(k1_sv.data())};
                                if (!mscope.on_key(
                                        k1_tok,
                                        [&](auto& vsink, Error& ve) {
                                            return vsink.template enter_object<false>(0u, k1_tok.offset, [&](auto& vobj, Error& voe) {
                                                return parse_section_body(vobj, k1_tid, true, voe);
                                            }, ve);
                                        },
                                        [&](Error& ske) { return skip_section_body(k1_tid, ske); },
                                        ce)) return -1;
                                if (!s_.skip_lines(ce)) return -1;
                                next_p = s_.cur();
                                return 1;
                            },
                            me);
                        if (!ok) return false;
                        s_.set_cur(p);
                        return true;
                    };
                    return first_visit
                        ? sub_sink.template enter_object<false>(0u, hdr_off, map_body, se)
                        : sub_sink.template enter_object<true>(0u, hdr_off, map_body, se);
                }
                return true;
            },
            [](Error&) noexcept { return true; },
            err);
    }

    template <typename Sink>
    [[nodiscard]] bool run_root(Sink& sink, Error& err) {
        return sink.template enter_object<false>(0u, s_.cur_src_off(), [&](auto& root_obj, Error& re) -> bool {
            if (!parse_section_body(root_obj, 0u, false, re)) return false;
            std::array<PathStep, 256> steps;
            while (s_.cur() < s_.end()) {
                if (!s_.skip_lines(re)) return false;
                if (s_.cur() >= s_.end()) break;
                std::string_view fast_s0{};
                if (s_.peek_two_bare_header(fast_s0)) {
                    const char* before = s_.cur();
                    if (!try_fast_root_map(root_obj, fast_s0, re)) return false;
                    if (s_.cur() != before) continue;
                }
                size_t nsteps = 0;
                bool is_aot = false;
                uint32_t leaf_tid = 0;
                if (!s_.read_and_resolve_header(steps.data(), nsteps, steps.size(), is_aot, leaf_tid, re))
                    return false;
                if (!dispatch_header_steps<0u>(root_obj, steps.data(), 0u, nsteps, leaf_tid, re))
                    return false;
            }
            return true;
        }, err);
    }

private:
    DirectSession& s_;
};

} // namespace detail

struct TomlDialect {
    static constexpr Format kFormat = Format::Toml;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return detail::parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        if (!TapeBuilder::check_input_size(raw_input.size(), err)) return false;
        std::string_view sv = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        auto& scratch = core::CoreStagingTree::tls_scratch();
        detail::DirectSession session(sv, bom, validate_utf8, scratch);
        detail::TomlDirectDriver drv(session);
        const bool ok = drv.run_root(sink, err) && session.finalize(err);
        scratch.trim_if_huge();
        return ok;
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(TomlDialect, bool, true)

[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    detail::write_dom_toml(sink, doc.root(), "");
    return sink.to_string();
}

template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    detail::encode_toml_table(sink, val, "");
    return sink.to_string();
}

} // namespace flexser::toml
