// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dialect.hpp — Pure Lexy-Inspired Polymorphic Dialect & Scoped Sink Engine
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions: Target memory topology (16B flat `Document` Tape via
//     batch-pointer `TapeValueSink`, zero-Tape `DirectSink<T>` C++20 struct &
//     in-place container reuse, zero-allocation `ValidateSink`, or L1 streaming
//     `TranscodeSink<Emitter>`), compile-time literal key framing on both read
//     and write, and string/bytes view lifetime validation.
//   - Caller/Dialect obligations: Dialects express pure deterministic grammar
//     rules over `dsl::TextCursor` or `dsl::ByteCursor` without target-specific
//     special cases, delegating all semantic materialization to `Sink` & `Emitter`.
//   - Failure semantics: Every rule returns `bool` (`true` on success) and
//     records exact byte offset + `ErrorCode` into `Error&` on first failure.
// ============================================================================

#include "arena.hpp"
#include "byte_sink.hpp"
#include "document.hpp"
#include "dsl.hpp"
#include "macros.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "result.hpp"
#include "serde.hpp"
#include "simd_scan.hpp"
#include "small_stack.hpp"
#include "struct_writer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace flexser {

namespace reflect {

template <typename T>
inline constexpr bool is_byte_span_v =
    std::same_as<std::remove_cvref_t<T>, std::span<const std::byte>> ||
    std::same_as<std::remove_cvref_t<T>, std::span<const uint8_t>>;

template <typename T>
inline constexpr bool is_byte_vector_v =
    std::same_as<std::remove_cvref_t<T>, std::vector<std::byte>> ||
    std::same_as<std::remove_cvref_t<T>, std::vector<uint8_t>>;

} // namespace reflect

namespace dialect {

using dsl::ByteCursor;
using dsl::BytesToken;
using dsl::NumberToken;
using dsl::StringOrigin;
using dsl::StringToken;
using dsl::TextCursor;

enum class OrderedFieldStep : uint8_t {
    Matched = 0,          // Expected wire-framed key matched; parse value into field `I`
    EarlyEnd = 1,         // Container closed cleanly; unseen fields will be reset on exit
    FallbackMidPair = 2,  // Wire key differed; continue with general `on_key` at current cursor
    Error = 3,            // Lexical/syntax error already recorded in `Error&`
};

// ============================================================================
// 1. Polymorphic `ScopedValueSink` Implementations
// ============================================================================

// Sink A: Zero-Allocation Syntax & UTF-8 Validator (`ValidateSink`)
struct ValidateSink {
    using target_type = void;
    using is_validate_sink_tag = void;

    struct ArrayScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& err) noexcept {
            ValidateSink elem{};
            return fn(elem, err);
        }
    };

    struct ObjectScope {
        static constexpr bool kIsStructScope = false;

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken&, ValueFn&& parse_val, SkipFn&&, Error& err) noexcept {
            ValidateSink field{};
            return parse_val(field, err);
        }
    };

    struct RecordScope {
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_arg(ElemFn&& fn, Error& err) noexcept {
            ValidateSink arg{};
            return fn(arg, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_prop(const StringToken&, ValueFn&& fn, SkipFn&&, Error& err) noexcept {
            ValidateSink prop{};
            return fn(prop, err);
        }
        template <typename BlockFn>
        [[nodiscard]] FLEXSER_AINLINE bool enter_block(BlockFn&& fn, Error& err) noexcept {
            ArrayScope blk{};
            return fn(blk, err);
        }
    };

    [[nodiscard]] constexpr bool on_null(size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_undefined(size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bool(bool, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_i64(int64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_u64(uint64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_f64(double, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_number(const NumberToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_decimal(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_symbol(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_keyword(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_string(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bytes(const BytesToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_ref(uint32_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr uint32_t next_node_index() const noexcept { return 0u; }


    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ArrayScope scope{};
        return body(scope, err);
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_last_element(size_t, BodyFn&& body, Error& err) noexcept {
        ValidateSink sub{};
        return body(sub, err);
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ObjectScope scope{};
        return body(scope, err);
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_set(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ArrayScope scope{};
        return body(scope, err);
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tuple(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ArrayScope scope{};
        return body(scope, err);
    }

    template <typename ValueFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tagged(const StringToken&, size_t, ValueFn&& parse_inner, Error& err) noexcept {
        ValidateSink inner{};
        return parse_inner(inner, err);
    }

    [[nodiscard]] constexpr bool on_unit_variant(const StringToken&, size_t, Error&) noexcept { return true; }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_record(const StringToken&, size_t, BodyFn&& body, Error& err) noexcept {
        RecordScope scope{};
        return body(scope, err);
    }
};

// Sink B: Raw-Pointer Batch 16-Byte `Document` Tape Builder (`TapeValueSink`)
struct TapeBatchState {
    TapeBuilder& tb;
    TapeNode* out = nullptr;
    TapeNode* cap_end = nullptr;
    const char* in_base = nullptr;
    size_t in_len = 0;

    TapeBatchState(TapeBuilder& builder, const char* base, size_t len, size_t initial_extra)
        : tb(builder), in_base(base), in_len(len) {
        out = tb.reserve_raw_batch(initial_extra);
        cap_end = tb.nodes().data() + tb.nodes().capacity();
    }

    FLEXSER_NOINLINE_COLD void grow_batch() {
        tb.commit_raw_batch(out);
        const size_t extra = std::max<size_t>(256u, tb.nodes().size());
        out = tb.reserve_raw_batch(extra);
        cap_end = tb.nodes().data() + tb.nodes().capacity();
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t current_idx() const noexcept {
        return static_cast<uint32_t>(out - tb.nodes().data());
    }

    FLEXSER_AINLINE void emit_leaf_raw(
        NodeKind kind, uint32_t parent,
        uint32_t koff, uint32_t klen, bool karena,
        uint32_t voff, uint32_t vlen, bool varena, bool bflag) {
        if (out == cap_end) [[unlikely]] grow_batch();
        const uint32_t idx = current_idx();
        uint32_t kp = klen;
        uint32_t vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out++ = TapeNode::make_fast_leaf(kind, parent, koff, kp, voff, vp, bflag, karena, varena);
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t open_container_raw(
        NodeKind kind, uint32_t parent, uint32_t koff, uint32_t klen, bool karena) {
        if (out == cap_end) [[unlikely]] grow_batch();
        const uint32_t idx = current_idx();
        uint32_t kp = klen;
        if (kp > TapeNode::kMaxFastKey) [[unlikely]] {
            kp = TapeNode::kKeySentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, 0u});
        }
        *out++ = TapeNode::make_container(kind, parent, koff, kp, idx + 1u, karena);
        return idx;
    }

    FLEXSER_AINLINE void close_container_raw(uint32_t idx) noexcept {
        tb.nodes().data()[idx].val_or_end = current_idx();
    }

    FLEXSER_AINLINE void finish() noexcept {
        tb.commit_raw_batch(out);
        tb.finish();
    }
};

class TapeValueSink {
public:
    using target_type = void;

    constexpr TapeValueSink(
        TapeBatchState& st, uint32_t parent_idx,
        uint32_t key_off = 0, uint32_t key_len = 0, bool key_arena = false) noexcept
        : st_(st), parent_(parent_idx), koff_(key_off), klen_(key_len), karena_(key_arena) {}

    struct ArrayScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        TapeBatchState& st;
        uint32_t arr_idx;

        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& err) {
            TapeValueSink elem(st, arr_idx);
            return fn(elem, err);
        }
    };

    struct ObjectScope {
        static constexpr bool kIsStructScope = false;
        TapeBatchState& st;
        uint32_t obj_idx;

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& err) {
            uint32_t koff = 0;
            bool karena = false;
            resolve_span(st, key.bytes, key.origin, koff, karena);
            TapeValueSink field(st, obj_idx, koff, static_cast<uint32_t>(key.bytes.size()), karena);
            return parse_val(field, err);
        }

    };

    [[nodiscard]] FLEXSER_AINLINE bool on_null(size_t, Error&) {
        st_.emit_leaf_raw(NodeKind::Null, parent_, koff_, klen_, karena_, 0u, 0u, false, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_bool(bool v, size_t, Error&) {
        st_.emit_leaf_raw(NodeKind::Bool, parent_, koff_, klen_, karena_, 0u, 0u, false, v);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_number(const NumberToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, tok.raw, StringOrigin::InputBorrowed, voff, varena);
        st_.emit_leaf_raw(tok.kind, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(tok.raw.size()), varena, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_i64(int64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.tb.arena().alloc_raw(24u, aoff);
        char* end = num::write_i64_radix100(dst, v);
        const auto len = static_cast<uint32_t>(end - dst);
        st_.tb.arena().commit_used(aoff, len);
        st_.emit_leaf_raw(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_u64(uint64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.tb.arena().alloc_raw(24u, aoff);
        char* end = num::write_u64_radix100(dst, v);
        const auto len = static_cast<uint32_t>(end - dst);
        st_.tb.arena().commit_used(aoff, len);
        st_.emit_leaf_raw(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_f64(double v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.tb.arena().alloc_raw(40u, aoff);
        char* end = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(dst, dst + 40, v);
        const auto len = static_cast<uint32_t>(end - dst);
        st_.tb.arena().commit_used(aoff, len);
        st_.emit_leaf_raw(NodeKind::Float, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_string(const StringToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, tok.bytes, tok.origin, voff, varena);
        st_.emit_leaf_raw(NodeKind::String, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(tok.bytes.size()), varena, false);
        return true;
    }


    struct RecordScope {
        TapeBatchState& st;
        uint32_t rec_idx;

        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_arg(ElemFn&& fn, Error& err) {
            TapeValueSink arg(st, rec_idx);
            return fn(arg, err);
        }

        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_prop(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& err) {
            uint32_t koff = 0;
            bool karena = false;
            resolve_span(st, key.bytes, key.origin, koff, karena);
            TapeValueSink prop(st, rec_idx, koff, static_cast<uint32_t>(key.bytes.size()), karena);
            return parse_val(prop, err);
        }

        template <typename BlockFn>
        [[nodiscard]] FLEXSER_AINLINE bool enter_block(BlockFn&& fn, Error& err) {
            const uint32_t bkoff = st.tb.arena().append(flexser::detail::kRecordBlockKey);
            const uint32_t blk_idx = st.open_container_raw(
                NodeKind::Array, rec_idx, bkoff, static_cast<uint32_t>(flexser::detail::kRecordBlockKey.size()), true);
            ArrayScope blk{st, blk_idx};
            if (!fn(blk, err)) return false;
            st.close_container_raw(blk_idx);
            return true;
        }
    };

    [[nodiscard]] FLEXSER_AINLINE uint32_t next_node_index() const noexcept { return st_.current_idx(); }

    [[nodiscard]] FLEXSER_AINLINE bool on_undefined(size_t, Error&) {
        st_.emit_leaf_raw(NodeKind::Undefined, parent_, koff_, klen_, karena_, 0u, 0u, false, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_decimal(const StringToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, tok.bytes, tok.origin, voff, varena);
        st_.emit_leaf_raw(NodeKind::Decimal, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(tok.bytes.size()), varena, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_symbol(const StringToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, tok.bytes, tok.origin, voff, varena);
        st_.emit_leaf_raw(NodeKind::Symbol, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(tok.bytes.size()), varena, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_keyword(const StringToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, tok.bytes, tok.origin, voff, varena);
        st_.emit_leaf_raw(NodeKind::Keyword, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(tok.bytes.size()), varena, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_ref(uint32_t target_idx, size_t, Error&) {
        st_.emit_leaf_raw(NodeKind::Ref, parent_, koff_, klen_, karena_, target_idx, 0u, false, false);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_bytes(const BytesToken& tok, Error&) {
        const std::string_view sv(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size());
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(st_, sv, tok.origin, voff, varena);
        st_.emit_leaf_raw(NodeKind::Bytes, parent_, koff_, klen_, karena_,
                          voff, static_cast<uint32_t>(sv.size()), varena, false);
        return true;
    }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Array, parent_, koff_, klen_, karena_);
        ArrayScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_set(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Set, parent_, koff_, klen_, karena_);
        ArrayScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tuple(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Tuple, parent_, koff_, klen_, karena_);
        ArrayScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    template <typename ValueFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tagged(const StringToken& tag, size_t, ValueFn&& parse_inner, Error& err) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Tagged, parent_, koff_, klen_, karena_);
        uint32_t toff = 0;
        bool tarena = false;
        resolve_span(st_, tag.bytes, tag.origin, toff, tarena);
        st_.emit_leaf_raw(NodeKind::Symbol, idx, 0u, 0u, false,
                          toff, static_cast<uint32_t>(tag.bytes.size()), tarena, false);
        TapeValueSink inner(st_, idx);
        if (!parse_inner(inner, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_unit_variant(const StringToken& tag, size_t, Error&) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Tagged, parent_, koff_, klen_, karena_);
        uint32_t toff = 0;
        bool tarena = false;
        resolve_span(st_, tag.bytes, tag.origin, toff, tarena);
        st_.emit_leaf_raw(NodeKind::Symbol, idx, 0u, 0u, false,
                          toff, static_cast<uint32_t>(tag.bytes.size()), tarena, false);
        st_.close_container_raw(idx);
        return true;
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_record(const StringToken& name, size_t, BodyFn&& body, Error& err) {
        uint32_t rkoff = 0;
        bool rkarena = false;
        resolve_span(st_, name.bytes, name.origin, rkoff, rkarena);
        const uint32_t idx = st_.open_container_raw(
            NodeKind::RecordNode, parent_, rkoff, static_cast<uint32_t>(name.bytes.size()), rkarena);
        RecordScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.open_container_raw(NodeKind::Object, parent_, koff_, klen_, karena_);
        ObjectScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.close_container_raw(idx);
        return true;
    }

    static FLEXSER_AINLINE void resolve_span(
        TapeBatchState& st, std::string_view bytes, StringOrigin origin, uint32_t& out_off, bool& out_arena) {
        if (bytes.empty()) {
            out_off = 0u;
            out_arena = false;
            return;
        }
        if (origin == StringOrigin::InputBorrowed && st.in_base != nullptr) [[likely]] {
            const auto b = reinterpret_cast<uintptr_t>(st.in_base);
            const auto p = reinterpret_cast<uintptr_t>(bytes.data());
            if (p >= b && (p - b) <= st.in_len) [[likely]] {
                out_off = static_cast<uint32_t>(p - b);
                out_arena = false;
                return;
            }
        }
        out_off = st.tb.arena().append(bytes);
        out_arena = true;
    }

private:
    TapeBatchState& st_;
    uint32_t parent_ = 0;
    uint32_t koff_ = 0;
    uint32_t klen_ = 0;
    bool karena_ = false;
};

// Sink C: Zero-Tape Single-Pass Typed C++20 Reflection Sink (`DirectSink<T>`)
//   - Reuses inner `std::vector` / `std::string` heap capacities in place across slots!
//   - Compiles structural wire-framed key literals (`FirstSpec` / `NextSpec`) to 64-bit
//     register loads via `StructScope::try_parse_ordered_fields`!
template <typename RawT>
class DirectSink {
    using UnwrappedRef = decltype(serde::detail::unwrap_all(std::declval<RawT&>()));
    using Clean = std::remove_cvref_t<UnwrappedRef>;

public:
    using target_type = Clean;

    constexpr DirectSink(RawT& target, bool forbid_views) noexcept
        : out_(serde::detail::unwrap_all(target)), forbid_views_(forbid_views) {}

    [[nodiscard]] FLEXSER_AINLINE std::string* direct_string_ptr() noexcept {
        if constexpr (std::same_as<Clean, std::string>) return &out_;
        else return nullptr;
    }

    [[nodiscard]] constexpr uint32_t next_node_index() const noexcept { return 0u; }

    [[nodiscard]] FLEXSER_AINLINE bool on_null(size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            out_.reset();
            return true;
        } else if constexpr (std::same_as<Clean, UndefinedVal>) {
            out_ = UndefinedVal{};
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "unexpected null for non-optional field"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_undefined(size_t off, Error& err) {
        if constexpr (std::same_as<Clean, UndefinedVal>) {
            out_ = UndefinedVal{};
            return true;
        } else if constexpr (reflect::is_optional_v<Clean>) {
            out_.reset();
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "unexpected undefined for target field"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_decimal(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_decimal(tok, err);
        } else if constexpr (std::same_as<Clean, Decimal>) {
            out_.digits.assign(tok.bytes.data(), tok.bytes.size());
            return true;
        } else if constexpr (std::same_as<Clean, std::string> || std::same_as<Clean, std::string_view>) {
            return on_string(tok, err);
        } else if constexpr (std::is_arithmetic_v<Clean> && !std::same_as<Clean, bool>) {
            return serde::detail::decode_strict_number(tok.bytes, tok.offset, out_, err);
        } else {
            err = Error{ErrorCode::TypeMismatch, tok.offset, "expected decimal/string/numeric target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_symbol(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (tok.bytes == "None" || tok.bytes == "nil") { out_.reset(); return true; }
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_symbol(tok, err);
        } else if constexpr (std::same_as<Clean, Symbol>) {
            out_.name.assign(tok.bytes.data(), tok.bytes.size());
            return true;
        } else if constexpr (reflect::is_tagged_v<Clean>) {
            out_.tag.assign(tok.bytes.data(), tok.bytes.size());
            return true;
        } else {
            return on_string(tok, err);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_keyword(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_keyword(tok, err);
        } else if constexpr (std::same_as<Clean, Keyword>) {
            out_.name.assign(tok.bytes.data(), tok.bytes.size());
            return true;
        } else {
            return on_string(tok, err);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_ref(uint32_t, size_t off, Error& err) {
        err = Error{ErrorCode::TypeMismatch, off, "DAG ref requires Document or Direct resolver"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_bool(bool v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_bool(v, off, err);
        } else if constexpr (std::same_as<Clean, bool>) {
            out_ = v;
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected boolean target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_i64(int64_t v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_i64(v, off, err);
        } else if constexpr (std::is_integral_v<Clean> && !std::same_as<Clean, bool>) {
            if (!std::in_range<Clean>(v)) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, off, "integer out of range for target field"};
                return false;
            }
            out_ = static_cast<Clean>(v);
            return true;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            out_ = static_cast<Clean>(v);
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected numeric target for integer value"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_u64(uint64_t v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_u64(v, off, err);
        } else if constexpr (std::is_integral_v<Clean> && !std::same_as<Clean, bool>) {
            if (!std::in_range<Clean>(v)) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, off, "unsigned integer out of range for target field"};
                return false;
            }
            out_ = static_cast<Clean>(v);
            return true;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            out_ = static_cast<Clean>(v);
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected numeric target for unsigned value"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_f64(double v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_f64(v, off, err);
        } else if constexpr (std::is_floating_point_v<Clean>) {
            out_ = static_cast<Clean>(v);
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected floating-point target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_number(const NumberToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_number(tok, err);
        } else if constexpr (std::is_arithmetic_v<Clean> && !std::same_as<Clean, bool>) {
            return serde::detail::decode_strict_number(tok.raw, tok.offset, out_, err);
        } else {
            err = Error{ErrorCode::TypeMismatch, tok.offset, "expected numeric target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_borrowed_string(const char* ptr, size_t len, size_t off, Error& err) {
        if constexpr (std::same_as<Clean, std::string_view>) {
            if (len > 0u && forbid_views_) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, off, "borrowed string_view requires persistent input"};
                return false;
            }
            out_ = len == 0u ? std::string_view{} : std::string_view(ptr, len);
            return true;
        } else {
            return on_string(StringToken{std::string_view(ptr, len), StringOrigin::InputBorrowed, off}, err);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_string(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_string(tok, err);
        } else if constexpr (std::same_as<Clean, std::string_view>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset,
                            "escaped or temporary string_view requires a retained Document"};
                return false;
            }
            out_ = tok.bytes.empty() ? std::string_view{} : tok.bytes;
            return true;
        } else if constexpr (std::same_as<Clean, std::string>) {
            const size_t n = tok.bytes.size();
            if (out_.size() == n) [[likely]] {
                char* dst = out_.data();
                const char* src = tok.bytes.data();
                if (n >= 8u && n <= 16u) [[likely]] {
                    std::memcpy(dst, src, 8u);
                    std::memcpy(dst + n - 8u, src + n - 8u, 8u);
                    return true;
                }
                if (n > 16u && n <= 64u) [[likely]] {
                    std::memcpy(dst, src, 16u);
                    if (n > 32u) std::memcpy(dst + 16u, src + 16u, 16u);
                    if (n > 48u) std::memcpy(dst + 32u, src + 32u, 16u);
                    std::memcpy(dst + n - 16u, src + n - 16u, 16u);
                    return true;
                }
                if (n > 0u) std::memcpy(dst, src, n);
                return true;
            }
            out_.assign(tok.bytes.data(), n);
            return true;
        } else if constexpr (reflect::is_byte_span_v<Clean>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset,
                            "temporary byte span requires a persistent buffer"};
                return false;
            }
            using Elem = typename Clean::element_type;
            out_ = Clean(reinterpret_cast<Elem*>(tok.bytes.data()), tok.bytes.size());
            return true;
        } else if constexpr (reflect::is_byte_vector_v<Clean>) {
            using Elem = typename Clean::value_type;
            const auto* p = reinterpret_cast<const Elem*>(tok.bytes.data());
            out_.assign(p, p + tok.bytes.size());
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, tok.offset, "expected string target"};
            return false;
        }
    }


    [[nodiscard]] FLEXSER_AINLINE bool on_bytes(const BytesToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_bytes(tok, err);
        } else if constexpr (reflect::is_byte_span_v<Clean>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset,
                            "temporary byte span requires a persistent buffer"};
                return false;
            }
            using Elem = typename Clean::element_type;
            out_ = Clean(reinterpret_cast<Elem*>(tok.bytes.data()), tok.bytes.size());
            return true;
        } else if constexpr (reflect::is_byte_vector_v<Clean>) {
            using Elem = typename Clean::value_type;
            const auto* p = reinterpret_cast<const Elem*>(tok.bytes.data());
            out_.assign(p, p + tok.bytes.size());
            return true;
        } else if constexpr (std::same_as<Clean, std::string_view>) {
            return on_string(StringToken{
                std::string_view(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size()),
                tok.origin, tok.offset}, err);
        } else if constexpr (std::same_as<Clean, std::string>) {
            out_.assign(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size());
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, tok.offset, "expected binary/string target for bytes payload"};
            return false;
        }
    }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.template enter_array<Append>(size_hint, off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::is_tuple_like_v<Clean>) {
            size_t idx = 0;
            TupleScope<Clean> scope{out_, idx, forbid_views_};
            if (!body(scope, err)) return false;
            if (idx != std::tuple_size_v<Clean>) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, off, "tuple arity mismatch"};
                return false;
            }
            return true;
        } else if constexpr (reflect::SetContainerLike<Clean>) {
            if constexpr (!Append) out_.clear();
            SetScope<Clean> scope{out_, forbid_views_};
            return body(scope, err);
        } else if constexpr (reflect::is_std_array_v<Clean>) {
            size_t idx = 0;
            FixedArrScope<Clean> scope{out_, idx, forbid_views_};
            if (!body(scope, err)) return false;
            if (idx != std::tuple_size_v<Clean>) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, off, "fixed std::array length mismatch"};
                return false;
            }
            return true;
        } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            if constexpr (requires {
                              { out_[size_t{}] } -> std::same_as<typename Clean::value_type&>;
                              { out_.back() } -> std::same_as<typename Clean::value_type&>;
                              out_.resize(size_t{});
                              out_.emplace_back();
                          }) {
                if constexpr (requires { out_.reserve(size_t{}); }) {
                    if (size_hint > out_.capacity() && size_hint <= 65536u) out_.reserve(size_hint);
                }
                const size_t start_idx = Append ? out_.size() : 0u;
                ReuseSeqScope<Clean> scope{out_, start_idx, forbid_views_};
                if (!body(scope, err)) return false;
                if (out_.size() > scope.idx) out_.resize(scope.idx);
                return true;
            } else {
                if constexpr (!Append) out_.clear();
                SeqScope<Clean> scope{out_, forbid_views_};
                return body(scope, err);
            }
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected sequence container target"};
            return false;
        }
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_last_element(size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) {
                err = Error{ErrorCode::InvalidSyntax, off, "uninitialized optional sequence"};
                return false;
            }
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.enter_last_element(off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean> &&
                             requires { out_.back(); }) {
            if (out_.empty()) {
                err = Error{ErrorCode::InvalidSyntax, off, "empty array of tables"};
                return false;
            }
            DirectSink<typename Clean::value_type> sub(out_.back(), forbid_views_);
            return body(sub, err);
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected sequence container for array-of-tables"};
            return false;
        }
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t /*size_hint*/, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.template enter_object<Merge>(0u, off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::StringMapLike<Clean>) {
            if constexpr (!Merge) {
                if (out_.size() == 1u) [[likely]] {
                    MapScopeReuseOne<Clean> scope{out_, forbid_views_, false};
                    if (!body(scope, err)) return false;
                    if (!scope.matched_sole) out_.clear();
                    return true;
                }
                if constexpr (std::same_as<typename Clean::mapped_type, std::string_view> &&
                              requires { out_.try_emplace(typename Clean::key_type{}); out_.erase(out_.begin()); }) {
                    if (!out_.empty()) [[likely]] {
                        char unvisited_tag = 0;
                        const size_t init_sz = out_.size();
                        for (auto& kv : out_) kv.second = std::string_view(&unvisited_tag, 0u);
                        MapScopeReuseSv<Clean> scope{out_, &unvisited_tag, 0u, forbid_views_};
                        if (!body(scope, err)) return false;
                        if (scope.reused_count != init_sz) [[unlikely]] {
                            for (auto it = out_.begin(); it != out_.end(); ) {
                                if (it->second.data() == &unvisited_tag) {
                                    if constexpr (std::is_void_v<decltype(out_.erase(it))>) out_.erase(it++);
                                    else it = out_.erase(it);
                                } else {
                                    ++it;
                                }
                            }
                        }
                        return true;
                    }
                }
                out_.clear();
            }
            MapScope<Clean, Merge> scope{out_, forbid_views_};
            return body(scope, err);
        } else if constexpr (reflect::StringMultiMapLike<Clean>) {
            if constexpr (!Merge) out_.clear();
            MultiMapScope<Clean> scope{out_, forbid_views_};
            return body(scope, err);
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            StructScope<Clean, Merge> scope{out_, forbid_views_};
            if (!body(scope, err)) return false;
            scope.finalize_omitted_fields();
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected struct or map target for object"};
            return false;
        }
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_set(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        return enter_array(size_hint, off, std::forward<BodyFn>(body), err);
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tuple(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        return enter_array(size_hint, off, std::forward<BodyFn>(body), err);
    }

    template <typename ValueFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_tagged(const StringToken& tag, size_t off, ValueFn&& parse_inner, Error& err) {
        if constexpr (reflect::is_tagged_v<Clean>) {
            out_.tag.assign(tag.bytes.data(), tag.bytes.size());
            DirectSink<typename Clean::value_type> sub(out_.value, forbid_views_);
            return parse_inner(sub, err);
        } else if constexpr (reflect::is_optional_v<Clean>) {
            if (tag.bytes == "None") {
                out_.reset();
                return true;
            }
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return parse_inner(sub, err);
        } else {
            (void)off;
            return parse_inner(*this, err);
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_unit_variant(const StringToken& tag, size_t off, Error& err) {
        if constexpr (reflect::is_tagged_v<Clean>) {
            out_.tag.assign(tag.bytes.data(), tag.bytes.size());
            out_.value = typename Clean::value_type{};
            return true;
        } else if constexpr (reflect::is_optional_v<Clean>) {
            if (tag.bytes == "None") { out_.reset(); return true; }
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.on_symbol(tag, err);
        } else {
            return on_symbol(tag, err);
        }
    }

    template <typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_record(const StringToken& name, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if (!out_.has_value()) out_.emplace();
            DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
            return sub.enter_record(name, off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::is_record_v<Clean>) {
            out_.name.assign(name.bytes.data(), name.bytes.size());
            out_.args.clear();
            out_.props.clear();
            out_.children.clear();
            out_.has_block = false;
            RecordModelScope<Clean> scope{out_, forbid_views_};
            return body(scope, err);
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            StructRecordAdapter<Clean> scope{out_, forbid_views_};
            if (!body(scope, err)) return false;
            scope.inner.finalize_omitted_fields();
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected Record or struct target"};
            return false;
        }
    }

    [[nodiscard]] constexpr bool is_forbid_views() const noexcept { return forbid_views_; }

    void reset_sequence_for_reopened() noexcept {
        if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            out_.clear();
        }
    }

    [[nodiscard]] FLEXSER_AINLINE auto* direct_sequence_ptr() noexcept {
        if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean> &&
                      requires { out_[size_t{}]; out_.resize(size_t{}); out_.data(); }) {
            return &out_;
        } else {
            return static_cast<void*>(nullptr);
        }
    }

    template <typename ElemFn>
    [[nodiscard]] FLEXSER_AINLINE bool append_element(size_t off, ElemFn&& fn, Error& err) {
        if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            if constexpr (requires { out_.emplace_back(); out_.pop_back(); out_.back(); }) {
                out_.emplace_back();
                DirectSink<typename Clean::value_type> sub(out_.back(), forbid_views_);
                if (!fn(sub, err)) { out_.pop_back(); return false; }
                return true;
            } else {
                typename Clean::value_type item{};
                DirectSink<typename Clean::value_type> sub(item, forbid_views_);
                if (!fn(sub, err)) return false;
                out_.push_back(std::move(item));
                return true;
            }
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected sequence target for table array"};
            return false;
        }
    }

private:
    template <typename AggT, bool Merge>
    struct StructScope;

    template <typename TupT>
    struct TupleScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        TupT& tup;
        size_t& idx;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            constexpr size_t N = std::tuple_size_v<TupT>;
            if (idx >= N) [[unlikely]] {
                e = Error{ErrorCode::TypeMismatch, 0, "tuple arity exceeded"};
                return false;
            }
            bool ok = false;
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                (void)((idx == Is ? (ok = [&]() {
                    DirectSink<std::tuple_element_t<Is, TupT>> esink(std::get<Is>(tup), forbid_views);
                    return fn(esink, e);
                }(), true) : false) || ...);
            }(std::make_index_sequence<N>{});
            ++idx;
            return ok;
        }
    };

    template <typename SetT>
    struct SetScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        SetT& set;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            typename SetT::value_type item{};
            DirectSink<typename SetT::value_type> esink(item, forbid_views);
            if (!fn(esink, e)) return false;
            set.insert(std::move(item));
            return true;
        }
    };

    template <typename MultiMapT>
    struct MultiMapScope {
        static constexpr bool kIsStructScope = false;
        MultiMapT& map;
        bool forbid_views;
        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& e) {
            using KeyT = typename MultiMapT::key_type;
            using ValT = typename MultiMapT::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!key.bytes.empty() && (forbid_views || key.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                    e = Error{ErrorCode::UnbufferedEscapeInView, key.offset,
                              "multimap key string_view requires a retained Document"};
                    return false;
                }
            }
            ValT val{};
            DirectSink<ValT> vsink(val, forbid_views);
            if (!parse_val(vsink, e)) return false;
            map.emplace(KeyT(key.bytes.empty() ? std::string_view{} : key.bytes), std::move(val));
            return true;
        }
    };

    template <typename RecT>
    struct RecordModelScope {
        RecT& rec;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] bool next_arg(ElemFn&& fn, Error& e) {
            rec.args.emplace_back();
            DirectSink<typename RecT::arg_type> asink(rec.args.back(), forbid_views);
            if (!fn(asink, e)) { rec.args.pop_back(); return false; }
            return true;
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] bool on_prop(const StringToken& key, ValueFn&& fn, SkipFn&&, Error& e) {
            typename RecT::prop_type pval{};
            DirectSink<typename RecT::prop_type> psink(pval, forbid_views);
            if (!fn(psink, e)) return false;
            rec.props.emplace_back(std::string(key.bytes), std::move(pval));
            return true;
        }
        template <typename BlockFn>
        [[nodiscard]] bool enter_block(BlockFn&& fn, Error& e) {
            rec.has_block = true;
            ReuseSeqScope<std::vector<RecT>> blk{rec.children, 0u, forbid_views};
            if (!fn(blk, e)) return false;
            if (rec.children.size() > blk.idx) rec.children.resize(blk.idx);
            return true;
        }
    };

    template <typename AggT>
    struct StructRecordAdapter {
        StructScope<AggT, false> inner;
        StructRecordAdapter(AggT& o, bool fv) noexcept : inner{o, fv} {}
        template <typename ElemFn>
        [[nodiscard]] bool next_arg(ElemFn&& fn, Error& e) {
            ValidateSink ignore{};
            return fn(ignore, e);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] bool on_prop(const StringToken& key, ValueFn&& fn, SkipFn&& skip, Error& e) {
            return inner.on_key(key, std::forward<ValueFn>(fn), std::forward<SkipFn>(skip), e);
        }
        template <typename BlockFn>
        [[nodiscard]] bool enter_block(BlockFn&& fn, Error& e) {
            ValidateSink::ArrayScope ignore{};
            return fn(ignore, e);
        }
    };

    template <typename ArrT>
    struct FixedArrScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        ArrT& arr;
        size_t& idx;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            if (idx >= std::tuple_size_v<ArrT>) [[unlikely]] {
                e = Error{ErrorCode::TypeMismatch, 0, "fixed std::array length exceeded"};
                return false;
            }
            DirectSink<typename ArrT::value_type> elem_sink(arr[idx++], forbid_views);
            return fn(elem_sink, e);
        }
    };

    template <typename SeqT>
    struct ReuseSeqScope {
        using elem_type = typename SeqT::value_type;
        static constexpr bool kIsContiguousArithScope =
            std::is_arithmetic_v<elem_type> && !std::same_as<elem_type, bool>;
        static constexpr bool kIsReflectableStructSeqScope =
            reflect::ReflectableAggregate<elem_type>;
        static constexpr bool kIsNestedArithVecScope = []() consteval {
            if constexpr (reflect::SequenceContainerLike<elem_type> && !reflect::is_byte_vector_v<elem_type>) {
                using inner_t = typename elem_type::value_type;
                return std::is_arithmetic_v<inner_t> && !std::same_as<inner_t, bool> &&
                       requires(elem_type& v) { v.resize(size_t{}); v.push_back(inner_t{}); v[size_t{}]; };
            }
            return false;
        }();

        SeqT& seq;
        size_t idx = 0;
        bool forbid_views;

        template <typename ParseElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_arith_element(ParseElemFn&& parse_fn, Error& e) {
            if (idx < seq.size()) [[likely]] {
                DirectSink<elem_type> elem_sink(seq[idx++], forbid_views);
                return parse_fn(elem_sink, e);
            }
            elem_type val{};
            DirectSink<elem_type> elem_sink(val, forbid_views);
            if (!parse_fn(elem_sink, e)) [[unlikely]] return false;
            seq.push_back(val);
            ++idx;
            return true;
        }

        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            if (idx < seq.size()) [[likely]] {
                DirectSink<typename SeqT::value_type> elem_sink(seq[idx++], forbid_views);
                return fn(elem_sink, e);
            }
            seq.emplace_back();
            DirectSink<typename SeqT::value_type> elem_sink(seq.back(), forbid_views);
            if (!fn(elem_sink, e)) [[unlikely]] {
                seq.pop_back();
                return false;
            }
            ++idx;
            return true;
        }
    };

    template <typename SeqT>
    struct SeqScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        SeqT& seq;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            typename SeqT::value_type item{};
            DirectSink<typename SeqT::value_type> elem_sink(item, forbid_views);
            if (!fn(elem_sink, e)) return false;
            seq.push_back(std::move(item));
            return true;
        }
    };

    template <typename MapT>
    struct MapScopeReuseOne {
        static constexpr bool kIsStructScope = false;
        MapT& map;
        bool forbid_views;
        bool matched_sole = false;

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&& skip_fn, Error& e) {
            using KeyT = typename MapT::key_type;
            using ValT = typename MapT::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!key.bytes.empty() && (forbid_views || key.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                    e = Error{ErrorCode::UnbufferedEscapeInView, key.offset,
                              "map key string_view requires a retained Document"};
                    return false;
                }
            }
            const std::string_view ksv = key.bytes.empty() ? std::string_view{} : key.bytes;
            if (!matched_sole) [[likely]] {
                auto it = map.begin();
                if (std::string_view(it->first) == ksv) [[likely]] {
                    matched_sole = true;
                    DirectSink<ValT> val_sink(it->second, forbid_views);
                    return parse_val(val_sink, e);
                }
                map.clear();
                matched_sole = true;
            }
            MapScope<MapT, false> fallback{map, forbid_views};
            return fallback.on_key(key, std::forward<ValueFn>(parse_val), std::forward<SkipFn>(skip_fn), e);
        }

    };

    template <typename MapT>
    struct MapScopeReuseSv {
        static constexpr bool kIsStructScope = false;
        MapT& map;
        const char* unvisited_tag;
        size_t reused_count = 0;
        bool forbid_views;

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& e) {
            using KeyT = typename MapT::key_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!key.bytes.empty() && (forbid_views || key.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                    e = Error{ErrorCode::UnbufferedEscapeInView, key.offset,
                              "map key string_view requires a retained Document"};
                    return false;
                }
            }
            const KeyT kobj(key.bytes.empty() ? std::string_view{} : key.bytes);
            auto [it, inserted] = map.try_emplace(kobj);
            if (!inserted && it->second.data() == unvisited_tag) [[likely]] {
                ++reused_count;
            }
            DirectSink<std::string_view> val_sink(it->second, forbid_views);
            return parse_val(val_sink, e);
        }

    };

    template <typename MapT, bool Merge>
    struct MapScope {
        static constexpr bool kIsStructScope = false;
        MapT& map;
        bool forbid_views;

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& e) {
            using KeyT = typename MapT::key_type;
            using ValT = typename MapT::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!key.bytes.empty() && (forbid_views || key.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                    e = Error{ErrorCode::UnbufferedEscapeInView, key.offset,
                              "map key string_view requires a retained Document"};
                    return false;
                }
            }
            const KeyT kobj(key.bytes.empty() ? std::string_view{} : key.bytes);
            if constexpr (requires { map.try_emplace(kobj); }) {
                auto [it, inserted] = map.try_emplace(kobj);
                if constexpr (!Merge && !(reflect::SequenceContainerLike<ValT> || std::same_as<ValT, std::string>)) {
                    if (!inserted) it->second = ValT{};
                }
                DirectSink<ValT> val_sink(it->second, forbid_views);
                return parse_val(val_sink, e);
            } else {
                auto& slot = map[kobj];
                if constexpr (!Merge) slot = ValT{};
                DirectSink<ValT> val_sink(slot, forbid_views);
                return parse_val(val_sink, e);
            }
        }

    };

    template <typename AggT, bool Merge>
    struct StructScope {
        using struct_type = AggT;
        static constexpr bool kIsStructScope = true;
        static constexpr size_t N = reflect::field_count_v<AggT>;
        static constexpr uint64_t kAllMask =
            (N == 0u) ? 0ULL : ((N >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << N) - 1ULL));
        using KeyMap = reflect::CompileTimeKeyMap<AggT>;

        AggT& obj;
        bool forbid_views;
        uint64_t seen_mask = 0;
        size_t expected_idx = 0;
        bool ordered = true;

        template <core::KeyFrameSpec FirstSpec, core::KeyFrameSpec NextSpec = FirstSpec,
                  bool SortedOrder = false, typename MatchKeyFn, typename ParseValFn>
        [[nodiscard]] FLEXSER_AINLINE OrderedFieldStep try_parse_ordered_fields(
            MatchKeyFn&& match_key, ParseValFn&& parse_val, Error& e) {
            if constexpr (N == 0u || Merge) {
                return OrderedFieldStep::FallbackMidPair;
            } else {
                using FirstKeys = core::PreFormattedKeys<AggT, FirstSpec>;
                using NextKeys = core::PreFormattedKeys<AggT, NextSpec>;
                constexpr auto kPerm = []() consteval {
                    std::array<size_t, N> idx{};
                    for (size_t i = 0; i < N; ++i) idx[i] = i;
                    if constexpr (SortedOrder && N > 1u) {
                        constexpr auto& names = reflect::field_names_v<AggT>;
                        for (size_t i = 0; i < N; ++i) {
                            for (size_t j = i + 1u; j < N; ++j) {
                                if (names[idx[j]] < names[idx[i]]) {
                                    const size_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
                                }
                            }
                        }
                    }
                    return idx;
                }();

                auto refs = reflect::detail::tie_fields<N>(obj);
                OrderedFieldStep status = OrderedFieldStep::Matched;

                [&]<size_t... Ks>(std::index_sequence<Ks...>) __attribute__((always_inline)) {
                    auto step_k = [&]<size_t K>() __attribute__((always_inline)) -> bool {
                        constexpr size_t I = kPerm[K];
                        constexpr auto& ent = (K == 0u) ? FirstKeys::kEntries[I] : NextKeys::kEntries[I];
                        constexpr auto& plain_ent = FirstKeys::kEntries[I];
                        status = match_key.template operator()<K, I, ent, plain_ent>(e);
                        if (status != OrderedFieldStep::Matched) [[unlikely]] {
                            for (size_t prev = 0; prev < K; ++prev) {
                                if (kPerm[prev] < 64u) seen_mask |= (uint64_t{1} << kPerm[prev]);
                            }
                            expected_idx = K;
                            ordered = false;
                            return false;
                        }
                        DirectSink<std::remove_reference_t<decltype(std::get<I>(refs))>> fsink(
                            std::get<I>(refs), forbid_views);
                        if (!parse_val(fsink, e)) [[unlikely]] {
                            status = OrderedFieldStep::Error;
                            return false;
                        }
                        return true;
                    };
                    if ((step_k.template operator()<Ks>() && ...)) [[likely]] {
                        seen_mask = kAllMask;
                    }
                }(std::make_index_sequence<N>{});

                return status;
            }
        }

        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&& skip_val, Error& e) {
            int fidx = -1;
            if (ordered && expected_idx < KeyMap::kFields &&
                flexser::detail::fast_eq(key.bytes, KeyMap::kNames[expected_idx])) [[likely]] {
                fidx = static_cast<int>(expected_idx++);
            } else {
                ordered = false;
                fidx = KeyMap::lookup(key.bytes, false);
            }
            if (fidx < 0) return skip_val(e);
            if (static_cast<unsigned>(fidx) < 64u) seen_mask |= (uint64_t{1} << static_cast<unsigned>(fidx));
            return reflect::dispatch_field(obj, fidx, [&](auto& fref, auto) {
                DirectSink<std::remove_reference_t<decltype(fref)>> fsink(fref, forbid_views);
                return parse_val(fsink, e);
            });
        }


        FLEXSER_AINLINE void finalize_omitted_fields() {
            if constexpr (!Merge && N > 0u && N <= 64u) {
                if (seen_mask == kAllMask) [[likely]] return;
                reset_unseen_cold();
            }
        }

    private:
        FLEXSER_NOINLINE_COLD void reset_unseen_cold() {
            AggT defaults{};
            auto refs = reflect::detail::tie_fields<N>(obj);
            auto def_refs = reflect::detail::tie_fields<N>(defaults);
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                auto reset_one = [&]<size_t I>() {
                    if ((seen_mask & (uint64_t{1} << I)) != 0ULL) return;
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
    };

    Clean& out_;
    bool forbid_views_ = false;
};


