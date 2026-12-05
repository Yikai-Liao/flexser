// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dialect.hpp — Lexy-Inspired Deterministic Dialect & Scoped Sink Engine
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions: Target memory topology (16B flat `Document` Tape,
//     `CoreStagingTree` path-merging graph, zero-Tape `DirectSink<T>` C++20
//     struct reflection, zero-allocation `ValidateSink`, or L1 streaming
//     `TranscodeSink<Emitter>`) and string/bytes ownership (`ViewLifetime`).
//   - Caller/Dialect obligations: Dialects parse deterministically without
//     implicit backtracking, tag borrowed vs scratch-unescaped tokens via
//     `StringOrigin`, and supply an `O(1)` or structural `skip_fn` when
//     `ObjectSink::on_key` reports an unmapped struct key.
//   - Failure semantics: Every step returns `ErrorCode` (`Ok == 0`) and writes
//     exact byte offset + diagnostic message to `Error&` on the first failure.
// ============================================================================

#include "arena.hpp"
#include "byte_sink.hpp"
#include "document.hpp"
#include "macros.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "result.hpp"
#include "serde.hpp"
#include "simd_scan.hpp"

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace velori {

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

enum class StringOrigin : uint8_t {
    InputBorrowed = 0,
    ScratchUnescaped = 1,
};

struct StringToken {
    std::string_view bytes{};
    StringOrigin origin = StringOrigin::InputBorrowed;
    size_t offset = 0;
};

struct BytesToken {
    std::span<const std::byte> bytes{};
    StringOrigin origin = StringOrigin::InputBorrowed;
    size_t offset = 0;
};

// ============================================================================
// 1. Multi-Encoding Input Cursors (`ByteCursor` & `TextCursor`)
// ============================================================================

class ByteCursor {
public:
    constexpr ByteCursor(const void* data, size_t len, uint32_t max_depth = 512) noexcept
        : base_(static_cast<const uint8_t*>(data)),
          cur_(static_cast<const uint8_t*>(data)),
          end_(static_cast<const uint8_t*>(data) + len),
          depth_rem_(max_depth) {}

    explicit constexpr ByteCursor(std::string_view sv, uint32_t max_depth = 512) noexcept
        : ByteCursor(sv.data(), sv.size(), max_depth) {}

    explicit constexpr ByteCursor(std::span<const std::byte> sp, uint32_t max_depth = 512) noexcept
        : ByteCursor(sp.data(), sp.size(), max_depth) {}

    [[nodiscard]] VELORI_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] VELORI_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] VELORI_AINLINE size_t offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] VELORI_AINLINE const uint8_t* raw_ptr() const noexcept { return cur_; }
    [[nodiscard]] VELORI_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(base_), static_cast<size_t>(end_ - base_));
    }

    [[nodiscard]] VELORI_AINLINE bool enter_depth(Error& err) noexcept {
        if (depth_rem_ == 0u) [[unlikely]] {
            err = Error{ErrorCode::DepthLimitExceeded, offset(), "binary nesting exceeds max_depth"};
            return false;
        }
        --depth_rem_;
        return true;
    }
    VELORI_AINLINE void leave_depth() noexcept { ++depth_rem_; }

    [[nodiscard]] VELORI_AINLINE bool fail(Error& err, ErrorCode code, const char* msg) const noexcept {
        err = Error{code, offset(), msg};
        return false;
    }

    [[nodiscard]] VELORI_AINLINE bool read_u8(uint8_t& out, Error& err) noexcept {
        if (cur_ >= end_) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading tag/u8");
        out = *cur_++;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool read_be16(uint16_t& out, Error& err) noexcept {
        if (remaining() < 2u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be16");
        uint16_t raw = 0;
        std::memcpy(&raw, cur_, 2u);
        cur_ += 2;
        out = (std::endian::native == std::endian::little) ? velori::detail::bswap16(raw) : raw;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool read_be32(uint32_t& out, Error& err) noexcept {
        if (remaining() < 4u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be32");
        uint32_t raw = 0;
        std::memcpy(&raw, cur_, 4u);
        cur_ += 4;
        out = (std::endian::native == std::endian::little) ? velori::detail::bswap32(raw) : raw;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool read_be64(uint64_t& out, Error& err) noexcept {
        if (remaining() < 8u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be64");
        uint64_t raw = 0;
        std::memcpy(&raw, cur_, 8u);
        cur_ += 8;
        out = (std::endian::native == std::endian::little) ? velori::detail::bswap64(raw) : raw;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool slice_str(size_t n, StringToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed string");
        const size_t off = offset();
        out = StringToken{std::string_view(reinterpret_cast<const char*>(cur_), n), StringOrigin::InputBorrowed, off};
        cur_ += n;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool slice_bytes(size_t n, BytesToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed binary payload");
        const size_t off = offset();
        out = BytesToken{std::span<const std::byte>(reinterpret_cast<const std::byte*>(cur_), n),
                         StringOrigin::InputBorrowed, off};
        cur_ += n;
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool advance(size_t n, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated binary payload during skip");
        cur_ += n;
        return true;
    }

private:
    const uint8_t* base_ = nullptr;
    const uint8_t* cur_ = nullptr;
    const uint8_t* end_ = nullptr;
    uint32_t depth_rem_ = 512;
};

class TextCursor {
public:
    constexpr explicit TextCursor(std::string_view input, uint32_t max_depth = 512) noexcept
        : base_(input.data()), cur_(input.data()), end_(input.data() + input.size()), depth_rem_(max_depth) {}

    [[nodiscard]] VELORI_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] VELORI_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] VELORI_AINLINE size_t offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] VELORI_AINLINE char peek() const noexcept { return cur_ < end_ ? *cur_ : '\0'; }
    [[nodiscard]] VELORI_AINLINE const char* ptr() const noexcept { return cur_; }
    [[nodiscard]] VELORI_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(base_, static_cast<size_t>(end_ - base_));
    }

    VELORI_AINLINE void advance(size_t n = 1u) noexcept { cur_ += n; }

    [[nodiscard]] VELORI_AINLINE bool consume_if(char c) noexcept {
        if (cur_ < end_ && *cur_ == c) { ++cur_; return true; }
        return false;
    }

    [[nodiscard]] VELORI_AINLINE bool enter_depth(Error& err) noexcept {
        if (depth_rem_ == 0u) [[unlikely]] {
            err = Error{ErrorCode::DepthLimitExceeded, offset(), "nesting exceeds max_depth"};
            return false;
        }
        --depth_rem_;
        return true;
    }
    VELORI_AINLINE void leave_depth() noexcept { ++depth_rem_; }

    [[nodiscard]] VELORI_AINLINE bool fail(Error& err, ErrorCode code, const char* msg) const noexcept {
        err = Error{code, offset(), msg};
        return false;
    }

    VELORI_AINLINE void skip_ascii_ws() noexcept {
        while (cur_ < end_ && static_cast<uint8_t>(*cur_) <= 0x20u) ++cur_;
    }

    // `dsl::scan` SIMD escape-hatch: 64B Highway delimiter jump
    [[nodiscard]] VELORI_AINLINE size_t find_delim(char target) const noexcept {
        return simd::find_byte(cur_, remaining(), target);
    }

    // Strict canonical integer terminated by `EndChar` (e.g., Bencode `i<int>e`: rejects `-0` and `03`)
    template <char EndChar>
    [[nodiscard]] VELORI_AINLINE bool scan_canonical_int_until(int64_t& out, Error& err) noexcept {
        if (eof()) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in integer");
        const size_t start_off = offset();
        bool neg = false;
        if (*cur_ == '-') {
            neg = true;
            ++cur_;
            if (eof()) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated negative integer");
            if (*cur_ == '0') [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "negative zero is forbidden"};
                return false;
            }
        }
        if (static_cast<uint8_t>(*cur_ - '0') > 9u) [[unlikely]] {
            return fail(err, ErrorCode::InvalidNumber, "expected digit in integer");
        }
        if (*cur_ == '0') {
            ++cur_;
            if (!consume_if(EndChar)) [[unlikely]] {
                err = Error{eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidNumber,
                            start_off, "leading zero or missing integer terminator"};
                return false;
            }
            out = 0;
            return true;
        }
        uint64_t acc = 0;
        constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        constexpr uint64_t kMaxNeg = kMaxPos + 1ULL;
        const uint64_t lim = neg ? kMaxNeg : kMaxPos;
        while (cur_ < end_ && static_cast<uint8_t>(*cur_ - '0') <= 9u) {
            const uint8_t d = static_cast<uint8_t>(*cur_ - '0');
            if (acc > (lim - d) / 10ULL) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "integer overflow"};
                return false;
            }
            acc = acc * 10ULL + d;
            ++cur_;
        }
        if (!consume_if(EndChar)) [[unlikely]] {
            return fail(err, eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        "missing integer terminator");
        }
        out = neg ? ((acc == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(acc))
                  : static_cast<int64_t>(acc);
        return true;
    }

    // Strict `<len>:<raw bytes>` netstring/Bencode string slicer (`0:..`, rejects `03:..`)
    [[nodiscard]] VELORI_AINLINE bool scan_netstring(StringToken& out, Error& err) noexcept {
        if (eof()) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading length prefix");
        const size_t start_off = offset();
        if (static_cast<uint8_t>(*cur_ - '0') > 9u) [[unlikely]] {
            return fail(err, ErrorCode::InvalidSyntax, "expected string length prefix");
        }
        size_t len = 0;
        if (*cur_ == '0') {
            ++cur_;
        } else {
            while (cur_ < end_ && static_cast<uint8_t>(*cur_ - '0') <= 9u) {
                const uint8_t d = static_cast<uint8_t>(*cur_ - '0');
                if (len > (remaining() / 10u) + 16u) [[unlikely]] {
                    err = Error{ErrorCode::UnexpectedEof, start_off, "string length exceeds input"};
                    return false;
                }
                len = len * 10u + d;
                ++cur_;
            }
        }
        if (!consume_if(':')) [[unlikely]] {
            err = Error{eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        start_off, "expected ':' after string length"};
            return false;
        }
        if (remaining() < len) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, offset(), "truncated length-prefixed string"};
            return false;
        }
        const size_t payload_off = offset();
        out = StringToken{std::string_view(cur_, len), StringOrigin::InputBorrowed, payload_off};
        cur_ += len;
        return true;
    }

private:
    const char* base_ = nullptr;
    const char* cur_ = nullptr;
    const char* end_ = nullptr;
    uint32_t depth_rem_ = 512;
};

