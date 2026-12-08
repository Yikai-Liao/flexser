// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dialect.hpp — Polymorphic Dialect, Scoped Sinks & Fast-Batch Reflection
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
#include "staging.hpp"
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

namespace flexser::dialect {

using dsl::ByteCursor;
using dsl::BytesToken;
using dsl::NumberToken;
using dsl::StringOrigin;
using dsl::StringToken;
using dsl::TextCursor;

template <typename AggT, bool Sorted>
consteval auto sorted_field_perm() noexcept {
    constexpr size_t N = reflect::field_count_v<AggT>;
    std::array<size_t, N> idx{};
    for (size_t i = 0; i < N; ++i) idx[i] = i;
    if constexpr (Sorted && N > 1u) {
        constexpr auto& names = reflect::field_names_v<AggT>;
        for (size_t i = 0; i < N; ++i)
            for (size_t j = i + 1u; j < N; ++j)
                if (names[idx[j]] < names[idx[i]]) std::swap(idx[i], idx[j]);
    }
    return idx;
}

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
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(
            const StringToken&, ValueFn&& parse_val, SkipFn&&, Error& err) noexcept {
            ValidateSink f{};
            return parse_val(f, err);
        }
    };

    [[nodiscard]] constexpr bool on_null(size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bool(bool, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_i64(int64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_u64(uint64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_f64(double, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_number(const NumberToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_string(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bytes(const BytesToken&, Error&) noexcept { return true; }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ArrayScope scope{};
        return body(scope, err);
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t, size_t, BodyFn&& body, Error& err) noexcept {
        ObjectScope scope{};
        return body(scope, err);
    }
};

struct TapeSinkState {
    core::RawTapeEmitter emit;
    const char* in_base = nullptr;
    size_t in_len = 0;

    TapeSinkState(TapeBuilder& builder, const char* base, size_t len, size_t initial_extra)
        : emit(builder, initial_extra), in_base(base), in_len(len) {}
};

class TapeValueSink {
public:
    using target_type = void;

    constexpr TapeValueSink(TapeSinkState& st, uint32_t parent_idx,
                            uint32_t key_off = 0, uint32_t key_len = 0, bool key_arena = false) noexcept
        : st_(st), parent_(parent_idx), koff_(key_off), klen_(key_len), karena_(key_arena) {}

    struct ArrayScope {
        static constexpr bool kIsContiguousArithScope = false;
        static constexpr bool kIsNestedArithVecScope = false;
        static constexpr bool kIsReflectableStructSeqScope = false;
        TapeSinkState& st;
        uint32_t arr_idx;
        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& err) {
            TapeValueSink elem(st, arr_idx);
            return fn(elem, err);
        }
    };

    struct ObjectScope {
        static constexpr bool kIsStructScope = false;
        TapeSinkState& st;
        uint32_t obj_idx;
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& err) {
            uint32_t koff = 0; bool karena = false;
            resolve_span(st, key.bytes, key.origin, koff, karena);
            TapeValueSink f(st, obj_idx, koff, static_cast<uint32_t>(key.bytes.size()), karena);
            return parse_val(f, err);
        }
    };

    [[nodiscard]] FLEXSER_AINLINE bool on_null(size_t, Error&) {
        (void)st_.emit.emit_leaf(NodeKind::Null, parent_, koff_, klen_, karena_, 0u, 0u, false, false);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_bool(bool v, size_t, Error&) {
        (void)st_.emit.emit_leaf(NodeKind::Bool, parent_, koff_, klen_, karena_, 0u, 0u, false, v);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_number(const NumberToken& tok, Error&) {
        return emit_sv_leaf(tok.kind, tok.raw, StringOrigin::InputBorrowed);
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_i64(int64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.emit.tb.arena().alloc_raw(24u, aoff);
        const auto len = static_cast<uint32_t>(num::write_i64_radix100(dst, v) - dst);
        st_.emit.tb.arena().commit_used(aoff, len);
        (void)st_.emit.emit_leaf(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_u64(uint64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.emit.tb.arena().alloc_raw(24u, aoff);
        const auto len = static_cast<uint32_t>(num::write_u64_radix100(dst, v) - dst);
        st_.emit.tb.arena().commit_used(aoff, len);
        (void)st_.emit.emit_leaf(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_f64(double v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = st_.emit.tb.arena().alloc_raw(40u, aoff);
        const auto len = static_cast<uint32_t>(
            num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(dst, dst + 40, v) - dst);
        st_.emit.tb.arena().commit_used(aoff, len);
        (void)st_.emit.emit_leaf(NodeKind::Float, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_string(const StringToken& tok, Error&) {
        return emit_sv_leaf(NodeKind::String, tok.bytes, tok.origin);
    }
    [[nodiscard]] FLEXSER_AINLINE bool on_bytes(const BytesToken& tok, Error&) {
        return emit_sv_leaf(NodeKind::Bytes, std::string_view(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size()), tok.origin);
    }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.emit.emit_container(NodeKind::Array, parent_, koff_, klen_, karena_);
        ArrayScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.emit.close_container(idx);
        return true;
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = st_.emit.emit_container(NodeKind::Object, parent_, koff_, klen_, karena_);
        ObjectScope scope{st_, idx};
        if (!body(scope, err)) return false;
        st_.emit.close_container(idx);
        return true;
    }

    static FLEXSER_AINLINE void resolve_span(
        TapeSinkState& st, std::string_view bytes, StringOrigin origin, uint32_t& out_off, bool& out_arena) {
        if (bytes.empty()) { out_off = 0u; out_arena = false; return; }
        if (origin == StringOrigin::InputBorrowed && st.in_base != nullptr) [[likely]] {
            const auto b = reinterpret_cast<uintptr_t>(st.in_base);
            const auto p = reinterpret_cast<uintptr_t>(bytes.data());
            if (p >= b && (p - b) <= st.in_len) [[likely]] {
                out_off = static_cast<uint32_t>(p - b);
                out_arena = false;
                return;
            }
        }
        out_off = st.emit.tb.arena().append(bytes);
        out_arena = true;
    }

private:
    [[nodiscard]] FLEXSER_AINLINE bool emit_sv_leaf(NodeKind kind, std::string_view sv, StringOrigin orig) {
        uint32_t voff = 0; bool varena = false;
        resolve_span(st_, sv, orig, voff, varena);
        (void)st_.emit.emit_leaf(kind, parent_, koff_, klen_, karena_, voff, static_cast<uint32_t>(sv.size()), varena, false);
        return true;
    }

    TapeSinkState& st_;
    uint32_t parent_ = 0, koff_ = 0, klen_ = 0;
    bool karena_ = false;
};

template <typename T>
concept ReusableSeqContainer = requires(T& c, size_t n) {
    c[n]; c.resize(n); c.data(); c.emplace_back(); c.pop_back();
};

template <typename T>
concept ErasableMapContainer = requires(T& m) { m.erase(m.begin()); };

template <typename RawT>
class DirectSink {
    using UnwrappedRef = decltype(serde::detail::unwrap_all(std::declval<RawT&>()));
    using Clean = std::remove_cvref_t<UnwrappedRef>;

    [[nodiscard]] FLEXSER_AINLINE auto sub_opt() requires reflect::is_optional_v<Clean> {
        if (!out_.has_value()) out_.emplace();
        return DirectSink<typename Clean::value_type>(*out_, forbid_views_);
    }

    template <typename IntT>
    [[nodiscard]] FLEXSER_AINLINE bool assign_int(IntT v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) return sub_opt().assign_int(v, off, err);
        else if constexpr (std::is_integral_v<Clean> && !std::same_as<Clean, bool>) {
            if (!std::in_range<Clean>(v)) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, off, "integer out of range"};
                return false;
            }
            out_ = static_cast<Clean>(v);
            return true;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            out_ = static_cast<Clean>(v);
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected numeric target"};
            return false;
        }
    }

public:
    using target_type = Clean;

    constexpr DirectSink(RawT& target, bool forbid_views) noexcept
        : out_(serde::detail::unwrap_all(target)), forbid_views_(forbid_views) {}

    [[nodiscard]] FLEXSER_AINLINE std::string* direct_string_ptr() noexcept {
        if constexpr (std::same_as<Clean, std::string>) return &out_;
        else return nullptr;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_null(size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) { out_.reset(); return true; }
        err = Error{ErrorCode::TypeMismatch, off, "unexpected null for non-optional field"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_bool(bool v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) return sub_opt().on_bool(v, off, err);
        else if constexpr (std::same_as<Clean, bool>) { out_ = v; return true; }
        err = Error{ErrorCode::TypeMismatch, off, "expected boolean target"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_i64(int64_t v, size_t off, Error& err) { return assign_int(v, off, err); }
    [[nodiscard]] FLEXSER_AINLINE bool on_u64(uint64_t v, size_t off, Error& err) { return assign_int(v, off, err); }

    [[nodiscard]] FLEXSER_AINLINE bool on_f64(double v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) return sub_opt().on_f64(v, off, err);
        else if constexpr (std::is_floating_point_v<Clean>) { out_ = static_cast<Clean>(v); return true; }
        err = Error{ErrorCode::TypeMismatch, off, "expected floating-point target"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_number(const NumberToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) return sub_opt().on_number(tok, err);
        else if constexpr (std::is_arithmetic_v<Clean> && !std::same_as<Clean, bool>)
            return serde::detail::decode_strict_number(tok.raw, tok.offset, out_, err);
        err = Error{ErrorCode::TypeMismatch, tok.offset, "expected numeric target"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_borrowed_string(const char* ptr, size_t len, size_t off, Error& err) {
        if constexpr (std::same_as<Clean, std::string_view>) {
            if (len > 0u && forbid_views_) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, off, "borrowed string_view requires persistent input"};
                return false;
            }
            out_ = len == 0u ? std::string_view{} : std::string_view(ptr, len);
            return true;
        }
        return on_string(StringToken{std::string_view(ptr, len), StringOrigin::InputBorrowed, off}, err);
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_string(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) return sub_opt().on_string(tok, err);
        else if constexpr (std::same_as<Clean, std::string_view>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset, "string_view requires retained Document"};
                return false;
            }
            out_ = tok.bytes.empty() ? std::string_view{} : tok.bytes;
            return true;
        } else if constexpr (std::same_as<Clean, std::string>) {
            const size_t n = tok.bytes.size();
            if (out_.size() == n) [[likely]] {
                if (n >= 8u && n <= 16u) [[likely]] {
                    std::memcpy(out_.data(), tok.bytes.data(), 8u);
                    std::memcpy(out_.data() + n - 8u, tok.bytes.data() + n - 8u, 8u);
                    return true;
                }
                if (n > 0u) std::memcpy(out_.data(), tok.bytes.data(), n);
                return true;
            }
            out_.assign(tok.bytes.data(), n);
            return true;
        } else if constexpr (reflect::is_byte_span_v<Clean>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset, "byte span requires persistent buffer"};
                return false;
            }
            out_ = Clean(reinterpret_cast<typename Clean::element_type*>(tok.bytes.data()), tok.bytes.size());
            return true;
        } else if constexpr (reflect::is_byte_vector_v<Clean>) {
            const auto* bp = reinterpret_cast<const typename Clean::value_type*>(tok.bytes.data());
            out_.assign(bp, bp + tok.bytes.size());
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, tok.offset, "expected string target"};
            return false;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool on_bytes(const BytesToken& tok, Error& err) {
        return on_string(StringToken{
            std::string_view(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size()), tok.origin, tok.offset}, err);
    }

    template <bool Append = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_array(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            return sub_opt().template enter_array<Append>(size_hint, off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::is_std_array_v<Clean>) {
            size_t idx = 0;
            FixedArrScope<Clean> scope{out_, idx, forbid_views_};
            if (!body(scope, err)) return false;
            if (idx != std::tuple_size_v<Clean>) {
                err = Error{ErrorCode::TypeMismatch, off, "fixed std::array length mismatch"};
                return false;
            }
            return true;
        } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            if constexpr (ReusableSeqContainer<Clean>) {
                const size_t start_idx = Append ? out_.size() : 0u;
                if (size_hint > 0u && out_.capacity() < start_idx + size_hint)
                    out_.reserve(start_idx + std::min<size_t>(size_hint, 65536u));
                SeqScope<Clean, true> scope{out_, start_idx, forbid_views_};
                if (!body(scope, err)) return false;
                if (out_.size() > scope.idx) out_.resize(scope.idx);
                return true;
            } else {
                if constexpr (!Append) out_.clear();
                SeqScope<Clean, false> scope{out_, 0u, forbid_views_};
                return body(scope, err);
            }
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected sequence container target"};
            return false;
        }
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] FLEXSER_AINLINE bool enter_object(size_t, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            return sub_opt().template enter_object<Merge>(0u, off, std::forward<BodyFn>(body), err);
        } else if constexpr (reflect::StringMapLike<Clean>) {
            core::MapReuseScratch local_sc;
            core::MapReuseScratch* sc_ptr = nullptr;
            bool owns_tls = false;
            MapScope<Clean, Merge> scope{out_, nullptr, 0u, false, forbid_views_};
            if constexpr (!Merge && MapScope<Clean, Merge>::kRefIter && ErasableMapContainer<Clean>) {
                auto& tls_sc = core::MapReuseScratch::tls();
                if (!out_.empty()) [[likely]] {
                    if (!tls_sc.in_use) [[likely]] { tls_sc.in_use = true; owns_tls = true; sc_ptr = &tls_sc; }
                    else sc_ptr = &local_sc;
                    scope.init_reuse(*sc_ptr);
                } else if (tls_sc.cached_map == &out_) tls_sc.cached_map = nullptr;
            } else if constexpr (!Merge) {
                out_.clear();
            }
            const bool ok = body(scope, err);
            if (ok && scope.reuse_active && scope.visited_unique < out_.size()) [[unlikely]]
                scope.flush_unvisited();
            if (owns_tls) sc_ptr->in_use = false;
            return ok;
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

private:
    template <typename T> friend class DirectSink;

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

public:
    template <typename SeqT, bool Reuse>
    struct SeqScope {
        using elem_type = typename SeqT::value_type;
        static constexpr bool kIsContiguousArithScope = Reuse && std::is_arithmetic_v<elem_type> && !std::same_as<elem_type, bool>;
        static constexpr bool kIsReflectableStructSeqScope = Reuse && reflect::ReflectableAggregate<elem_type>;
        static constexpr bool kIsNestedArithVecScope = []() consteval {
            if constexpr (Reuse && reflect::SequenceContainerLike<elem_type> && !reflect::is_byte_vector_v<elem_type>) {
                using inner_t = typename elem_type::value_type;
                return std::is_arithmetic_v<inner_t> && !std::same_as<inner_t, bool> &&
                       requires(elem_type& v) { v.resize(size_t{}); v.push_back(inner_t{}); v[size_t{}]; };
            }
            return false;
        }();

        SeqT& seq;
        size_t idx = 0;
        bool forbid_views;

        template <typename ElemFn>
        [[nodiscard]] FLEXSER_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            if constexpr (Reuse) {
                if (idx < seq.size()) [[likely]] {
                    DirectSink<elem_type> elem_sink(seq[idx++], forbid_views);
                    return fn(elem_sink, e);
                }
                seq.emplace_back();
                DirectSink<elem_type> elem_sink(seq.back(), forbid_views);
                if (!fn(elem_sink, e)) [[unlikely]] { seq.pop_back(); return false; }
                ++idx;
                return true;
            } else {
                elem_type item{};
                DirectSink<elem_type> elem_sink(item, forbid_views);
                if (!fn(elem_sink, e)) return false;
                seq.push_back(std::move(item));
                return true;
            }
        }
    };

    template <typename MapT, bool Merge>
    struct MapScope {
        static constexpr bool kIsStructScope = false;
        static constexpr bool kRefIter = std::is_lvalue_reference_v<decltype(*std::declval<MapT&>().begin())>;
        using PairPtr = std::conditional_t<kRefIter, typename MapT::value_type*, void*>;

        MapT& map;
        core::MapReuseScratch* sc = nullptr;
        size_t visited_unique = 0;
        bool reuse_active = false;
        bool forbid_views = false;

        void init_reuse(core::MapReuseScratch& s) {
            if constexpr (kRefIter) {
                sc = &s;
                const size_t n = map.size();
                if (++s.gen == 0u) [[unlikely]] {
                    s.key_to_slot.clear();
                    s.slots.clear();
                    s.wire_slots.clear();
                    s.cached_map = nullptr;
                    s.gen = 1u;
                }
                const auto fit = map.begin();
                const std::string_view fksv(fit->first);
                const uint64_t ftag = core::make_map_key_tag(fksv.data(), fksv.size());
                const void* fv = &fit->second;
                if (s.cached_map == &map && s.cached_size == n &&
                    s.cached_first_val == fv && s.cached_first_tag == ftag) [[likely]] {
                    s.wire_cursor = 0u;
                    s.recording_wire = (s.wire_slots.size() != n);
                    if (s.recording_wire) s.wire_slots.clear();
                    reuse_active = true;
                    return;
                }
                s.cached_map = nullptr;
                s.key_to_slot.clear();
                s.key_to_slot.reserve(n);
                s.slots.clear();
                s.slots.reserve(n);
                s.wire_slots.clear();
                s.wire_slots.reserve(n);
                for (auto& kv : map) {
                    const std::string_view ksv(kv.first);
                    const uint64_t tag = core::make_map_key_tag(ksv.data(), ksv.size());
                    const uint32_t idx = s.slots.push_back(core::ReuseVal{reinterpret_cast<uintptr_t>(&kv), 0u});
                    if (!s.key_to_slot.emplace(tag, idx).second) [[unlikely]] {
                        map.clear();
                        return;
                    }
                }
                s.cached_map = &map;
                s.cached_size = n;
                s.cached_first_val = fv;
                s.cached_first_tag = ftag;
                s.wire_cursor = 0u;
                s.recording_wire = true;
                reuse_active = true;
            }
        }

        [[nodiscard]] FLEXSER_AINLINE typename MapT::mapped_type* try_match_wire_bracket_key(
            const char* bk0, size_t avail, bool in_safe_zone, size_t& out_klen,
            bool& out_dup, core::ReuseVal*& out_slot, const typename MapT::key_type** out_kp) noexcept {
            if constexpr (kRefIter) {
                if (sc->recording_wire || sc->wire_cursor >= sc->wire_slots.size()) return nullptr;
                const core::OrderedReuseSlot& ws = sc->wire_slots[sc->wire_cursor];
                if (avail < static_cast<size_t>(ws.key_len) + 2u) return nullptr;
                if (bk0[ws.key_len] != ']' || bk0[ws.key_len + 1u] != '\n') return nullptr;
                auto& rv = sc->slots[ws.slot_idx];
                auto* pair_p = reinterpret_cast<PairPtr>(rv.pair_ptr);
                if (ws.key_len <= 8u && in_safe_zone) [[likely]] {
                    const uint64_t mask = (ws.key_len == 8u) ? ~0ULL : ((1ULL << (ws.key_len * 8u)) - 1ULL);
                    if (((flexser::detail::load_u64_le(bk0) ^ ws.raw_w0) & mask) != 0ULL) return nullptr;
                } else {
                    const std::string_view stored(pair_p->first);
                    if (stored.size() != ws.key_len || (ws.key_len > 0u && std::memcmp(bk0, stored.data(), ws.key_len) != 0))
                        return nullptr;
                }
                ++sc->wire_cursor;
                out_klen = ws.key_len;
                out_slot = &rv;
                out_dup = (rv.gen == sc->gen);
                *out_kp = &pair_p->first;
                return &pair_p->second;
            } else {
                (void)bk0; (void)avail; (void)in_safe_zone; (void)out_klen; (void)out_dup; (void)out_slot; (void)out_kp;
                return nullptr;
            }
        }

        [[nodiscard]] FLEXSER_AINLINE typename MapT::mapped_type* lookup_reused(
            const char* k0, size_t klen, bool in_safe_zone, bool& out_dup,
            core::ReuseVal*& out_slot, const typename MapT::key_type** out_kp) {
            out_slot = nullptr;
            if constexpr (kRefIter) {
                const uint64_t tag = in_safe_zone ? core::make_map_key_tag_fast(k0, klen) : core::make_map_key_tag(k0, klen);
                if (!sc->recording_wire && sc->wire_cursor < sc->wire_slots.size()) [[likely]] {
                    const core::OrderedReuseSlot& ws = sc->wire_slots[sc->wire_cursor];
                    if (ws.tag == tag) [[likely]] {
                        auto& rv = sc->slots[ws.slot_idx];
                        auto* pair_p = reinterpret_cast<PairPtr>(rv.pair_ptr);
                        if (!core::is_hashed_map_key_tag(tag) ||
                            std::string_view(pair_p->first) == std::string_view(k0, klen)) [[likely]] {
                            ++sc->wire_cursor;
                            out_slot = &rv;
                            out_dup = (rv.gen == sc->gen);
                            *out_kp = &pair_p->first;
                            return &pair_p->second;
                        }
                    }
                    sc->wire_cursor = UINT32_MAX;
                    sc->wire_slots.clear();
                }
                auto it = sc->key_to_slot.find(tag);
                if (it == sc->key_to_slot.end()) return nullptr;
                auto& rv = sc->slots[it->second];
                auto* pair_p = reinterpret_cast<PairPtr>(rv.pair_ptr);
                if (core::is_hashed_map_key_tag(tag) &&
                    std::string_view(pair_p->first) != std::string_view(k0, klen)) [[unlikely]] {
                    return nullptr;
                }
                if (sc->recording_wire && rv.gen != sc->gen) {
                    const uint64_t rw0 = flexser::detail::pack_first8(k0, klen < 8u ? klen : 8u);
                    sc->wire_slots.push_back(core::OrderedReuseSlot{tag, rw0, static_cast<uint32_t>(klen), it->second});
                }
                out_slot = &rv;
                out_dup = (rv.gen == sc->gen);
                *out_kp = &pair_p->first;
                return &pair_p->second;
            } else {
                (void)k0; (void)klen; (void)in_safe_zone; (void)out_dup; (void)out_kp;
                return nullptr;
            }
        }

        FLEXSER_AINLINE void mark_reused_visited(core::ReuseVal* rv) noexcept {
            if (rv->gen != sc->gen) { rv->gen = sc->gen; ++visited_unique; }
        }

        FLEXSER_NOINLINE_COLD void flush_unvisited() {
            if (!reuse_active) return;
            sc->cached_map = nullptr;
            sc->wire_slots.clear();
            sc->recording_wire = false;
            reuse_active = false;
            if (visited_unique == 0u) { map.clear(); return; }
            if (visited_unique >= map.size()) return;
            if constexpr (kRefIter && requires { map.erase(map.begin()); }) {
                size_t idx = 0u;
                for (auto it = map.begin(); it != map.end();) {
                    bool visited = false;
                    if (idx < sc->slots.size() &&
                        reinterpret_cast<PairPtr>(sc->slots[idx].pair_ptr) == &*it) [[likely]] {
                        visited = (sc->slots[idx].gen == sc->gen);
                        ++idx;
                    } else {
                        const std::string_view ksv(it->first);
                        auto f = sc->key_to_slot.find(core::make_map_key_tag(ksv.data(), ksv.size()));
                        visited = (f != sc->key_to_slot.end() && sc->slots[f->second].gen == sc->gen);
                    }
                    if (!visited) {
                        if constexpr (std::is_void_v<decltype(map.erase(it))>) map.erase(it++);
                        else it = map.erase(it);
                    } else ++it;
                }
            }
        }


        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] FLEXSER_AINLINE bool on_key(const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& e) {
            using KeyT = typename MapT::key_type;
            using ValT = typename MapT::mapped_type;
            if constexpr (std::same_as<KeyT, std::string_view>) {
                if (!key.bytes.empty() && (forbid_views || key.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                    e = Error{ErrorCode::UnbufferedEscapeInView, key.offset, "map key string_view requires retained Document"};
                    return false;
                }
            }
            const std::string_view ksv = key.bytes.empty() ? std::string_view{} : key.bytes;
            if constexpr (!Merge) {
                if (reuse_active) [[likely]] {
                    bool dup = false; core::ReuseVal* rv = nullptr; const KeyT* kp = nullptr;
                    if (ValT* vp = lookup_reused(ksv.data(), ksv.size(), false, dup, rv, &kp)) [[likely]] {
                        if constexpr (std::same_as<KeyT, std::string_view>) *const_cast<KeyT*>(kp) = ksv;
                        mark_reused_visited(rv);
                        DirectSink<ValT> val_sink(*vp, forbid_views);
                        return parse_val(val_sink, e);
                    }
                    flush_unvisited();
                }
            }
            if (sc) sc->cached_map = nullptr;
            const KeyT kobj(ksv);
            if constexpr (requires { map.try_emplace(kobj); }) {
                auto [it, inserted] = map.try_emplace(kobj);
                if (!inserted) {
                    if constexpr (std::same_as<KeyT, std::string_view>) const_cast<KeyT&>(it->first) = ksv;
                    if constexpr (!Merge && !(reflect::SequenceContainerLike<ValT> || std::same_as<ValT, std::string> ||
                                              reflect::ReflectableAggregate<ValT> || reflect::StringMapLike<ValT>)) it->second = ValT{};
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
        static constexpr bool kIsMergeScope = Merge;
        static constexpr size_t N = reflect::field_count_v<AggT>;
        static constexpr uint64_t kAllMask = (N == 0u) ? 0ULL : ((N >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << N) - 1ULL));
        using KeyMap = reflect::CompileTimeKeyMap<AggT>;

        AggT& obj;
        bool forbid_views;
        uint64_t seen_mask = 0;
        size_t expected_idx = 0;
        bool ordered = true;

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
                if (seen_mask != kAllMask) [[unlikely]] reset_unseen_cold();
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

namespace fast {

inline constexpr uint32_t kMaxSpeculationMisses = 3u;

template <typename F, int Depth = 0>
consteval bool can_decode_field() noexcept {
    using Clean = std::remove_cvref_t<F>;
    using Unwrapped = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<Clean&>()))>;
    if constexpr (!std::same_as<Clean, Unwrapped>) return false;
    else if constexpr (std::same_as<Clean, bool> ||
                       (std::is_arithmetic_v<Clean> && std::endian::native == std::endian::little) ||
                       std::same_as<Clean, std::string_view> || std::same_as<Clean, std::string> ||
                       reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return true;
    else if constexpr (Depth < 2 && reflect::ReflectableAggregate<Clean>) {
        constexpr size_t SubN = reflect::field_count_v<Clean>;
        if constexpr (SubN == 0u || SubN > 16u) return false;
        else {
            using SubTie = decltype(reflect::detail::tie_fields<SubN>(std::declval<Clean&>()));
            return []<size_t... Js>(std::index_sequence<Js...>) consteval {
                return (can_decode_field<std::tuple_element_t<Js, SubTie>, Depth + 1>() && ...);
            }(std::make_index_sequence<SubN>{});
        }
    } else return false;
}

template <typename AggT, int Depth = 0>
consteval bool can_decode_struct() noexcept {
    if constexpr (!reflect::ReflectableAggregate<AggT>) return false;
    else {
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
    bool chk_u8, bool forbid_views, AggT& obj);

template <typename Codec, size_t K, size_t I, typename AggT, typename FirstKeys, typename NextKeys, typename PtrT, typename FieldT>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_struct_field_k(
    PtrT& __restrict q, const PtrT safe_end, const PtrT end,
    bool chk_u8, bool forbid_views, FieldT& fref) {
    constexpr auto& ent = (K == 0u) ? FirstKeys::kEntries[I] : NextKeys::kEntries[I];
    if (q >= safe_end) [[unlikely]] return false;
    if (dsl::detail::match_bytes_unchecked<ent.len>(reinterpret_cast<const char*>(q), ent.bytes.data())) [[likely]] {
        q += ent.len;
    } else if constexpr (requires { Codec::template try_match_alt_key_reg<K, I, AggT>(q, safe_end); }) {
        if (!Codec::template try_match_alt_key_reg<K, I, AggT>(q, safe_end)) [[unlikely]] return false;
    } else return false;
    using FT = std::remove_cvref_t<FieldT>;
    if constexpr (reflect::ReflectableAggregate<FT>)
        return try_decode_struct_reg<Codec>(q, safe_end, end, chk_u8, forbid_views, fref);
    else
        return Codec::try_read_scalar_reg(q, safe_end, end, chk_u8, forbid_views, fref);
}

template <typename Codec, bool kSorted, typename FirstKeys, typename NextKeys, typename PtrT, typename AggT, typename RefsT, size_t... Ks>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_struct_fields_seq(
    PtrT& __restrict q, const PtrT safe_end, const PtrT end,
    bool chk_u8, bool forbid_views, RefsT& refs, std::index_sequence<Ks...>) {
    constexpr auto kPerm = sorted_field_perm<AggT, kSorted>();
    return (try_decode_struct_field_k<Codec, Ks, kPerm[Ks], AggT, FirstKeys, NextKeys>(
                q, safe_end, end, chk_u8, forbid_views, std::get<kPerm[Ks]>(refs)) && ...);
}

template <typename Codec, typename PtrT, typename AggT>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_struct_fields_reg(
    PtrT& __restrict q, const PtrT safe_end, const PtrT end,
    bool chk_u8, bool forbid_views, AggT& obj) {
    constexpr size_t N = reflect::field_count_v<AggT>;
    constexpr bool kSorted = []() consteval {
        if constexpr (requires { Codec::kSortedStructKeys; }) return Codec::kSortedStructKeys;
        else return false;
    }();
    using FirstKeys = core::PreFormattedKeys<AggT, Codec::kFirstKeySpec>;
    using NextKeys  = core::PreFormattedKeys<AggT, Codec::kNextKeySpec>;
    if constexpr (!FirstKeys::kAllBounded || !NextKeys::kAllBounded) return false;
    else {
        auto refs = reflect::detail::tie_fields<N>(obj);
        return try_decode_struct_fields_seq<Codec, kSorted, FirstKeys, NextKeys, PtrT, AggT>(
            q, safe_end, end, chk_u8, forbid_views, refs, std::make_index_sequence<N>{});
    }
}

template <typename Codec, typename PtrT, typename AggT>
[[nodiscard]] FLEXSER_AINLINE bool try_decode_struct_reg(
    PtrT& __restrict q, const PtrT safe_end, const PtrT end,
    bool chk_u8, bool forbid_views, AggT& obj) {
    constexpr size_t N = reflect::field_count_v<AggT>;
    return Codec::template try_open_struct_reg<N>(q, safe_end, end) &&
           try_decode_struct_fields_reg<Codec>(q, safe_end, end, chk_u8, forbid_views, obj) &&
           Codec::template try_close_struct_reg<N>(q, end);
}

template <typename ObjScopeT>
consteval bool can_decode_struct_scope() noexcept {
    if constexpr (!ObjScopeT::kIsStructScope) return false;
    else if constexpr (ObjScopeT::kIsMergeScope) return false;
    else return can_decode_struct<typename ObjScopeT::struct_type>();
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
        if constexpr (requires { Codec::kSafeFieldMargin; })
            return (p < safe_end && static_cast<size_t>(safe_end - p) >= Codec::kSafeFieldMargin) ? (safe_end - Codec::kSafeFieldMargin) : p;
        else return safe_end;
    }();
    size_t idx_local = arr.idx, seq_sz = arr.seq.size();
    auto* seq_data = arr.seq.data();
    uint32_t misses = 0u;
    for (; inout_i < max_elems && p < field_safe && misses <= kMaxSpeculationMisses && ready_at(p); ++inout_i) {
        PtrT q = p;
        const bool reused = (idx_local < seq_sz);
        if (!reused) { arr.seq.emplace_back(); seq_sz = arr.seq.size(); seq_data = arr.seq.data(); }
        if (!try_decode_struct_reg<Codec>(q, field_safe, end, chk_u8, arr.forbid_views, seq_data[idx_local])) [[unlikely]] {
            if (!reused) { arr.seq.pop_back(); seq_sz = arr.seq.size(); seq_data = arr.seq.data(); }
            ++misses;
            break;
        }
        ++idx_local;
        const SeqSpecStep step = after_elem(q);
        if (step == SeqSpecStep::Fallback) [[unlikely]] {
            if (reused) seq_data[idx_local - 1u] = typename ArrScopeT::elem_type{};
            else arr.seq.pop_back();
            --idx_local;
            break;
        }
        p = q;
        if (step == SeqSpecStep::Done) { ++inout_i; arr.idx = idx_local; p_in = p; return true; }
    }
    arr.idx = idx_local;
    p_in = p;
    return false;
}

} // namespace fast

namespace detail {

template <size_t Len>
FLEXSER_AINLINE void copy_framed_literal(char*& __restrict p, const char* lit) noexcept {
    if constexpr (Len == 0u) return;
    else if constexpr (Len <= 8u) std::memcpy(p, lit, 8u);
    else if constexpr (Len <= 16u) { std::memcpy(p, lit, 8u); std::memcpy(p + Len - 8u, lit + Len - 8u, 8u); }
    else std::memcpy(p, lit, Len);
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
    if constexpr (!reflect::ReflectableAggregate<StructT> || !emitter_has_fast_batch<Emitter>()) return false;
    else {
        constexpr size_t N = reflect::field_count_v<StructT>;
        if constexpr (N == 0u || N > 24u || !core::PreFormattedKeys<StructT, Emitter::kWriteKeySpec>::kAllBounded) return false;
        using Tup = typename reflect::CompileTimeKeyMap<StructT>::TupleT;
        return []<size_t... Is>(std::index_sequence<Is...>) consteval {
            return (is_fast_batch_field_for<Emitter, std::tuple_element_t<Is, Tup>>() && ...);
        }(std::make_index_sequence<N>{});
    }
}

template <typename Emitter, typename F>
consteval bool is_fast_batch_field_for() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<const F&>()))>;
    if constexpr (std::same_as<Clean, bool> || std::is_integral_v<Clean> || std::is_floating_point_v<Clean> ||
                  std::is_convertible_v<Clean, std::string_view> ||
                  reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return true;
    else if constexpr (reflect::ReflectableAggregate<Clean>) return is_fast_batch_struct<Emitter, Clean>();
    else return false;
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
            return Keys::kTotalLiteralBytes + 16u + (compute_fast_max_bytes<Emitter>(std::get<Is>(refs)) + ...);
        }(std::make_index_sequence<N>{});
    } else return Emitter::fast_field_max_bytes(uf);
}

template <typename Emitter, typename F>
FLEXSER_AINLINE void write_fast_field_unchecked(
    flexser::detail::ByteSink& sink, char*& __restrict p, const F& raw_f, size_t remaining_bound) {
    const auto& uf = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(uf)>;
    if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        using Keys = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>;
        constexpr auto kPerm = sorted_field_perm<Clean, Emitter::kSortObjectKeys>();
        const auto refs = reflect::detail::tie_fields<N>(uf);
        Emitter::write_begin_object_unchecked(p, N);
        [&]<size_t... Ks>(std::index_sequence<Ks...>) __attribute__((always_inline)) {
            auto emit_one = [&]<size_t K>() __attribute__((always_inline)) {
                constexpr size_t I = kPerm[K];
                constexpr auto& ent = Keys::kEntries[I];
                if constexpr (K == 0u && Emitter::kSkipLeadingCommaOnFirstKey)
                    copy_framed_literal<ent.len - 1u>(p, ent.bytes.data() + 1);
                else
                    copy_framed_literal<ent.len>(p, ent.bytes.data());
                write_fast_field_unchecked<Emitter>(sink, p, std::get<I>(refs), remaining_bound);
            };
            (emit_one.template operator()<Ks>(), ...);
        }(std::make_index_sequence<N>{});
        Emitter::write_end_object_unchecked(p);
    } else Emitter::write_fast_scalar_unchecked(sink, p, uf, remaining_bound);
}

FLEXSER_AINLINE void copy_tape_slice_fast(
    char*& __restrict dst, const char* __restrict src, size_t n, const char* in_safe_end) noexcept {
    if (n <= 16u && src <= in_safe_end) [[likely]] { std::memcpy(dst, src, 16u); dst += n; return; }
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
    if (total <= 1u) { sink.put_raw("null", 4u); return; }
    const TapeNode* __restrict const nodes = tv.raw_nodes();
    const char* __restrict const in_base = tv.input_base();
    const char* __restrict const in_end = tv.input_end();
    const char* __restrict const in_safe_end = (in_end - in_base >= 16) ? (in_end - 16) : in_base;
    const char* __restrict const arena_base = tv.arena_base();

    sink.ensure(doc.raw_input().size() + 64u);
    char* p = sink.raw_cursor();
    char* __restrict pend = sink.raw_end();

    struct DomWriteFrame { uint32_t end_idx; char closer; };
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
    const size_t in_len = static_cast<size_t>(in_end - in_base);
    auto emit_quoted_span = [&](uint32_t off, uint32_t len, bool in_arena, bool with_colon) __attribute__((always_inline)) {
        if (len == 0u) {
            p[0] = '"'; p[1] = '"';
            if (with_colon) { p[2] = ':'; p += 3; } else p += 2;
            return;
        }
        if (!in_arena && off > 0u && static_cast<size_t>(off) + len < in_len) [[likely]] {
            ensure_room(len + 8u);
            const char* qsrc = in_base + off - 1u;
            if (qsrc[0] == '"' && qsrc[len + 1u] == '"') [[likely]] {
                if (with_colon && qsrc + len + 2u < in_end && qsrc[len + 2u] == ':') [[likely]] {
                    copy_tape_slice_fast(p, qsrc, len + 3u, in_safe_end);
                } else {
                    copy_tape_slice_fast(p, qsrc, len + 2u, in_safe_end);
                    if (with_colon) *p++ = ':';
                }
                return;
            }
        }
        sink.set_raw_cursor(p);
        sink.put_double_quoted(std::string_view((in_arena ? arena_base : in_base) + off, len));
        if (with_colon) sink.put_char(':');
        p = sink.raw_cursor();
        pend = sink.raw_end();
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
        if (!first_in_container && frame.closer != '\0') *p++ = ',';
        if (frame.closer == '}') emit_quoted_span(n.key_or_len, tv.key_len(idx, n), n.has_key_in_arena(), true);

        switch (n.kind()) {
            case NodeKind::Object:
            case NodeKind::Array: {
                const bool is_obj = (n.kind() == NodeKind::Object);
                const char opn = is_obj ? '{' : '[', cls = is_obj ? '}' : ']';
                if (n.val_or_end == idx + 1u) { p[0] = opn; p[1] = cls; p += 2; first_in_container = false; }
                else { *p++ = opn; stack.push_unchecked_within_cap(frame); frame = {n.val_or_end, cls}; first_in_container = true; }
                break;
            }
            case NodeKind::String:
                emit_quoted_span(n.val_or_end, tv.val_len(idx, n), n.has_val_in_arena(), false);
                first_in_container = false;
                break;
            case NodeKind::Int:
            case NodeKind::Float: {
                const uint32_t vlen = tv.val_len(idx, n);
                ensure_room(vlen + 8u);
                if (!n.has_val_in_arena()) [[likely]] copy_tape_slice_fast(p, in_base + n.val_or_end, vlen, in_safe_end);
                else { std::memcpy(p, arena_base + n.val_or_end, vlen); p += vlen; }
                first_in_container = false;
                break;
            }
            case NodeKind::Bool:
                if (n.bool_val()) { std::memcpy(p, "true", 4u); p += 4; }
                else { std::memcpy(p, "false", 5u); p += 5; }
                first_in_container = false;
                break;
            default:
                std::memcpy(p, "null", 4u);
                p += 4;
                first_in_container = false;
                break;
        }
    }
    while (frame.closer != '\0') { ensure_room(16u); *p++ = frame.closer; frame = stack.pop(); }
    sink.set_raw_cursor(p);
}

} // namespace detail

template <typename Emitter, typename T>
void emit_reflected(flexser::detail::ByteSink& sink, const T& raw_val) {
    const auto& val = serde::detail::unwrap_all(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;

    if constexpr (reflect::is_optional_v<Clean>) {
        if (val.has_value()) emit_reflected<Emitter>(sink, *val);
        else Emitter::emit_null(sink);
    } else if constexpr (std::same_as<Clean, bool>) {
        Emitter::emit_bool(sink, val);
    } else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
        Emitter::emit_bytes(sink, std::span<const std::byte>(reinterpret_cast<const std::byte*>(val.data()), val.size()));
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
        const size_t n = val.size();
        Emitter::begin_array(sink, n);
        if constexpr (detail::emitter_has_fast_batch<Emitter>() && std::is_arithmetic_v<ElemClean>) {
            if (n > 0u) {
                sink.ensure(n * 42u + 8u);
                char* p = sink.raw_cursor();
                size_t idx = 0;
                for (const auto& item : val) {
                    if (idx++ > 0u) Emitter::write_elem_sep_unchecked(p);
                    Emitter::write_fast_scalar_unchecked(sink, p, serde::detail::unwrap_all(item), 0u);
                }
                sink.set_raw_cursor(p);
            }
        } else if constexpr (detail::is_fast_batch_struct<Emitter, ElemClean>()) {
            if (n > 0u) {
                char* p = sink.raw_cursor();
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
        } else {
            size_t idx = 0;
            for (const auto& item : val) { Emitter::before_element(sink, idx++); emit_reflected<Emitter>(sink, item); }
        }
        Emitter::end_array(sink);
    } else if constexpr (reflect::StringMapLike<Clean>) {
        Emitter::begin_object(sink, val.size());
        if constexpr (Emitter::kSortObjectKeys) {
            using Pair = std::pair<std::string_view, const typename Clean::mapped_type*>;
            std::vector<Pair> sorted;
            sorted.reserve(val.size());
            for (const auto& [k, v] : val) sorted.emplace_back(std::string_view(k), &v);
            std::sort(sorted.begin(), sorted.end(), [](const Pair& a, const Pair& b) { return a.first < b.first; });
            for (size_t i = 0; i < sorted.size(); ++i) { Emitter::emit_key(sink, sorted[i].first, i); emit_reflected<Emitter>(sink, *sorted[i].second); }
        } else {
            size_t idx = 0;
            for (const auto& [k, v] : val) { Emitter::emit_key(sink, std::string_view(k), idx++); emit_reflected<Emitter>(sink, v); }
        }
        Emitter::end_object(sink);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        if constexpr (detail::is_fast_batch_struct<Emitter, Clean>()) {
            const size_t bound = detail::compute_fast_max_bytes<Emitter>(val);
            sink.ensure(bound);
            char* p = sink.raw_cursor();
            detail::write_fast_field_unchecked<Emitter>(sink, p, val, bound);
            sink.set_raw_cursor(p);
        } else {
            size_t active_fields = 0;
            if constexpr (Emitter::kNeedsExactContainerCount) {
                reflect::for_each_field(val, [&](std::string_view, const auto& f, auto) {
                    const auto& uf = serde::detail::unwrap_all(f);
                    if constexpr (reflect::is_optional_v<std::remove_cvref_t<decltype(uf)>>) {
                        if (uf.has_value() || !Emitter::kOmitNullOptionalFields) ++active_fields;
                    } else ++active_fields;
                });
            }
            Emitter::begin_object(sink, active_fields);
            if constexpr (N > 0u) {
                constexpr auto kPerm = sorted_field_perm<Clean, Emitter::kSortObjectKeys>();
                const auto refs = reflect::detail::tie_fields<N>(val);
                constexpr auto& names = reflect::field_names_v<Clean>;
                size_t emitted = 0;
                [&]<size_t... Ks>(std::index_sequence<Ks...>) {
                    auto emit_k = [&]<size_t K>() {
                        constexpr size_t I = kPerm[K];
                        const auto& uf = serde::detail::unwrap_all(std::get<I>(refs));
                        if constexpr (reflect::is_optional_v<std::remove_cvref_t<decltype(uf)>>) {
                            if (!uf.has_value() && Emitter::kOmitNullOptionalFields) return;
                        }
                        if constexpr (requires { Emitter::kWriteKeySpec; }) {
                            constexpr auto& ent = core::PreFormattedKeys<Clean, Emitter::kWriteKeySpec>::kEntries[I];
                            if constexpr (ent.len > 0u) {
                                if constexpr (Emitter::kSkipLeadingCommaOnFirstKey)
                                    sink.put_raw(ent.bytes.data() + (emitted == 0u ? 1 : 0), ent.len - (emitted == 0u ? 1u : 0u));
                                else
                                    sink.put_raw(ent.bytes.data(), ent.len);
                                ++emitted;
                                emit_reflected<Emitter>(sink, uf);
                                return;
                            }
                        }
                        Emitter::emit_key(sink, names[I], emitted++);
                        emit_reflected<Emitter>(sink, uf);
                    };
                    (emit_k.template operator()<Ks>(), ...);
                }(std::make_index_sequence<N>{});
            }
            Emitter::end_object(sink);
        }
    }
}

template <typename Emitter>
void emit_dom_node(flexser::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) { Emitter::emit_null(sink); return; }
    constexpr bool kRawNum = []() consteval {
        if constexpr (requires { Emitter::kPreservesDecimalText; }) return Emitter::kPreservesDecimalText;
        else return false;
    }();
    switch (n.kind()) {
        case NodeKind::Bytes: Emitter::emit_bytes(sink, n.as_bytes()); break;
        case NodeKind::Bool:  Emitter::emit_bool(sink, n.as<bool>()); break;
        case NodeKind::Int:
            if constexpr (kRawNum) { if (n.format() == Format::Json) { sink.put_sv(n.text()); break; } }
            if (const auto iv = n.try_as<int64_t>()) Emitter::emit_i64(sink, *iv);
            else if (const auto uv = n.try_as<uint64_t>()) Emitter::emit_u64(sink, *uv);
            else Emitter::emit_null(sink);
            break;
        case NodeKind::Float:
            if constexpr (kRawNum) { if (n.format() == Format::Json) { sink.put_sv(n.text()); break; } }
            if (const auto dv = n.try_as<double>()) Emitter::emit_f64(sink, *dv);
            else Emitter::emit_null(sink);
            break;
        case NodeKind::Array: {
            Emitter::begin_array(sink, n.size());
            size_t idx = 0;
            for (Node c = n.first_child(); c; c = c.next_sibling()) { Emitter::before_element(sink, idx++); emit_dom_node<Emitter>(sink, c); }
            Emitter::end_array(sink);
            break;
        }
        case NodeKind::Object:
        case NodeKind::Element: {
            if constexpr (Emitter::kSortObjectKeys) {
                std::vector<Node> kids;
                for (Node c = n.first_child(); c; c = c.next_sibling())
                    if (!n.is_element() || !c.name().empty()) kids.push_back(c);
                std::sort(kids.begin(), kids.end(), [](Node a, Node b) { return a.name() < b.name(); });
                Emitter::begin_object(sink, kids.size());
                for (size_t i = 0; i < kids.size(); ++i) { Emitter::emit_key(sink, kids[i].name(), i); emit_dom_node<Emitter>(sink, kids[i]); }
            } else {
                size_t cnt = 0, idx = 0;
                if (n.has_attrs()) for (Attribute a : n.attributes()) { (void)a; ++cnt; }
                for (Node c = n.first_child(); c; c = c.next_sibling()) if (!n.is_element() || !c.name().empty()) ++cnt;
                Emitter::begin_object(sink, cnt);
                if (n.has_attrs()) for (Attribute a : n.attributes()) { Emitter::emit_key(sink, a.name(), idx++); Emitter::emit_string(sink, a.value()); }
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (n.is_element() && c.name().empty()) continue;
                    Emitter::emit_key(sink, c.name(), idx++);
                    emit_dom_node<Emitter>(sink, c);
                }
            }
            Emitter::end_object(sink);
            break;
        }
        default: Emitter::emit_string(sink, n.text()); break;
    }
}

template <typename Emitter>
inline void write_dom_with(flexser::detail::ByteSink& sink, const Document& doc) {
    if constexpr (requires { Emitter::kLinearBraceDomWrite; }) {
        if constexpr (Emitter::kLinearBraceDomWrite) {
            const core::TapeView tv{doc};
            if ((tv.format() == Format::Json || tv.format() == Format::Hjson) && !tv.has_overflows()) [[likely]] {
                detail::write_brace_tape_linear(sink, doc);
                return;
            }
        }
    }
    emit_dom_node<Emitter>(sink, doc.root());
}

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
        if constexpr (DialectT::kStripUtf8Bom) bom = flexser::detail::strip_utf8_bom(input);
    }
    const size_t init_nodes = (input.size() / 8u) + 32u;
    TapeBuilder tb(doc, DialectT::kFormat, input.data(), input.size(), init_nodes);
    TapeSinkState batch(tb, input.data(), input.size(), init_nodes);
    TapeValueSink sink(batch, 0u);
    if constexpr (requires { DialectT::parse_root_no_bom(input, bom, sink, err, std::forward<Opts>(opts)...); }) {
        if (!DialectT::parse_root_no_bom(input, bom, sink, err, std::forward<Opts>(opts)...)) return err;
    } else if (!DialectT::parse_root(input, sink, err, std::forward<Opts>(opts)...)) return err;
    batch.emit.finish();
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

template <typename SrcDialect, typename DstEmitter>
[[nodiscard]] Result<std::string> transcode(std::string_view input) {
    Document doc;
    if (auto r = parse_dom_into<SrcDialect>(doc, input); !r) return r.error();
    flexser::detail::ByteSink sink(input.size() + 64u);
    write_dom_with<DstEmitter>(sink, doc);
    return sink.to_string();
}

} // namespace flexser::dialect