// ============================================================================
// 1.5 Optimistic Type-Prior Struct & Contiguous Sequence Engine (`dialect::fast`)
// ----------------------------------------------------------------------------
// Shared by all dialects that declare `KeyFrameSpec` (`BraceDialect`, `MsgPackDialect`,
// `BencodeDialect`). Uses static C++20 field types as an optimistic prior with
// single-instruction 8B wire-key guards, in-place `std::string`/`std::vector`
// capacity reuse, and a 3-strike mismatch budget that disables speculation on
// heterogeneous or reordered inputs without repeated rollback overhead.
// ============================================================================
namespace fast {

inline constexpr uint32_t kMaxSpeculationMisses = 3u;

template <typename F, int Depth = 0>
consteval bool can_decode_field() noexcept {
    using Clean = std::remove_cvref_t<F>;
    using Unwrapped = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<Clean&>()))>;
    if constexpr (!std::same_as<Clean, Unwrapped>) {
        return false;
    } else if constexpr (std::same_as<Clean, bool> ||
                         (std::is_arithmetic_v<Clean> && std::endian::native == std::endian::little) ||
                         std::same_as<Clean, std::string_view> ||
                         std::same_as<Clean, std::string> ||
                         reflect::is_byte_span_v<Clean> ||
                         reflect::is_byte_vector_v<Clean>) {
        return true;
    } else if constexpr (Depth < 2 && reflect::ReflectableAggregate<Clean>) {
        constexpr size_t SubN = reflect::field_count_v<Clean>;
        if constexpr (SubN == 0u || SubN > 16u) return false;
        else {
            using SubTie = decltype(reflect::detail::tie_fields<SubN>(std::declval<Clean&>()));
            return []<size_t... Js>(std::index_sequence<Js...>) consteval {
                return (can_decode_field<std::tuple_element_t<Js, SubTie>, Depth + 1>() && ...);
            }(std::make_index_sequence<SubN>{});
        }
    } else {
        return false;
    }
}