// ============================================================================
// 2. Polymorphic Sink Implementations Over One Dialect Grammar
// ============================================================================

// Sink A: Zero-Allocation Validator (`ValidateSink`)
struct ValidateSink {
    using target_type = void;
    struct ArrayScope {
        template <typename ElemFn>
        [[nodiscard]] VELORI_AINLINE bool next_element(ElemFn&& fn, Error& err) noexcept {
            ValidateSink elem{};
            return fn(elem, err);
        }
    };

    struct ObjectScope {
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] VELORI_AINLINE bool on_key(
            const StringToken&, ValueFn&& parse_val, SkipFn&&, Error& err) noexcept {
            ValidateSink field{};
            return parse_val(field, err);
        }
    };

    [[nodiscard]] constexpr bool on_null(size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bool(bool, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_i64(int64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_u64(uint64_t, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_f64(double, size_t, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_string(const StringToken&, Error&) noexcept { return true; }
    [[nodiscard]] constexpr bool on_bytes(const BytesToken&, Error&) noexcept { return true; }

    template <typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_array(size_t /*size_hint*/, size_t, BodyFn&& body, Error& err) noexcept {
        ArrayScope scope{};
        return body(scope, err);
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_object(size_t /*size_hint*/, size_t, BodyFn&& body, Error& err) noexcept {
        ObjectScope scope{};
        return body(scope, err);
    }
};

// Sink B: 16-Byte Flat `Document` Tape Builder (`TapeValueSink`)
class TapeValueSink {
public:
    using target_type = void;
    TapeValueSink(TapeBuilder& tb, const char* input_base, size_t input_len,
                  uint32_t parent_idx, uint32_t key_off = 0, uint32_t key_len = 0, bool key_arena = false) noexcept
        : tb_(tb), in_base_(input_base), in_len_(input_len),
          parent_(parent_idx), koff_(key_off), klen_(key_len), karena_(key_arena) {}

    struct ArrayScope {
        TapeBuilder& tb;
        const char* in_base;
        size_t in_len;
        uint32_t arr_idx;

        template <typename ElemFn>
        [[nodiscard]] VELORI_AINLINE bool next_element(ElemFn&& fn, Error& err) {
            TapeValueSink elem(tb, in_base, in_len, arr_idx);
            return fn(elem, err);
        }
    };

    struct ObjectScope {
        TapeBuilder& tb;
        const char* in_base;
        size_t in_len;
        uint32_t obj_idx;

        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] VELORI_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&&, Error& err) {
            uint32_t koff = 0;
            bool karena = false;
            resolve_span(tb.arena(), in_base, in_len, key.bytes, key.origin, koff, karena);
            TapeValueSink field(tb, in_base, in_len, obj_idx, koff,
                                static_cast<uint32_t>(key.bytes.size()), karena);
            return parse_val(field, err);
        }
    };

    [[nodiscard]] VELORI_AINLINE bool on_null(size_t, Error&) {
        tb_.emit_leaf(NodeKind::Null, parent_, koff_, klen_, karena_, 0u, 0u, false, false);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_bool(bool v, size_t, Error&) {
        const std::string_view lit = v ? "true" : "false";
        const uint32_t aoff = tb_.arena().append(lit);
        tb_.emit_leaf(NodeKind::Bool, parent_, koff_, klen_, karena_,
                      aoff, static_cast<uint32_t>(lit.size()), true, v);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_i64(int64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = tb_.arena().alloc_raw(24u, aoff);
        char* end = num::write_i64_radix100(dst, v);
        const auto len = static_cast<uint32_t>(end - dst);
        tb_.arena().commit_used(aoff, len);
        tb_.emit_leaf(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_u64(uint64_t v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = tb_.arena().alloc_raw(24u, aoff);
        char* end = num::write_u64_radix100(dst, v);
        const auto len = static_cast<uint32_t>(end - dst);
        tb_.arena().commit_used(aoff, len);
        tb_.emit_leaf(NodeKind::Int, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_f64(double v, size_t, Error&) {
        uint32_t aoff = 0;
        char* dst = tb_.arena().alloc_raw(40u, aoff);
        char* end = num::format_f64_into<num::FloatStyle::Shortest, num::NonFiniteStyle::LowerInfNan>(dst, dst + 40, v);
        const auto len = static_cast<uint32_t>(end - dst);
        tb_.arena().commit_used(aoff, len);
        tb_.emit_leaf(NodeKind::Float, parent_, koff_, klen_, karena_, aoff, len, true, false);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_string(const StringToken& tok, Error&) {
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(tb_.arena(), in_base_, in_len_, tok.bytes, tok.origin, voff, varena);
        tb_.emit_leaf(NodeKind::String, parent_, koff_, klen_, karena_,
                      voff, static_cast<uint32_t>(tok.bytes.size()), varena, false);
        return true;
    }

    [[nodiscard]] VELORI_AINLINE bool on_bytes(const BytesToken& tok, Error&) {
        const std::string_view sv(reinterpret_cast<const char*>(tok.bytes.data()), tok.bytes.size());
        uint32_t voff = 0;
        bool varena = false;
        resolve_span(tb_.arena(), in_base_, in_len_, sv, tok.origin, voff, varena);
        tb_.emit_leaf(NodeKind::String, parent_, koff_, klen_, karena_,
                      voff, static_cast<uint32_t>(sv.size()), varena, false);
        return true;
    }

    template <typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_array(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = tb_.open_container(NodeKind::Array, parent_, koff_, klen_, karena_);
        ArrayScope scope{tb_, in_base_, in_len_, idx};
        if (!body(scope, err)) return false;
        tb_.close_container(idx);
        return true;
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_object(size_t, size_t, BodyFn&& body, Error& err) {
        const uint32_t idx = tb_.open_container(NodeKind::Object, parent_, koff_, klen_, karena_);
        ObjectScope scope{tb_, in_base_, in_len_, idx};
        if (!body(scope, err)) return false;
        tb_.close_container(idx);
        return true;
    }

private:
    static VELORI_AINLINE void resolve_span(
        StringArena& arena, const char* in_base, size_t in_len,
        std::string_view bytes, StringOrigin origin, uint32_t& out_off, bool& out_arena) {
        if (bytes.empty()) {
            out_off = 0u;
            out_arena = false;
            return;
        }
        if (origin == StringOrigin::InputBorrowed && in_base != nullptr) {
            const auto b = reinterpret_cast<uintptr_t>(in_base);
            const auto p = reinterpret_cast<uintptr_t>(bytes.data());
            if (p >= b && (p - b) <= in_len && bytes.size() <= in_len - (p - b)) [[likely]] {
                out_off = static_cast<uint32_t>(p - b);
                out_arena = false;
                return;
            }
        }
        out_off = arena.append(bytes);
        out_arena = true;
    }

    TapeBuilder& tb_;
    const char* in_base_ = nullptr;
    size_t in_len_ = 0;
    uint32_t parent_ = 0;
    uint32_t koff_ = 0;
    uint32_t klen_ = 0;
    bool karena_ = false;
};

// Sink C: Zero-Tape Single-Pass Typed C++20 Reflection Sink (`DirectSink<T>`)
template <typename RawT>
class DirectSink {
    using UnwrappedRef = decltype(serde::detail::unwrap_all(std::declval<RawT&>()));
    using Clean = std::remove_cvref_t<UnwrappedRef>;

public:
    using target_type = Clean;

    constexpr DirectSink(RawT& target, bool forbid_views) noexcept
        : out_(serde::detail::unwrap_all(target)), forbid_views_(forbid_views) {}

    [[nodiscard]] VELORI_AINLINE bool on_null(size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            out_.reset();
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "unexpected null for non-optional field"};
            return false;
        }
    }

    [[nodiscard]] VELORI_AINLINE bool on_bool(bool v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_bool(v, off, err)) return false;
            out_ = std::move(inner);
            return true;
        } else if constexpr (std::same_as<Clean, bool>) {
            out_ = v;
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected boolean target"};
            return false;
        }
    }

    [[nodiscard]] VELORI_AINLINE bool on_i64(int64_t v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_i64(v, off, err)) return false;
            out_ = std::move(inner);
            return true;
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

    [[nodiscard]] VELORI_AINLINE bool on_u64(uint64_t v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_u64(v, off, err)) return false;
            out_ = std::move(inner);
            return true;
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

    [[nodiscard]] VELORI_AINLINE bool on_f64(double v, size_t off, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_f64(v, off, err)) return false;
            out_ = std::move(inner);
            return true;
        } else if constexpr (std::is_floating_point_v<Clean>) {
            out_ = static_cast<Clean>(v);
            return true;
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected floating-point target"};
            return false;
        }
    }

    [[nodiscard]] VELORI_AINLINE bool on_string(const StringToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_string(tok, err)) return false;
            out_ = std::move(inner);
            return true;
        } else if constexpr (std::same_as<Clean, std::string_view>) {
            if (!tok.bytes.empty() && (forbid_views_ || tok.origin != StringOrigin::InputBorrowed)) [[unlikely]] {
                err = Error{ErrorCode::UnbufferedEscapeInView, tok.offset,
                            "escaped or temporary string_view requires a retained Document"};
                return false;
            }
            out_ = tok.bytes.empty() ? std::string_view{} : tok.bytes;
            return true;
        } else if constexpr (std::same_as<Clean, std::string>) {
            out_.assign(tok.bytes.data(), tok.bytes.size());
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

    [[nodiscard]] VELORI_AINLINE bool on_bytes(const BytesToken& tok, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.on_bytes(tok, err)) return false;
            out_ = std::move(inner);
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

    template <typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_array(size_t size_hint, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            typename Clean::value_type inner{};
            DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
            if (!sub.enter_array(size_hint, off, std::forward<BodyFn>(body), err)) return false;
            out_ = std::move(inner);
            return true;
        } else if constexpr (reflect::SequenceContainerLike<Clean> && !reflect::is_byte_vector_v<Clean>) {
            out_.clear();
            if constexpr (requires { out_.reserve(size_t{}); }) {
                if (size_hint > 0u && size_hint <= 65536u) out_.reserve(size_hint);
            }
            SeqScope<Clean> scope{out_, forbid_views_};
            return body(scope, err);
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected sequence container target"};
            return false;
        }
    }

    template <bool Merge = false, typename BodyFn>
    [[nodiscard]] VELORI_AINLINE bool enter_object(size_t /*size_hint*/, size_t off, BodyFn&& body, Error& err) {
        if constexpr (reflect::is_optional_v<Clean>) {
            if constexpr (Merge) {
                if (!out_.has_value()) out_.emplace();
                DirectSink<typename Clean::value_type> sub(*out_, forbid_views_);
                return sub.template enter_object<true>(0u, off, std::forward<BodyFn>(body), err);
            } else {
                typename Clean::value_type inner{};
                DirectSink<typename Clean::value_type> sub(inner, forbid_views_);
                if (!sub.template enter_object<false>(0u, off, std::forward<BodyFn>(body), err)) return false;
                out_ = std::move(inner);
                return true;
            }
        } else if constexpr (reflect::StringMapLike<Clean>) {
            if constexpr (!Merge) out_.clear();
            MapScope<Clean, Merge> scope{out_, forbid_views_};
            return body(scope, err);
        } else if constexpr (reflect::ReflectableAggregate<Clean>) {
            constexpr size_t N = reflect::field_count_v<Clean>;
            if constexpr (!Merge && N > 0) {
                auto refs = reflect::detail::tie_fields<N>(out_);
                [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
                    auto clear_container = [](auto& f) __attribute__((always_inline)) {
                        auto& uf = serde::detail::unwrap_all(f);
                        using FT = std::remove_cvref_t<decltype(uf)>;
                        if constexpr ((reflect::SequenceContainerLike<FT> && !reflect::is_byte_vector_v<FT>) ||
                                      reflect::StringMapLike<FT>) {
                            uf.clear();
                        }
                    };
                    (clear_container(std::get<Is>(refs)), ...);
                }(std::make_index_sequence<N>{});
            }
            StructScope<Clean> scope{out_, forbid_views_};
            return body(scope, err);
        } else {
            err = Error{ErrorCode::TypeMismatch, off, "expected struct or map target for object"};
            return false;
        }
    }

    template <typename ElemFn>
    [[nodiscard]] VELORI_AINLINE bool append_element(size_t off, ElemFn&& fn, Error& err) {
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
    template <typename SeqT>
    struct SeqScope {
        SeqT& seq;
        bool forbid_views;
        template <typename ElemFn>
        [[nodiscard]] VELORI_AINLINE bool next_element(ElemFn&& fn, Error& e) {
            if constexpr (requires { seq.emplace_back(); seq.pop_back(); seq.back(); }) {
                seq.emplace_back();
                DirectSink<typename SeqT::value_type> elem_sink(seq.back(), forbid_views);
                if (!fn(elem_sink, e)) { seq.pop_back(); return false; }
                return true;
            } else {
                typename SeqT::value_type item{};
                DirectSink<typename SeqT::value_type> elem_sink(item, forbid_views);
                if (!fn(elem_sink, e)) return false;
                seq.push_back(std::move(item));
                return true;
            }
        }
    };

    template <typename MapT, bool Merge>
    struct MapScope {
        MapT& map;
        bool forbid_views;
        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] VELORI_AINLINE bool on_key(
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
                if constexpr (!Merge) {
                    if (!inserted) it->second = ValT{};
                }
                DirectSink<ValT> val_sink(it->second, forbid_views);
                return parse_val(val_sink, e);
            } else if constexpr (Merge) {
                auto& slot = map[kobj];
                DirectSink<ValT> val_sink(slot, forbid_views);
                return parse_val(val_sink, e);
            } else {
                ValT val{};
                DirectSink<ValT> val_sink(val, forbid_views);
                if (!parse_val(val_sink, e)) return false;
                map[kobj] = std::move(val);
                return true;
            }
        }
    };

    template <typename AggT>
    struct StructScope {
        using KeyMap = reflect::CompileTimeKeyMap<AggT>;
        AggT& obj;
        bool forbid_views;
        size_t expected_idx = 0;
        bool ordered = true;

        template <typename ValueFn, typename SkipFn>
        [[nodiscard]] VELORI_AINLINE bool on_key(
            const StringToken& key, ValueFn&& parse_val, SkipFn&& skip_val, Error& e) {
            int fidx = -1;
            if (ordered && expected_idx < KeyMap::kFields &&
                velori::detail::fast_eq(key.bytes, KeyMap::kNames[expected_idx])) [[likely]] {
                fidx = static_cast<int>(expected_idx++);
            } else {
                ordered = false;
                fidx = KeyMap::lookup(key.bytes, false);
            }
            if (fidx < 0) return skip_val(e);
            return reflect::dispatch_field(obj, fidx, [&](auto& fref, auto) {
                DirectSink<std::remove_reference_t<decltype(fref)>> fsink(fref, forbid_views);
                return parse_val(fsink, e);
            });
        }
    };

    Clean& out_;
    bool forbid_views_ = false;
};

// ============================================================================
// 3. Unified Reflection Serializer (`emit_reflected`) & Streaming Transcoder
// ============================================================================

template <typename Emitter, typename T>
void emit_reflected(velori::detail::ByteSink& sink, const T& raw_val) {
    const auto& val = serde::detail::unwrap_all(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;

    if constexpr (reflect::is_optional_v<Clean>) {
        if (val.has_value()) emit_reflected<Emitter>(sink, *val);
        else Emitter::emit_null(sink);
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
    } else if constexpr (reflect::SequenceContainerLike<Clean>) {
        Emitter::begin_array(sink, val.size());
        size_t idx = 0;
        for (const auto& item : val) {
            Emitter::before_element(sink, idx++);
            emit_reflected<Emitter>(sink, item);
        }
        Emitter::end_array(sink);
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
        size_t active_fields = 0;
        reflect::for_each_field(val, [&](std::string_view, const auto& f, auto) {
            const auto& uf = serde::detail::unwrap_all(f);
            using FC = std::remove_cvref_t<decltype(uf)>;
            if constexpr (reflect::is_optional_v<FC>) {
                if (uf.has_value() || !Emitter::kOmitNullOptionalFields) ++active_fields;
            } else {
                ++active_fields;
            }
        });

        Emitter::begin_object(sink, active_fields);
        if constexpr (Emitter::kSortObjectKeys && N > 1) {
            // Compile-time permutation sorting struct field names lexicographically (e.g. BEP-0003 Bencode!)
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
                    Emitter::emit_key(sink, names[I], emitted++);
                    emit_reflected<Emitter>(sink, uf);
                };
                (emit_k.template operator()<Ks>(), ...);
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

template <typename Emitter>
void emit_dom_node(velori::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) { Emitter::emit_null(sink); return; }
    switch (n.kind()) {
        case NodeKind::Bool:  Emitter::emit_bool(sink, n.as<bool>()); break;
        case NodeKind::Int:
            if (const auto iv = n.try_as<int64_t>()) Emitter::emit_i64(sink, *iv);
            else if (const auto uv = n.try_as<uint64_t>()) Emitter::emit_u64(sink, *uv);
            else Emitter::emit_string(sink, n.text());
            break;
        case NodeKind::Float:
            if (const auto dv = n.try_as<double>()) Emitter::emit_f64(sink, *dv);
            else Emitter::emit_string(sink, n.text());
            break;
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
                for (Node c = n.first_child(); c; c = c.next_sibling()) {
                    if (n.is_element() && c.name().empty()) continue;
                    ++cnt;
                }
                Emitter::begin_object(sink, cnt);
                size_t idx = 0;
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

// Generic Action Drivers Over Any `Dialect` (`validate`, `parse_dom`, `read_direct_into`)
template <typename DialectT>
[[nodiscard]] Result<void> validate(std::string_view input) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    ValidateSink sink{};
    if (!DialectT::parse_root(input, sink, err)) return err;
    return {};
}

template <typename DialectT>
[[nodiscard]] Result<void> parse_dom_into(Document& doc, std::string_view input) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    TapeBuilder tb(doc, DialectT::kFormat, input.data(), input.size(), (input.size() / 16u) + 16u);
    TapeValueSink sink(tb, input.data(), input.size(), 0u);
    if (!DialectT::parse_root(input, sink, err)) return err;
    tb.finish();
    return {};
}

template <typename DialectT, typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    DirectSink<T> sink(out, forbid_views);
    if (!DialectT::parse_root(input, sink, err)) return err;
    return {};
}

template <typename DialectT, typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<DialectT, T>(input, out, forbid_views);
    if (!r) return r.error();
    return out;
}


// Sink D: Zero-DOM Streaming L1 Transcoder (`TranscodeSink<Emitter>`)
template <typename Emitter>
class TranscodeSink {
    struct StreamArrScope {
        velori::detail::ByteSink& s;
        size_t& idx;
        template <typename ElemFn>
        bool next_element(ElemFn&& fn, Error& e) {
            Emitter::before_element(s, idx++);
            TranscodeSink<Emitter> sub(s);
            return fn(sub, e);
        }
    };
    struct BufArrScope {
        std::vector<std::string>& items;
        template <typename ElemFn>
        bool next_element(ElemFn&& fn, Error& e) {
            velori::detail::ByteSink item_sink(64u);
            TranscodeSink<Emitter> sub(item_sink);
            if (!fn(sub, e)) return false;
            items.push_back(item_sink.to_string());
            return true;
        }
    };
    struct BufObjScope {
        std::vector<std::pair<std::string, std::string>>& kvs;
        template <typename ValueFn, typename SkipFn>
        bool on_key(const StringToken& k, ValueFn&& parse_val, SkipFn&&, Error& e) {
            velori::detail::ByteSink vsink(64u);
            TranscodeSink<Emitter> sub(vsink);
            if (!parse_val(sub, e)) return false;
            kvs.emplace_back(std::string(k.bytes), vsink.to_string());
            return true;
        }
    };
    struct StreamObjScope {
        velori::detail::ByteSink& s;
        size_t& idx;
        template <typename ValueFn, typename SkipFn>
        bool on_key(const StringToken& k, ValueFn&& parse_val, SkipFn&&, Error& e) {
            Emitter::emit_key(s, k.bytes, idx++);
            TranscodeSink<Emitter> sub(s);
            return parse_val(sub, e);
        }
    };

public:
    using target_type = void;
    explicit constexpr TranscodeSink(velori::detail::ByteSink& out) noexcept : sink_(out) {}

    [[nodiscard]] VELORI_AINLINE bool on_null(size_t, Error&) { Emitter::emit_null(sink_); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_bool(bool v, size_t, Error&) { Emitter::emit_bool(sink_, v); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_i64(int64_t v, size_t, Error&) { Emitter::emit_i64(sink_, v); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_u64(uint64_t v, size_t, Error&) { Emitter::emit_u64(sink_, v); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_f64(double v, size_t, Error&) { Emitter::emit_f64(sink_, v); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_string(const StringToken& tok, Error&) { Emitter::emit_string(sink_, tok.bytes); return true; }
    [[nodiscard]] VELORI_AINLINE bool on_bytes(const BytesToken& tok, Error&) { Emitter::emit_bytes(sink_, tok.bytes); return true; }

    template <typename BodyFn>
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

private:
    velori::detail::ByteSink& sink_;
};

template <typename SrcDialect, typename DstEmitter>
[[nodiscard]] Result<std::string> transcode(std::string_view input) {
    Error err{};
    if (!TapeBuilder::check_input_size(input.size(), err)) return err;
    velori::detail::ByteSink out(input.size() + 64u);
    TranscodeSink<DstEmitter> sink(out);
    if (!SrcDialect::parse_root(input, sink, err)) return err;
    return out.to_string();
}

} // namespace dialect
} // namespace velori