template <typename AggT, int Depth = 0>
consteval bool can_decode_struct() noexcept {
    if constexpr (!reflect::ReflectableAggregate<AggT>) {
        return false;
    } else {
        constexpr size_t N = reflect::field_count_v<AggT>;
        if constexpr (N == 0u || N > 16u) return false;
        else {
            using TieT = decltype(reflect::detail::tie_fields<N>(std::declval<AggT&>()));
            return []<size_t... Is>(std::index_sequence<Is...>) consteval {
                return (can_decode_field<std::tuple_element_t<Is, TieT>, Depth>() && ...);
            }(std::make_index_sequence<N>{});
        }
    }
}

template <typename Codec, typename PtrT, typename AggT>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_struct_reg(
    PtrT& __restrict q, const PtrT safe_end, const PtrT end,
    bool chk_u8, bool forbid_views, AggT& obj) {
    constexpr size_t N = reflect::field_count_v<AggT>;
    constexpr bool kSorted = []() consteval {
        if constexpr (requires { Codec::kSortedStructKeys; }) return Codec::kSortedStructKeys;
        else return false;
    }();
    using FirstKeys = core::PreFormattedKeys<AggT, Codec::kFirstKeySpec>;
    using NextKeys  = core::PreFormattedKeys<AggT, Codec::kNextKeySpec>;
    if constexpr (!FirstKeys::kAllBounded || !NextKeys::kAllBounded) {
        return false;
    } else {
        constexpr auto kPerm = []() consteval {
            std::array<size_t, N> idx{};
            for (size_t i = 0; i < N; ++i) idx[i] = i;
            if constexpr (kSorted && N > 1u) {
                constexpr auto& names = reflect::field_names_v<AggT>;
                for (size_t i = 0; i < N; ++i) {
                    for (size_t j = i + 1u; j < N; ++j) {
                        if (names[idx[j]] < names[idx[i]]) {
                            const size_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
                        }
                    }
                }
            }
            return idx;
        }();

        if (!Codec::template try_open_struct_reg<N>(q, safe_end, end)) [[unlikely]] return false;
        auto refs = reflect::detail::tie_fields<N>(obj);
        const bool ok = [&]<size_t... Ks>(std::index_sequence<Ks...>) __attribute__((always_inline)) -> bool {
            auto step_k = [&]<size_t K>() __attribute__((always_inline)) -> bool {
                constexpr size_t I = kPerm[K];
                constexpr auto& ent = (K == 0u) ? FirstKeys::kEntries[I] : NextKeys::kEntries[I];
                if (q >= safe_end) [[unlikely]] return false;
                if (dsl::detail::match_bytes_unchecked<ent.len>(
                        reinterpret_cast<const char*>(q), ent.bytes.data())) [[likely]] {
                    q += ent.len;
                } else if constexpr (requires { Codec::template try_match_alt_key_reg<K, I, AggT>(q, safe_end); }) {
                    if (!Codec::template try_match_alt_key_reg<K, I, AggT>(q, safe_end)) [[unlikely]] return false;
                } else {
                    return false;
                }
                auto& fref = std::get<I>(refs);
                using FT = std::remove_cvref_t<decltype(fref)>;
                if constexpr (reflect::ReflectableAggregate<FT>) {
                    return try_decode_struct_reg<Codec>(q, safe_end, end, chk_u8, forbid_views, fref);
                } else {
                    return Codec::try_read_scalar_reg(q, safe_end, end, chk_u8, forbid_views, fref);
                }
            };
            return (step_k.template operator()<Ks>() && ...);
        }(std::make_index_sequence<N>{});
        if (!ok || !Codec::template try_close_struct_reg<N>(q, end)) [[unlikely]] return false;
        return true;
    }
}


template <typename ArrScopeT>
consteval bool can_decode_seq_scope() noexcept {
    if constexpr (!ArrScopeT::kIsReflectableStructSeqScope) return false;
    else return can_decode_struct<typename ArrScopeT::elem_type>();
}

enum class SeqSpecStep : uint8_t { Continue = 0, Done = 1, Fallback = 2 };

template <typename Codec, typename PtrT, typename ArrScopeT, typename ReadyFn, typename AfterElemFn>
[[nodiscard]] FLEXSER_AINLINE bool decode_struct_seq(
    PtrT& p_in, const PtrT safe_end, const PtrT end, bool chk_u8,
    ArrScopeT& arr, size_t max_elems, size_t& inout_i,
    ReadyFn&& ready_at, AfterElemFn&& after_elem) {
    PtrT __restrict p = p_in;
    const PtrT field_safe = [&]() noexcept -> PtrT {
        if constexpr (requires { Codec::kSafeFieldMargin; }) {
            return (p < safe_end && static_cast<size_t>(safe_end - p) >= Codec::kSafeFieldMargin)
                       ? (safe_end - Codec::kSafeFieldMargin) : p;
        } else {
            return safe_end;
        }
    }();
    size_t idx_local = arr.idx;
    size_t seq_sz = arr.seq.size();
    auto* seq_data = arr.seq.data();
    uint32_t misses = 0u;
    const bool fviews = arr.forbid_views;
    for (; inout_i < max_elems && p < field_safe && misses <= kMaxSpeculationMisses && ready_at(p); ++inout_i) {
        PtrT q = p;
        if (idx_local < seq_sz) [[likely]] {
            if (!try_decode_struct_reg<Codec>(q, field_safe, end, chk_u8, fviews, seq_data[idx_local])) [[unlikely]] {
                ++misses;
                break;
            }
            ++idx_local;
        } else {
            arr.seq.emplace_back();
            seq_sz = arr.seq.size();
            seq_data = arr.seq.data();
            if (!try_decode_struct_reg<Codec>(q, field_safe, end, chk_u8, fviews, seq_data[idx_local])) [[unlikely]] {
                arr.seq.pop_back();
                seq_sz = arr.seq.size();
                seq_data = arr.seq.data();
                ++misses;
                break;
            }
            ++idx_local;
        }
        const SeqSpecStep st = after_elem(q);
        p = q;
        if (st == SeqSpecStep::Continue) [[likely]] continue;
        arr.idx = idx_local;
        p_in = p;
        ++inout_i;
        return (st == SeqSpecStep::Done);
    }
    arr.idx = idx_local;
    p_in = p;
    return false;
}

} // namespace fast

// ============================================================================
// 2. Unified Compile-Time Reflection Serializer (`emit_reflected`)
// ============================================================================

namespace detail {

template <size_t Len>
FLEXSER_AINLINE void copy_framed_literal(char*& __restrict p, const char* lit) noexcept {
    if constexpr (Len == 0u) {
        return;
    } else if constexpr (Len <= 8u) {
        std::memcpy(p, lit, 8u);
    } else if constexpr (Len <= 16u) {
        std::memcpy(p, lit, 8u);
        std::memcpy(p + Len - 8u, lit + Len - 8u, 8u);
    } else {
        std::memcpy(p, lit, Len);
    }
    p += Len;
}

template <typename Emitter, typename F>
consteval bool is_fast_batch_field_for() noexcept;

template <typename Emitter>
consteval bool emitter_has_fast_batch() noexcept {
    if constexpr (requires { Emitter::kHasFastBatchEmit; }) return Emitter::kHasFastBatchEmit;
    else return false;
}

template <typename Emitter, typename StructT>
consteval bool is_fast_batch_struct() noexcept {
    if constexpr (!reflect::ReflectableAggregate<StructT> || !emitter_has_fast_batch<Emitter>()) {
        return false;
    } else {
        constexpr size_t N = reflect::field_count_v<StructT>;
        if constexpr (N == 0u || N > 24u) return false;
        using Keys = core::PreFormattedKeys<StructT, Emitter::kWriteKeySpec>;
        if constexpr (!Keys::kAllBounded) return false;
        using Tup = typename reflect::CompileTimeKeyMap<StructT>::TupleT;
        return []<size_t... Is>(std::index_sequence<Is...>) consteval {
            return (is_fast_batch_field_for<Emitter, std::tuple_element_t<Is, Tup>>() && ...);
        }(std::make_index_sequence<N>{});
    }
}

template <typename Emitter, typename F>
consteval bool is_fast_batch_field_for() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<const F&>()))>;
    if constexpr (std::same_as<Clean, bool> ||
                  std::is_integral_v<Clean> ||
                  std::is_floating_point_v<Clean> ||
                  std::is_convertible_v<Clean, std::string_view> ||
                  reflect::is_byte_span_v<Clean> ||
                  reflect::is_byte_vector_v<Clean>) {
        return true;
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        return is_fast_batch_struct<Emitter, Clean>();
    } else {
        return false;
    }
}

template <typename Emitter, typename F>
FLEXSER_AINLINE size_t compute_fast_max_bytes(const F& raw_f) noexcept {
    const auto& uf = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(uf)>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        using Keys = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>;
        const auto refs = reflect::detail::tie_fields<N>(uf);
        return [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
            return Keys::kTotalLiteralBytes + 16u +
                   (compute_fast_max_bytes<Emitter>(std::get<Is>(refs)) + ...);
        }(std::make_index_sequence<N>{});
    } else {
        return Emitter::fast_field_max_bytes(uf);
    }
}

template <typename Emitter, typename F>
FLEXSER_AINLINE void write_fast_field_unchecked(
    flexser::detail::ByteSink& sink, char*& __restrict p, const F& raw_f, size_t remaining_bound) {
    const auto& uf = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(uf)>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        using Keys = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>;
        constexpr auto kPerm = []() consteval {
            std::array<size_t, N> idx{};
            for (size_t i = 0; i < N; ++i) idx[i] = i;
            if constexpr (Emitter::kSortObjectKeys && N > 1u) {
                constexpr auto& names = reflect::field_names_v<Clean>;
                for (size_t i = 0; i < N; ++i) {
                    for (size_t j = i + 1u; j < N; ++j) {
                        if (names[idx[j]] < names[idx[i]]) {
                            const size_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
                        }
                    }
                }
            }
            return idx;
        }();
        const auto refs = reflect::detail::tie_fields<N>(uf);
        Emitter::write_begin_object_unchecked(p, N);
        [&]<size_t... Ks>(std::index_sequence<Ks...>) __attribute__((always_inline)) {
            auto emit_one = [&]<size_t K>() __attribute__((always_inline)) {
                constexpr size_t I = kPerm[K];
                constexpr auto& ent = Keys::kEntries[I];
                if constexpr (K == 0u && Emitter::kSkipLeadingCommaOnFirstKey) {
                    copy_framed_literal<ent.len - 1u>(p, ent.bytes.data() + 1);
                } else {
                    copy_framed_literal<ent.len>(p, ent.bytes.data());
                }
                write_fast_field_unchecked<Emitter>(sink, p, std::get<I>(refs), remaining_bound);
            };
            (emit_one.template operator()<Ks>(), ...);
        }(std::make_index_sequence<N>{});
        Emitter::write_end_object_unchecked(p);
    } else {
        Emitter::write_fast_scalar_unchecked(sink, p, uf, remaining_bound);
    }
}

} // namespace detail

template <typename Emitter, typename T>
void emit_reflected(flexser::detail::ByteSink& sink, const T& raw_val) {
    const auto& val = serde::detail::unwrap_all(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;

    if constexpr (reflect::is_optional_v<Clean>) {
        if (val.has_value()) emit_reflected<Emitter>(sink, *val);
        else {
            if constexpr (requires { Emitter::emit_optional_none(sink); }) Emitter::emit_optional_none(sink);
            else Emitter::emit_null(sink);
        }
    } else if constexpr (std::same_as<Clean, UndefinedVal>) {
        if constexpr (requires { Emitter::emit_undefined(sink); }) Emitter::emit_undefined(sink);
        else Emitter::emit_null(sink);
    } else if constexpr (std::same_as<Clean, Decimal>) {
        if constexpr (requires { Emitter::emit_decimal(sink, std::string_view{}); }) Emitter::emit_decimal(sink, val.digits);
        else Emitter::emit_string(sink, val.digits);
    } else if constexpr (std::same_as<Clean, Symbol>) {
        if constexpr (requires { Emitter::emit_symbol(sink, std::string_view{}); }) Emitter::emit_symbol(sink, val.name);
        else Emitter::emit_string(sink, val.name);
    } else if constexpr (std::same_as<Clean, Keyword>) {
        if constexpr (requires { Emitter::emit_keyword(sink, std::string_view{}); }) Emitter::emit_keyword(sink, val.name);
        else Emitter::emit_string(sink, val.name);
    } else if constexpr (reflect::is_tagged_v<Clean>) {
        if constexpr (requires { Emitter::begin_tagged(sink, std::string_view{}); Emitter::end_tagged(sink); }) {
            Emitter::begin_tagged(sink, val.tag);
            emit_reflected<Emitter>(sink, val.value);
            Emitter::end_tagged(sink);
        } else {
            emit_reflected<Emitter>(sink, val.value);
        }
    } else if constexpr (reflect::is_record_v<Clean>) {
        if constexpr (requires { Emitter::emit_record_value(sink, val); }) {
            Emitter::emit_record_value(sink, val);
        } else {
            Emitter::begin_object(sink, val.props.size());
            for (size_t i = 0; i < val.props.size(); ++i) {
                Emitter::emit_key(sink, val.props[i].first, i);
                emit_reflected<Emitter>(sink, val.props[i].second);
            }
            Emitter::end_object(sink);
        }
    } else if constexpr (reflect::is_tuple_like_v<Clean>) {
        constexpr size_t N = std::tuple_size_v<Clean>;
        if constexpr (requires { Emitter::begin_tuple(sink, N); Emitter::end_tuple(sink); }) {
            Emitter::begin_tuple(sink, N);
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                ((Emitter::before_element(sink, Is), emit_reflected<Emitter>(sink, std::get<Is>(val))), ...);
            }(std::make_index_sequence<N>{});
            Emitter::end_tuple(sink);
        } else {
            Emitter::begin_array(sink, N);
            [&]<size_t... Is>(std::index_sequence<Is...>) {
                ((Emitter::before_element(sink, Is), emit_reflected<Emitter>(sink, std::get<Is>(val))), ...);
            }(std::make_index_sequence<N>{});
            Emitter::end_array(sink);
        }
    } else if constexpr (reflect::SetContainerLike<Clean>) {
        if constexpr (requires { Emitter::begin_set(sink, val.size()); Emitter::end_set(sink); }) {
            Emitter::begin_set(sink, val.size());
            size_t idx = 0;
            for (const auto& item : val) {
                Emitter::before_element(sink, idx++);
                emit_reflected<Emitter>(sink, item);
            }
            Emitter::end_set(sink);
        } else {
            Emitter::begin_array(sink, val.size());
            size_t idx = 0;
            for (const auto& item : val) {
                Emitter::before_element(sink, idx++);
                emit_reflected<Emitter>(sink, item);
            }
            Emitter::end_array(sink);
        }
    } else if constexpr (reflect::StringMultiMapLike<Clean>) {
        Emitter::begin_object(sink, val.size());
        size_t idx = 0;
        for (const auto& [k, v] : val) {
            Emitter::emit_key(sink, std::string_view(k), idx++);
            emit_reflected<Emitter>(sink, v);
        }
        Emitter::end_object(sink);
    } else if constexpr (std::same_as<Clean, bool>) {
        Emitter::emit_bool(sink, val);
    } else if constexpr (reflect::is_byte_span_v<Clean>) {
        Emitter::emit_bytes(sink, std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(val.data()), val.size()));
    } else if constexpr (reflect::is_byte_vector_v<Clean>) {
        Emitter::emit_bytes(sink, std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(val.data()), val.size()));
    } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
        Emitter::emit_i64(sink, static_cast<int64_t>(val));
    } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
        Emitter::emit_u64(sink, static_cast<uint64_t>(val));
    } else if constexpr (std::is_floating_point_v<Clean>) {
        Emitter::emit_f64(sink, static_cast<double>(val));
    } else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        Emitter::emit_string(sink, std::string_view(val));
    } else if constexpr (reflect::SequenceContainerLike<Clean> || reflect::is_std_array_v<Clean>) {
        using ElemClean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(*val.begin()))>;
        if constexpr (detail::emitter_has_fast_batch<Emitter>() && std::is_arithmetic_v<ElemClean>) {
            // Single-reservation dense numeric array emission (`[lon, lat]`, `vector<double>`, `vector<int>`)!
            const size_t n = val.size();
            Emitter::begin_array(sink, n);
            if (n > 0u) {
                sink.ensure(n * 42u + 8u);
                char* __restrict p = sink.raw_cursor();
                size_t idx = 0;
                for (const auto& item : val) {
                    if (idx++ > 0u) Emitter::write_elem_sep_unchecked(p);
                    Emitter::write_fast_scalar_unchecked(sink, p, serde::detail::unwrap_all(item), 0u);
                }
                sink.set_raw_cursor(p);
            }
            Emitter::end_array(sink);
        } else if constexpr (detail::is_fast_batch_struct<Emitter, ElemClean>()) {
            // Single-cursor batch emission across homogeneous reflected struct sequences (`vector<StructT>`)
            // benefiting JSON, JSON5, Hjson, MsgPack, and Bencode uniformly.
            const size_t n = val.size();
            Emitter::begin_array(sink, n);
            if (n > 0u) {
                char* __restrict p = sink.raw_cursor();
                char* __restrict pend = sink.raw_end();
                size_t idx = 0;
                for (const auto& item : val) {
                    const auto& uitem = serde::detail::unwrap_all(item);
                    const size_t bound = detail::compute_fast_max_bytes<Emitter>(uitem) + 8u;
                    if (static_cast<size_t>(pend - p) < bound) [[unlikely]] {
                        sink.set_raw_cursor(p);
                        sink.ensure(bound + 4096u);
                        p = sink.raw_cursor();
                        pend = sink.raw_end();
                    }
                    if (idx++ > 0u) Emitter::write_elem_sep_unchecked(p);
                    detail::write_fast_field_unchecked<Emitter>(sink, p, uitem, 0u);
                }
                sink.set_raw_cursor(p);
            }
            Emitter::end_array(sink);
        } else {
            Emitter::begin_array(sink, val.size());
            size_t idx = 0;
            for (const auto& item : val) {
                Emitter::before_element(sink, idx++);
                emit_reflected<Emitter>(sink, item);
            }
            Emitter::end_array(sink);
        }
    } else if constexpr (reflect::StringMapLike<Clean>) {
        if constexpr (Emitter::kSortObjectKeys) {
            using Pair = std::pair<std::string_view, const typename Clean::mapped_type*>;
            std::vector<Pair> sorted;
            sorted.reserve(val.size());
            for (const auto& [k, v] : val) sorted.emplace_back(std::string_view(k), &v);
            std::sort(sorted.begin(), sorted.end(), [](const Pair& a, const Pair& b) { return a.first < b.first; });
            Emitter::begin_object(sink, sorted.size());
            size_t idx = 0;
            for (const auto& [k, vp] : sorted) {
                Emitter::emit_key(sink, k, idx++);
                emit_reflected<Emitter>(sink, *vp);
            }
            Emitter::end_object(sink);
        } else {
            Emitter::begin_object(sink, val.size());
            size_t idx = 0;
            for (const auto& [k, v] : val) {
                Emitter::emit_key(sink, std::string_view(k), idx++);
                emit_reflected<Emitter>(sink, v);
            }
            Emitter::end_object(sink);
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        if constexpr (detail::is_fast_batch_struct<Emitter, Clean>()) {
            const size_t bound = detail::compute_fast_max_bytes<Emitter>(val);
            sink.ensure(bound);
            char* __restrict p = sink.raw_cursor();
            detail::write_fast_field_unchecked<Emitter>(sink, p, val, bound);
            sink.set_raw_cursor(p);
        } else {
            size_t active_fields = 0;
            if constexpr (Emitter::kNeedsExactContainerCount) {
                reflect::for_each_field(val, [&](std::string_view, const auto& f, auto) {
                    const auto& uf = serde::detail::unwrap_all(f);
                    using FC = std::remove_cvref_t<decltype(uf)>;
                    if constexpr (reflect::is_optional_v<FC>) {
                        if (uf.has_value() || !Emitter::kOmitNullOptionalFields) ++active_fields;
                    } else {
                        ++active_fields;
                    }
                });
            }
            Emitter::begin_object(sink, active_fields);

            if constexpr (Emitter::kSortObjectKeys && N > 0u) {
                constexpr auto kPerm = []() consteval {
                    std::array<size_t, N> idx{};
                    for (size_t i = 0; i < N; ++i) idx[i] = i;
                    constexpr auto& names = reflect::field_names_v<Clean>;
                    for (size_t i = 0; i < N; ++i) {
                        for (size_t j = i + 1; j < N; ++j) {
                            if (names[idx[j]] < names[idx[i]]) {
                                const size_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
                            }
                        }
                    }
                    return idx;
                }();
                const auto refs = reflect::detail::tie_fields<N>(val);
                constexpr auto& names = reflect::field_names_v<Clean>;
                size_t emitted = 0;
                [&]<size_t... Ks>(std::index_sequence<Ks...>) {
                    auto emit_k = [&]<size_t K>() {
                        constexpr size_t I = kPerm[K];
                        const auto& uf = serde::detail::unwrap_all(std::get<I>(refs));
                        using FC = std::remove_cvref_t<decltype(uf)>;
                        if constexpr (reflect::is_optional_v<FC>) {
                            if (!uf.has_value() && Emitter::kOmitNullOptionalFields) return;
                        }
                        if constexpr (requires { Emitter::kWriteKeySpec; }) {
                            constexpr auto& ent = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>::kEntries[I];
                            if constexpr (ent.len > 0u) {
                                if constexpr (Emitter::kSkipLeadingCommaOnFirstKey) {
                                    if (emitted++ == 0u) sink.put_raw(ent.bytes.data() + 1, ent.len - 1u);
                                    else sink.put_raw(ent.bytes.data(), ent.len);
                                } else {
                                    ++emitted;
                                    sink.put_raw(ent.bytes.data(), ent.len);
                                }
                                emit_reflected<Emitter>(sink, uf);
                                return;
                            }
                        }
                        Emitter::emit_key(sink, names[I], emitted++);
                        emit_reflected<Emitter>(sink, uf);
                    };
                    (emit_k.template operator()<Ks>(), ...);
                }(std::make_index_sequence<N>{});
            } else if constexpr (N > 0u && requires { Emitter::kWriteKeySpec; }) {
                using Keys = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>;
                const auto refs = reflect::detail::tie_fields<N>(val);
                constexpr auto& names = reflect::field_names_v<Clean>;
                size_t emitted = 0;
                [&]<size_t... Is>(std::index_sequence<Is...>) {
                    auto emit_i = [&]<size_t I>() {
                        const auto& uf = serde::detail::unwrap_all(std::get<I>(refs));
                        using FC = std::remove_cvref_t<decltype(uf)>;
                        if constexpr (reflect::is_optional_v<FC>) {
                            if (!uf.has_value() && Emitter::kOmitNullOptionalFields) return;
                        }
                        constexpr auto& ent = Keys::kEntries[I];
                        if constexpr (ent.len > 0u) {
                            if constexpr (Emitter::kSkipLeadingCommaOnFirstKey) {
                                if (emitted++ == 0u) sink.put_raw(ent.bytes.data() + 1, ent.len - 1u);
                                else sink.put_raw(ent.bytes.data(), ent.len);
                            } else {
                                ++emitted;
                                sink.put_raw(ent.bytes.data(), ent.len);
                            }
                        } else {
                            Emitter::emit_key(sink, names[I], emitted++);
                        }
                        emit_reflected<Emitter>(sink, uf);
                    };
                    (emit_i.template operator()<Is>(), ...);
                }(std::make_index_sequence<N>{});
            } else {
                size_t emitted = 0;
                reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto) {
                    const auto& uf = serde::detail::unwrap_all(f);
                    using FC = std::remove_cvref_t<decltype(uf)>;
                    if constexpr (reflect::is_optional_v<FC>) {
                        if (!uf.has_value() && Emitter::kOmitNullOptionalFields) return;
                    }
                    Emitter::emit_key(sink, fn, emitted++);
                    emit_reflected<Emitter>(sink, uf);
                });
            }
            Emitter::end_object(sink);
        }
    }
}

template <typename Emitter>
void emit_dom_node(flexser::detail::ByteSink& sink, Node raw_n) {
    Node n = raw_n.is_ref() ? raw_n.deref() : raw_n;
    if (!n || n.is_null()) { Emitter::emit_null(sink); return; }
    switch (n.kind()) {
        case NodeKind::Undefined:
            if constexpr (requires { Emitter::emit_undefined(sink); }) Emitter::emit_undefined(sink);
            else Emitter::emit_null(sink);
            break;
        case NodeKind::Bytes:
            Emitter::emit_bytes(sink, n.as_bytes());
            break;
        case NodeKind::Decimal:
            if constexpr (requires { Emitter::emit_decimal(sink, std::string_view{}); }) Emitter::emit_decimal(sink, n.text());
            else Emitter::emit_string(sink, n.text());
            break;
        case NodeKind::Symbol:
            if constexpr (requires { Emitter::emit_symbol(sink, std::string_view{}); }) Emitter::emit_symbol(sink, n.text());
            else Emitter::emit_string(sink, n.text());
            break;
        case NodeKind::Keyword:
            if constexpr (requires { Emitter::emit_keyword(sink, std::string_view{}); }) Emitter::emit_keyword(sink, n.text());
            else Emitter::emit_string(sink, n.text());
            break;
        case NodeKind::Set: {
            if constexpr (requires { Emitter::begin_set(sink, size_t{}); Emitter::end_set(sink); }) {
                Emitter::begin_set(sink, n.size());
                size_t idx = 0;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    Emitter::before_element(sink, idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_set(sink);
            } else {
                Emitter::begin_array(sink, n.size());
                size_t idx = 0;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    Emitter::before_element(sink, idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_array(sink);
            }
            break;
        }
        case NodeKind::Tuple: {
            if constexpr (requires { Emitter::begin_tuple(sink, size_t{}); Emitter::end_tuple(sink); }) {
                Emitter::begin_tuple(sink, n.size());
                size_t idx = 0;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    Emitter::before_element(sink, idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_tuple(sink);
            } else {
                Emitter::begin_array(sink, n.size());
                size_t idx = 0;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    Emitter::before_element(sink, idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_array(sink);
            }
            break;
        }
        case NodeKind::Tagged: {
            if constexpr (requires { Emitter::emit_tagged_dom(sink, n); }) {
                Emitter::emit_tagged_dom(sink, n);
            } else if constexpr (requires { Emitter::begin_tagged(sink, std::string_view{}); Emitter::end_tagged(sink); }) {
                Emitter::begin_tagged(sink, n.tag());
                if (Node v = n.tagged_value()) emit_dom_node<Emitter>(sink, v);
                Emitter::end_tagged(sink);
            } else if (Node v = n.tagged_value()) {
                emit_dom_node<Emitter>(sink, v);
            } else {
                Emitter::emit_string(sink, n.tag());
            }
            break;
        }
        case NodeKind::RecordNode: {
            if constexpr (requires { Emitter::emit_record_dom(sink, n); }) {
                Emitter::emit_record_dom(sink, n);
            } else {
                Emitter::begin_object(sink, n.props_count());
                size_t idx = 0;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (c.name().empty() || c.name() == flexser::detail::kRecordBlockKey) continue;
                    Emitter::emit_key(sink, c.name(), idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_object(sink);
            }
            break;
        }
        case NodeKind::Bool:  Emitter::emit_bool(sink, n.as<bool>()); break;
        case NodeKind::Int: {
            constexpr bool kRaw = []() consteval {
                if constexpr (requires { Emitter::kPreservesDecimalText; }) return Emitter::kPreservesDecimalText;
                else return false;
            }();
            if constexpr (kRaw) {
                if (n.format() == Format::Json) { sink.put_sv(n.text()); break; }
            }
            if (const auto iv = n.try_as<int64_t>()) Emitter::emit_i64(sink, *iv);
            else if (const auto uv = n.try_as<uint64_t>()) Emitter::emit_u64(sink, *uv);
            else Emitter::emit_null(sink);
            break;
        }
        case NodeKind::Float: {
            constexpr bool kRaw = []() consteval {
                if constexpr (requires { Emitter::kPreservesDecimalText; }) return Emitter::kPreservesDecimalText;
                else return false;
            }();
            if constexpr (kRaw) {
                if (n.format() == Format::Json) { sink.put_sv(n.text()); break; }
            }
            if (const auto dv = n.try_as<double>()) Emitter::emit_f64(sink, *dv);
            else Emitter::emit_null(sink);
            break;
        }
        case NodeKind::Array: {
            Emitter::begin_array(sink, n.size());
            size_t idx = 0;
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                Emitter::before_element(sink, idx++);
                emit_dom_node<Emitter>(sink, c);
            }
            Emitter::end_array(sink);
            break;
        }
        case NodeKind::Object:
        case NodeKind::Element: {
            if constexpr (Emitter::kSortObjectKeys) {
                std::vector<Node> kids;
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (n.is_element() && c.name().empty()) continue;
                    kids.push_back(c);
                }
                std::sort(kids.begin(), kids.end(), [](Node a, Node b) { return a.name() < b.name(); });
                Emitter::begin_object(sink, kids.size());
                for (size_t i = 0; i < kids.size(); ++i) {
                    Emitter::emit_key(sink, kids[i].name(), i);
                    emit_dom_node<Emitter>(sink, kids[i]);
                }
                Emitter::end_object(sink);
            } else {
                size_t cnt = 0;
                if (n.has_attrs()) {
                    for (Attribute a : n.attributes()) { (void)a; ++cnt; }
                }
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (n.is_element() && c.name().empty()) continue;
                    ++cnt;
                }
                Emitter::begin_object(sink, cnt);
                size_t idx = 0;
                if (n.has_attrs()) {
                    for (Attribute a : n.attributes()) {
                        Emitter::emit_key(sink, a.name(), idx++);
                        Emitter::emit_string(sink, a.value());
                    }
                }
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (n.is_element() && c.name().empty()) continue;
                    Emitter::emit_key(sink, c.name(), idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
                Emitter::end_object(sink);
            }
            break;
        }
        default:
            Emitter::emit_string(sink, n.text());
            break;
    }
}


namespace detail {

FLEXSER_AINLINE void copy_tape_slice_fast(
    char*& __restrict dst, const char* __restrict src, size_t n, const char* in_safe_end) noexcept {
    if (n <= 16u && src <= in_safe_end) [[likely]] {
        std::memcpy(dst, src, 16u);
        dst += n;
        return;
    }
    if (n <= 32u && src + 16u <= in_safe_end) [[likely]] {
        std::memcpy(dst, src, 16u);
        std::memcpy(dst + 16u, src + 16u, 16u);
        dst += n;
        return;
    }
    std::memcpy(dst, src, n);
    dst += n;
}

inline void write_brace_tape_linear(flexser::detail::ByteSink& sink, const Document& doc) {
    const core::TapeView tv{doc};
    const size_t total = tv.count();
    if (total <= 1u) {
        sink.put_raw("null", 4u);
        return;
    }
    const TapeNode* __restrict const nodes = tv.raw_nodes();
    const char* __restrict const in_base = tv.input_base();
    const char* __restrict const in_end = tv.input_end();
    const char* __restrict const in_safe_end = (in_end - in_base >= 16) ? (in_end - 16) : in_base;
    const char* __restrict const arena_base = tv.arena_base();

    sink.ensure(doc.raw_input().size() + 64u);
    char* __restrict p = sink.raw_cursor();
    char* __restrict pend = sink.raw_end();

    struct DomWriteFrame {
        uint32_t end_idx;
        char closer;
    };
    flexser::detail::SmallStack<DomWriteFrame, 64> stack;
    DomWriteFrame frame{static_cast<uint32_t>(total), '\0'};
    bool first_in_container = true;

    auto ensure_room = [&](size_t need) __attribute__((always_inline)) {
        if (static_cast<size_t>(pend - p) < need) [[unlikely]] {
            sink.set_raw_cursor(p);
            sink.ensure(need + 4096u);
            p = sink.raw_cursor();
            pend = sink.raw_end();
        }
    };

    for (uint32_t idx = 1u; idx < total; ++idx) {
        while (frame.closer != '\0' && idx == frame.end_idx) {
            ensure_room(16u);
            *p++ = frame.closer;
            frame = stack.pop();
            first_in_container = false;
        }

        const TapeNode& n = nodes[idx];
        ensure_room(64u);

        if (!first_in_container && frame.closer != '\0') {
            *p++ = ',';
        }

        if (frame.closer == '}') {
            const uint32_t klen = n.raw_key_len();
            if (klen == 0u) [[unlikely]] {
                p[0] = '"'; p[1] = '"'; p[2] = ':'; p += 3;
            } else if (!n.has_key_in_arena()) [[likely]] {
                ensure_room(klen + 8u);
                const char* ksrc = in_base + n.key_or_len - 1u;
                if (ksrc >= in_base && ksrc[0] == '"' && ksrc[klen + 1u] == '"') [[likely]] {
                    if (ksrc + klen + 2u < in_end && ksrc[klen + 2u] == ':') [[likely]] {
                        copy_tape_slice_fast(p, ksrc, klen + 3u, in_safe_end);
                    } else {
                        copy_tape_slice_fast(p, ksrc, klen + 2u, in_safe_end);
                        *p++ = ':';
                    }
                } else {
                    sink.set_raw_cursor(p);
                    sink.put_double_quoted(std::string_view(in_base + n.key_or_len, klen));
                    sink.put_char(':');
                    p = sink.raw_cursor();
                    pend = sink.raw_end();
                }
            } else {
                sink.set_raw_cursor(p);
                sink.put_double_quoted(std::string_view(arena_base + n.key_or_len, klen));
                sink.put_char(':');
                p = sink.raw_cursor();
                pend = sink.raw_end();
            }
        }

        switch (n.kind()) {
            case NodeKind::Object:
            case NodeKind::Array: {
                const bool is_obj = (n.kind() == NodeKind::Object);
                const char opn = is_obj ? '{' : '[';
                const char cls = is_obj ? '}' : ']';
                if (n.val_or_end == idx + 1u) {
                    p[0] = opn;
                    p[1] = cls;
                    p += 2;
                    first_in_container = false;
                } else {
                    *p++ = opn;
                    stack.push_unchecked_within_cap(frame);
                    frame = DomWriteFrame{n.val_or_end, cls};
                    first_in_container = true;
                }
                break;
            }
            case NodeKind::String: {
                const uint32_t vlen = n.raw_val_len();
                if (vlen == 0u) {
                    p[0] = '"'; p[1] = '"'; p += 2;
                } else if (!n.has_val_in_arena()) [[likely]] {
                    ensure_room(vlen + 8u);
                    const char* vsrc = in_base + n.val_or_end - 1u;
                    if (vsrc >= in_base && vsrc[0] == '"' && vsrc[vlen + 1u] == '"') [[likely]] {
                        copy_tape_slice_fast(p, vsrc, vlen + 2u, in_safe_end);
                    } else {
                        sink.set_raw_cursor(p);
                        sink.put_double_quoted(std::string_view(in_base + n.val_or_end, vlen));
                        p = sink.raw_cursor();
                        pend = sink.raw_end();
                    }
                } else {
                    sink.set_raw_cursor(p);
                    sink.put_double_quoted(std::string_view(arena_base + n.val_or_end, vlen));
                    p = sink.raw_cursor();
                    pend = sink.raw_end();
                }
                first_in_container = false;
                break;
            }
            case NodeKind::Int:
            case NodeKind::Float: {
                const uint32_t vlen = n.raw_val_len();
                ensure_room(vlen + 8u);
                if (!n.has_val_in_arena()) [[likely]] {
                    copy_tape_slice_fast(p, in_base + n.val_or_end, vlen, in_safe_end);
                } else {
                    std::memcpy(p, arena_base + n.val_or_end, vlen);
                    p += vlen;
                }
                first_in_container = false;
                break;
            }
            case NodeKind::Bool:
                if (n.bool_val()) { std::memcpy(p, "true", 4u); p += 4; }
                else              { std::memcpy(p, "false", 5u); p += 5; }
                first_in_container = false;
                break;
            default:
                std::memcpy(p, "null", 4u);
                p += 4;
                first_in_container = false;
                break;
        }
    }

    while (frame.closer != '\0') {
        ensure_room(16u);
        *p++ = frame.closer;
        frame = stack.pop();
    }
    sink.set_raw_cursor(p);
}

} // namespace detail

template <typename Emitter>
inline void write_dom_with(flexser::detail::ByteSink& sink, const Document& doc) {
    constexpr bool kLinear = []() consteval {
        if constexpr (requires { Emitter::kLinearBraceDomWrite; }) return Emitter::kLinearBraceDomWrite;
        else return false;
    }();
    if constexpr (kLinear) {
        const core::TapeView tv{doc};
        if ((tv.format() == Format::Json || tv.format() == Format::Hjson) && !tv.has_overflows()) [[likely]] {
            detail::write_brace_tape_linear(sink, doc);
            return;
        }
    }
    emit_dom_node<Emitter>(sink, doc.root());
}

// ============================================================================
// 3. Generic Action Drivers (`validate`, `parse_dom_into`, `read_direct`, `transcode`)
// ============================================================================

template <typename DialectT, typename... Opts>
[[nodiscard]] Result<void> validate(std::string_view input, Opts&&... opts) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    ValidateSink sink{};
    if (!DialectT::parse_root(input, sink, err, std::forward<Opts>(opts)...)) return err;
    return {};
}

template <typename DialectT, typename... Opts>
[[nodiscard]] Result<void> parse_dom_into(Document& doc, std::string_view raw_input, Opts&&... opts) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view input = raw_input;
    size_t bom = 0;
    if constexpr (requires { DialectT::kStripUtf8Bom; }) {
        if constexpr (DialectT::kStripUtf8Bom) {
            bom = flexser::detail::strip_utf8_bom(input);
        }
    }
    const size_t init_nodes = (input.size() / 8u) + 32u;
    TapeBuilder tb(doc, DialectT::kFormat, input.data(), input.size(), init_nodes);
    TapeBatchState batch(tb, input.data(), input.size(), init_nodes);
    TapeValueSink sink(batch, 0u);
    if constexpr (requires { DialectT::parse_root_no_bom(input, bom, sink, err, std::forward<Opts>(opts)...); }) {
        if (!DialectT::parse_root_no_bom(input, bom, sink, err, std::forward<Opts>(opts)...)) return err;
    } else {
        if (!DialectT::parse_root(input, sink, err, std::forward<Opts>(opts)...)) return err;
    }
    batch.finish();
    return {};
}

template <typename DialectT, typename T, typename... Opts>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false, Opts&&... opts) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    DirectSink<T> sink(out, forbid_views);
    if (!DialectT::parse_root(input, sink, err, std::forward<Opts>(opts)...)) return err;
    return {};
}

template <typename DialectT, typename T, typename... Opts>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false, Opts&&... opts) {
    T out{};
    auto r = read_direct_into<DialectT, T>(input, out, forbid_views, std::forward<Opts>(opts)...);
    if (!r) return r.error();
    return out;
}

// Sink D: Zero-DOM Streaming L1 Transcoder (`TranscodeSink<Emitter>`)
template <typename Emitter>
class TranscodeSink {
    struct StreamArrScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        flexser::detail::ByteSink& s;
        size_t& idx;
        template <typename ElemFn>
        bool next_element(ElemFn&& fn, Error& e) {
            Emitter::before_element(s, idx++);
            TranscodeSink<Emitter> sub(s);
            return fn(sub, e);
        }
    };
    struct BufArrScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        std::vector<std::string>& items;
        template <typename ElemFn>
        bool next_element(ElemFn&& fn, Error& e) {
            flexser::detail::ByteSink item_sink(64u);
            TranscodeSink<Emitter> sub(item_sink);
            if (!fn(sub, e)) return false;
            items.push_back(item_sink.to_string());
            return true;
        }
    };
    struct BufObjScope {
        static constexpr bool kIsStructScope = false;
        std::vector<std::pair<std::string, std::string>>& kvs;
        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        bool on_key(const StringToken& k, ValueFn&& parse_val, SkipFn&&, Error& e) {
            flexser::detail::ByteSink vsink(64u);
            TranscodeSink<Emitter> sub(vsink);
            if (!parse_val(sub, e)) return false;
            kvs.emplace_back(std::string(k.bytes), vsink.to_string());
            return true;
        }
    };
    struct BufRecScope {
        std::vector<std::string> args;
        std::vector<std::pair<std::string, std::string>> props;
        std::vector<std::string> children;
        bool has_block = false;
        template <typename ElemFn>
        bool next_arg(ElemFn&& fn, Error& e) {
            flexser::detail::ByteSink asink(32u);
            TranscodeSink<Emitter> sub(asink);
            if (!fn(sub, e)) return false;
            args.push_back(asink.to_string());
            return true;
        }
        template <typename ValueFn, typename SkipFn>
        bool on_prop(const StringToken& k, ValueFn&& fn, SkipFn&&, Error& e) {
            flexser::detail::ByteSink psink(32u);
            TranscodeSink<Emitter> sub(psink);
            if (!fn(sub, e)) return false;
            props.emplace_back(std::string(k.bytes), psink.to_string());
            return true;
        }
        template <typename BlockFn>
        bool enter_block(BlockFn&& fn, Error& e) {
            has_block = true;
            BufArrScope bscope{children};
            return fn(bscope, e);
        }
    };
    struct StreamObjScope {
        static constexpr bool kIsStructScope = false;
        flexser::detail::ByteSink& s;
        size_t& idx;
        template <typename ValueFn>
        [[nodiscard]] FLEXSER_AINLINE bool field(const StringToken& key, ValueFn&& fn, Error& err) {
            return on_key(key, fn, [&](Error& se) { ValidateSink vs{}; return fn(vs, se); }, err);
        }
        template <typename ValueFn, typename SkipFn>
        bool on_key(const StringToken& k, ValueFn&& parse_val, SkipFn&&, Error& e) {
            Emitter::emit_key(s, k.bytes, idx++);
            TranscodeSink<Emitter> sub(s);
            return parse_val(sub, e);
        }
    };

public:
    using target_type = void;
    explicit constexpr TranscodeSink(flexser::detail::ByteSink& out) noexcept : sink_(out) {}

    [[nodiscard]] constexpr uint32_t next_node_index() const noexcept { return 0u; }
    [[nodiscard]] FLEXSER_AINLINE bool on_null(size_t, Error&) { Emitter::emit_null(sink_); return true; }
    [[nodiscard]] FLEXSER_AINLINE bool on_undefined(size_t, Error&) {
        if constexpr (requires { Emitter::emit_undefined(sink_); }) Emitter::emit_undefined(sink_);
        else Emitter::emit_null(sink_);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_decimal(const StringToken& tok, Error&) {
        if constexpr (requires { Emitter::emit_decimal(sink_, std::string_view{}); }) Emitter::emit_decimal(sink_, tok.bytes);
        else Emitter::emit_string(sink_, tok.bytes);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_symbol(const StringToken& tok, Error&) {
        if constexpr (requires { Emitter::emit_symbol(sink_, std::string_view{}); }) Emitter::emit_symbol(sink_, tok.bytes);
        else Emitter::emit_string(sink_, tok.bytes);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_keyword(const StringToken& tok, Error&) {
        if constexpr (requires { Emitter::emit_keyword(sink_, std::string_view{}); }) Emitter::emit_keyword(sink_, tok.bytes);
        else Emitter::emit_string(sink_, tok.bytes);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_ref(uint32_t, size_t off, Error& err) {
        err = Error{ErrorCode::InvalidSyntax, off, "streaming transcode does not support DAG back-refs"};
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_bool(bool v, size_t, Error&) { Emitter::emit_bool(sink_, v); return true; }
    [[nodiscard]] FLEXSER_AINLINE bool on_i64(int64_t v, size_t, Error&) { Emitter::emit_i64(sink_, v); return true; }
    [[nodiscard]] FLEXSER_AINLINE bool on_u64(uint64_t v, size_t, Error&) { Emitter::emit_u64(sink_, v); return true; }
    [[nodiscard]] FLEXSER_AINLINE bool on_f64(double v, size_t, Error&) { Emitter::emit_f64(sink_, v); return true; }

    [[nodiscard]] FLEXSER_AINLINE bool on_number(const NumberToken& tok, Error& err) {
        constexpr bool kRawNum = []() consteval {
            if constexpr (requires { Emitter::kPreservesDecimalText; }) return Emitter::kPreservesDecimalText;
            else return false;
        }();
        if constexpr (kRawNum) {
            sink_.put_sv(tok.raw);
            return true;
        } else {
            if (tok.kind == NodeKind::Int) {
                int64_t iv = 0;
                if (num::detail::read_strict_number<int64_t>(tok.raw, iv)) { Emitter::emit_i64(sink_, iv); return true; }
                uint64_t uv = 0;
                if (num::detail::read_strict_number<uint64_t>(tok.raw, uv)) { Emitter::emit_u64(sink_, uv); return true; }
            }
            double dv = 0.0;
            if (!num::detail::read_strict_number<double>(tok.raw, dv)) {
                err = Error{ErrorCode::InvalidNumber, tok.offset, "number overflow during transcoding"};
                return false;
            }
            Emitter::emit_f64(sink_, dv);
            return true;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_string(const StringToken& tok, Error&) {
        Emitter::emit_string(sink_, tok.bytes);
        return true;
    }


    [[nodiscard]] FLEXSER_AINLINE bool on_bytes(const BytesToken& tok, Error&) {
        Emitter::emit_bytes(sink_, tok.bytes);
        return true;
    }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] bool enter_array(size_t size_hint, size_t, BodyFn&& body, Error& err) {
        if constexpr (Emitter::kNeedsExactContainerCount) {
            if (size_hint > 0u) {
                Emitter::begin_array(sink_, size_hint);
                size_t idx = 0;
                StreamArrScope scope{sink_, idx};
                if (!body(scope, err)) return false;
                Emitter::end_array(sink_);
                return true;
            }
            std::vector<std::string> items;
            BufArrScope bscope{items};
            if (!body(bscope, err)) return false;
            Emitter::begin_array(sink_, items.size());
            for (size_t i = 0; i < items.size(); ++i) {
                Emitter::before_element(sink_, i);
                sink_.put_sv(items[i]);
            }
            Emitter::end_array(sink_);
            return true;
        } else {
            Emitter::begin_array(sink_, size_hint);
            size_t idx = 0;
            StreamArrScope scope{sink_, idx};
            if (!body(scope, err)) return false;
            Emitter::end_array(sink_);
            return true;
        }
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] bool enter_object(size_t size_hint, size_t, BodyFn&& body, Error& err) {
        if constexpr (Emitter::kSortObjectKeys || Emitter::kNeedsExactContainerCount) {
            std::vector<std::pair<std::string, std::string>> kvs;
            if (size_hint > 0u && size_hint <= 4096u) kvs.reserve(size_hint);
            BufObjScope bscope{kvs};
            if (!body(bscope, err)) return false;
            if constexpr (Emitter::kSortObjectKeys) {
                std::sort(kvs.begin(), kvs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            }
            Emitter::begin_object(sink_, kvs.size());
            for (size_t i = 0; i < kvs.size(); ++i) {
                Emitter::emit_key(sink_, kvs[i].first, i);
                sink_.put_sv(kvs[i].second);
            }
            Emitter::end_object(sink_);
            return true;
        } else {
            Emitter::begin_object(sink_, size_hint);
            size_t idx = 0;
            StreamObjScope scope{sink_, idx};
            if (!body(scope, err)) return false;
            Emitter::end_object(sink_);
            return true;
        }
    }

    template <typename BodyFn>
    [[nodiscard]] bool enter_set(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        return enter_array(size_hint, off, std::forward<BodyFn>(body), err);
    }
    template <typename BodyFn>
    [[nodiscard]] bool enter_tuple(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        return enter_array(size_hint, off, std::forward<BodyFn>(body), err);
    }
    template <typename ValueFn>
    [[nodiscard]] bool enter_tagged(const StringToken& tag, size_t, ValueFn&& parse_inner, Error& err) {
        if constexpr (requires { Emitter::begin_tagged(sink_, std::string_view{}); Emitter::end_tagged(sink_); }) {
            Emitter::begin_tagged(sink_, tag.bytes);
            if (!parse_inner(*this, err)) return false;
            Emitter::end_tagged(sink_);
            return true;
        }
        return parse_inner(*this, err);
    }
    [[nodiscard]] bool on_unit_variant(const StringToken& tag, size_t off, Error& err) {
        return on_symbol(tag, err);
    }
    template <typename BodyFn>
    [[nodiscard]] bool enter_record(const StringToken& name, size_t, BodyFn&& body, Error& err) {
        BufRecScope rscope{};
        if (!body(rscope, err)) return false;
        const size_t total_keys =
            (!name.bytes.empty() ? 1u : 0u) + (!rscope.args.empty() ? 1u : 0u) +
            rscope.props.size() + (rscope.has_block ? 1u : 0u);
        Emitter::begin_object(sink_, total_keys);
        size_t idx = 0;
        if (!name.bytes.empty()) {
            Emitter::emit_key(sink_, "$name", idx++);
            Emitter::emit_string(sink_, name.bytes);
        }
        if (!rscope.args.empty()) {
            Emitter::emit_key(sink_, "$args", idx++);
            Emitter::begin_array(sink_, rscope.args.size());
            for (size_t i = 0; i < rscope.args.size(); ++i) {
                Emitter::before_element(sink_, i);
                sink_.put_sv(rscope.args[i]);
            }
            Emitter::end_array(sink_);
        }
        for (const auto& [k, v] : rscope.props) {
            Emitter::emit_key(sink_, k, idx++);
            sink_.put_sv(v);
        }
        if (rscope.has_block) {
            Emitter::emit_key(sink_, "$children", idx++);
            Emitter::begin_array(sink_, rscope.children.size());
            for (size_t i = 0; i < rscope.children.size(); ++i) {
                Emitter::before_element(sink_, i);
                sink_.put_sv(rscope.children[i]);
            }
            Emitter::end_array(sink_);
        }
        Emitter::end_object(sink_);
        return true;
    }

private:
    flexser::detail::ByteSink& sink_;
};

template <typename SrcDialect, typename DstEmitter>
[[nodiscard]] Result<std::string> transcode(std::string_view input) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    flexser::detail::ByteSink out(input.size() + 64u);
    TranscodeSink<DstEmitter> sink(out);
    if (!SrcDialect::parse_root(input, sink, err)) return err;
    return out.to_string();
}

// Dispatches a prototype/merge-inherited field (`<<`, defaults, etc.) into `scope` ONLY if `key`
// has not already been explicitly populated in the current object scope.
template <typename ScopeT, typename ValueFn, typename SkipFn>
[[nodiscard]] FLEXSER_AINLINE bool dispatch_merged_key(
    ScopeT& scope, const StringToken& key, ValueFn&& parse_val, SkipFn&& skip_val, Error& e) {
    if constexpr (ScopeT::kIsStructScope) {
        scope.ordered = false;
        const int fidx = ScopeT::KeyMap::lookup(key.bytes, false);
        if (fidx < 0) return skip_val(e);
        if (static_cast<unsigned>(fidx) < 64u) {
            const uint64_t bit = uint64_t{1} << static_cast<unsigned>(fidx);
            if ((scope.seen_mask & bit) != 0ULL) return skip_val(e);
            scope.seen_mask |= bit;
        }
        return reflect::dispatch_field(scope.obj, fidx, [&](auto& fref, auto) {
            DirectSink<std::remove_reference_t<decltype(fref)>> fsink(fref, scope.forbid_views);
            return parse_val(fsink, e);
        });
    } else if constexpr (requires { scope.map; }) {
        using MapT = std::remove_cvref_t<decltype(scope.map)>;
        using KeyT = typename MapT::key_type;
        const KeyT kobj(key.bytes.empty() ? std::string_view{} : key.bytes);
        const auto it = scope.map.find(kobj);
        if constexpr (requires { scope.unvisited_tag; }) {
            if (it != scope.map.end() && it->second.data() != scope.unvisited_tag) return skip_val(e);
        } else {
            if (it != scope.map.end()) return skip_val(e);
        }
        return scope.on_key(key, std::forward<ValueFn>(parse_val), std::forward<SkipFn>(skip_val), e);
    } else {
        return scope.on_key(key, std::forward<ValueFn>(parse_val), std::forward<SkipFn>(skip_val), e);
    }
}

} // namespace dialect
} // namespace flexser
