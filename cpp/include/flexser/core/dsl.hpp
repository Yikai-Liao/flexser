// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dsl.hpp — Composable Cursors & Policy-Parameterized Lexical Primitives
// ============================================================================

#include "escape.hpp"
#include "macros.hpp"
#include "numbers.hpp"
#include "result.hpp"
#include "simd_scan.hpp"
#include "struct_writer.hpp"
#include "tape.hpp"
#include "utf8_dfa.hpp"

#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::dsl {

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

struct NumberToken {
    std::string_view raw{};
    size_t offset = 0;
    NodeKind kind = NodeKind::Int;
};

[[nodiscard]] consteval std::array<uint8_t, 256> make_stop_lut(std::string_view extra = {}) noexcept {
    std::array<uint8_t, 256> t{};
    for (char c : {' ', '\t', '\n', '\r', ',', '}', ']'}) t[static_cast<uint8_t>(c)] = 1u;
    for (char c : extra) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}

inline constexpr std::array<uint8_t, 256> kDefaultStopLut = make_stop_lut();

struct TriviaSpec {
    bool slash_line_comment = false;
    bool slash_block_comment = false;
    bool hash_comment = false;
    bool vtab_ff = false;
    bool unicode_ws = false;

    [[nodiscard]] constexpr bool is_pure_ws4() const noexcept {
        return !slash_line_comment && !slash_block_comment && !hash_comment && !vtab_ff && !unicode_ws;
    }
};

inline constexpr TriviaSpec kStrictWsTrivia{};

struct QuoteSpec {
    bool allow_single_quote = false;
    uint8_t escape_flags = escape::kEscapeStrict;
};

inline constexpr QuoteSpec kStrictQuoteSpec{false, escape::kEscapeStrict};

struct NumSpec {
    std::array<uint8_t, 256> stop_lut = kDefaultStopLut;
    bool allow_plus = false;
    bool allow_hex = false;
    bool allow_leading_dot = false;
    bool allow_trailing_dot = false;
    bool allow_inf_nan = false;
};

inline constexpr NumSpec kStrictNumSpec{};

namespace detail {

[[nodiscard]] ErrorCode scan_or_unescape_quoted_wide(
    const char* start, const char* cur, const char* end,
    char quote_char, uint8_t esc_flags,
    bool validate_utf8, bool prefix_has_hi, bool need_output,
    StringArena* opt_arena, std::string* opt_target_str, uint32_t& out_arena_off,
    const char*& out_data, size_t& out_len, bool& out_escaped,
    const char*& out_after_quote, size_t& out_err_off, const char* base,
    bool prefix_already_in_target = false) noexcept;

[[nodiscard]] constexpr bool is_ws4(char c) noexcept {
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

template <size_t Len>
[[nodiscard]] FLEXSER_AINLINE bool match_bytes_unchecked(const char* p, const char* pat) noexcept {
    if constexpr (Len == 0) return true;
    else if constexpr (Len == 1) return p[0] == pat[0];
    else if constexpr (Len == 2) {
        uint16_t a = 0, b = 0;
        std::memcpy(&a, p, 2); std::memcpy(&b, pat, 2);
        return a == b;
    } else if constexpr (Len == 3) {
        uint16_t a = 0, b = 0;
        std::memcpy(&a, p, 2); std::memcpy(&b, pat, 2);
        return a == b && p[2] == pat[2];
    } else if constexpr (Len <= 7) {
        return flexser::detail::load_u32_le(p) == flexser::detail::load_u32_le(pat) &&
               flexser::detail::load_u32_le(p + Len - 4u) == flexser::detail::load_u32_le(pat + Len - 4u);
    } else if constexpr (Len == 8) {
        return flexser::detail::load_u64_le(p) == flexser::detail::load_u64_le(pat);
    } else if constexpr (Len <= 16) {
        return flexser::detail::load_u64_le(p) == flexser::detail::load_u64_le(pat) &&
               flexser::detail::load_u64_le(p + Len - 8u) == flexser::detail::load_u64_le(pat + Len - 8u);
    } else if constexpr (Len <= 24) {
        return flexser::detail::load_u64_le(p) == flexser::detail::load_u64_le(pat) &&
               flexser::detail::load_u64_le(p + 8u) == flexser::detail::load_u64_le(pat + 8u) &&
               flexser::detail::load_u64_le(p + Len - 8u) == flexser::detail::load_u64_le(pat + Len - 8u);
    } else {
        return std::memcmp(p, pat, Len) == 0;
    }
}

} // namespace detail

// Single authority for UTF-8 BOM stripping and SWAR/SIMD safe read-ahead bounds.
// Hides: BOM offset calculation, pointer-underflow guard, and `safe_end` clamping.
// Contract: callers pass the consumer's declared read-ahead margin (e.g. `SAFE_SHAPE_READ_MARGIN`);
// when `size < margin`, `safe_end == base` (`has_safe_zone() == false`) and never underflows.
template <size_t Margin>
struct SafeInputWindow {
    const char* base = nullptr;
    const char* end = nullptr;
    const char* safe_end = nullptr;
    size_t bom = 0;

    [[nodiscard]] FLEXSER_AINLINE static constexpr SafeInputWindow from_raw(std::string_view sv) noexcept {
        const size_t bom_off = flexser::detail::strip_utf8_bom(sv);
        const char* const p = sv.data();
        const char* const e = p + sv.size();
        return SafeInputWindow{p, e, (sv.size() >= Margin) ? (e - Margin) : p, bom_off};
    }

    [[nodiscard]] FLEXSER_AINLINE static constexpr SafeInputWindow from_stripped(
        std::string_view sv, size_t bom_off) noexcept {
        const char* const p = sv.data();
        const char* const e = p + sv.size();
        return SafeInputWindow{p, e, (sv.size() >= Margin) ? (e - Margin) : p, bom_off};
    }

    [[nodiscard]] FLEXSER_AINLINE constexpr std::string_view view() const noexcept {
        return std::string_view(base, static_cast<size_t>(end - base));
    }
    [[nodiscard]] FLEXSER_AINLINE constexpr size_t size() const noexcept {
        return static_cast<size_t>(end - base);
    }
    [[nodiscard]] FLEXSER_AINLINE constexpr bool has_safe_zone() const noexcept {
        return safe_end != base;
    }
};

class TextCursor {
public:
    static constexpr size_t SAFE_ZONE_MARGIN = 64u;

    constexpr explicit TextCursor(
        std::string_view input, uint32_t max_depth = 512, bool validate_utf8 = true, size_t base_bom = 0) noexcept
        : base_(input.data()),
          cur_(input.data()),
          safe_end_(input.size() >= SAFE_ZONE_MARGIN ? (input.data() + input.size() - SAFE_ZONE_MARGIN) : input.data()),
          end_(input.data() + input.size()),
          bom_(base_bom),
          depth_rem_(max_depth),
          validate_utf8_(validate_utf8) {}

    [[nodiscard]] FLEXSER_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] FLEXSER_AINLINE bool in_safe_zone() const noexcept { return cur_ < safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept { return bom_ + static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] FLEXSER_AINLINE size_t raw_offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] FLEXSER_AINLINE char peek() const noexcept { return cur_ < end_ ? *cur_ : '\0'; }
    [[nodiscard]] FLEXSER_AINLINE char peek_unchecked() const noexcept { return *cur_; }
    [[nodiscard]] FLEXSER_AINLINE const char* ptr() const noexcept { return cur_; }
    [[nodiscard]] FLEXSER_AINLINE const char* base_ptr() const noexcept { return base_; }
    [[nodiscard]] FLEXSER_AINLINE const char* safe_end_ptr() const noexcept { return safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE const char* end_ptr() const noexcept { return end_; }
    [[nodiscard]] FLEXSER_AINLINE bool validate_utf8() const noexcept { return validate_utf8_; }
    [[nodiscard]] FLEXSER_AINLINE size_t bom_offset() const noexcept { return bom_; }
    [[nodiscard]] FLEXSER_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(base_, static_cast<size_t>(end_ - base_));
    }

    FLEXSER_AINLINE void advance(size_t n = 1u) noexcept { cur_ += n; }
    FLEXSER_AINLINE void set_ptr(const char* p) noexcept { cur_ = p; }

    [[nodiscard]] FLEXSER_AINLINE bool consume_if(char c) noexcept {
        if (cur_ < end_ && *cur_ == c) { ++cur_; return true; }
        return false;
    }

    template <size_t Len>
    [[nodiscard]] FLEXSER_AINLINE bool match_advance_safe(const char* pat) noexcept {
        static_assert(Len <= 64u);
        if (!detail::match_bytes_unchecked<Len>(cur_, pat)) return false;
        cur_ += Len;
        return true;
    }

    template <size_t Len>
    [[nodiscard]] FLEXSER_AINLINE bool match_advance(const char* pat) noexcept {
        if (in_safe_zone()) [[likely]] return match_advance_safe<Len>(pat);
        if (remaining() < Len || std::memcmp(cur_, pat, Len) != 0) return false;
        cur_ += Len;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool enter_depth(Error& err) noexcept {
        if (depth_rem_ == 0u) [[unlikely]] {
            err = Error{ErrorCode::DepthLimitExceeded, offset(), "nesting exceeds max_depth"};
            return false;
        }
        --depth_rem_;
        return true;
    }
    FLEXSER_AINLINE void leave_depth() noexcept { ++depth_rem_; }
    [[nodiscard]] FLEXSER_AINLINE uint32_t remaining_depth() const noexcept { return depth_rem_; }

    [[nodiscard]] FLEXSER_AINLINE bool fail(Error& err, ErrorCode code, const char* msg) const noexcept {
        err = Error{code, offset(), msg};
        return false;
    }
    [[nodiscard]] FLEXSER_AINLINE bool fail_at(Error& err, ErrorCode code, size_t raw_off, const char* msg) const noexcept {
        err = Error{code, bom_ + raw_off, msg};
        return false;
    }

    FLEXSER_AINLINE void skip_ws() noexcept {
        if (cur_ < end_ && static_cast<uint8_t>(*cur_) > 0x20u) [[likely]] return;
        if (cur_ < safe_end_) {
            if (!detail::is_ws4(*cur_)) return;
            ++cur_;
            if (static_cast<uint8_t>(*cur_) > 0x20u) return;
            while (cur_ < safe_end_ && flexser::detail::load_u64_le(cur_) == 0x2020202020202020ULL) cur_ += 8u;
            if (cur_ < safe_end_ && flexser::detail::load_u32_le(cur_) == 0x20202020u) cur_ += 4u;
            while (cur_ < end_ && detail::is_ws4(*cur_)) ++cur_;
            return;
        }
        while (cur_ < end_ && detail::is_ws4(*cur_)) ++cur_;
    }

    [[nodiscard]] FLEXSER_AINLINE size_t find_delim(char target) const noexcept {
        return simd::find_byte_fast(cur_, remaining(), target);
    }

    template <char EndChar>
    [[nodiscard]] FLEXSER_AINLINE bool scan_canonical_int_until(int64_t& out, Error& err) noexcept {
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
            return fail(err, eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax, "missing integer terminator");
        }
        out = neg ? ((acc == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(acc))
                  : static_cast<int64_t>(acc);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool scan_netstring(StringToken& out, Error& err) noexcept {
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
        out = StringToken{std::string_view(cur_, len), StringOrigin::InputBorrowed, offset()};
        cur_ += len;
        return true;
    }

private:
    const char* base_ = nullptr;
    const char* cur_ = nullptr;
    const char* safe_end_ = nullptr;
    const char* end_ = nullptr;
    size_t bom_ = 0;
    uint32_t depth_rem_ = 512;
    bool validate_utf8_ = true;
};

class ByteCursor {
public:
    constexpr ByteCursor(const void* data, size_t len, uint32_t max_depth = 512) noexcept
        : base_(static_cast<const uint8_t*>(data)),
          cur_(static_cast<const uint8_t*>(data)),
          safe_end_(len >= 64u ? (static_cast<const uint8_t*>(data) + len - 64u) : static_cast<const uint8_t*>(data)),
          end_(static_cast<const uint8_t*>(data) + len),
          depth_rem_(max_depth) {}

    explicit constexpr ByteCursor(std::string_view sv, uint32_t max_depth = 512) noexcept
        : ByteCursor(sv.data(), sv.size(), max_depth) {}

    [[nodiscard]] FLEXSER_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] FLEXSER_AINLINE bool in_safe_zone() const noexcept { return cur_ < safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* raw_ptr() const noexcept { return cur_; }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* safe_end_ptr() const noexcept { return safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* end_ptr() const noexcept { return end_; }
    FLEXSER_AINLINE void set_raw_ptr(const uint8_t* p) noexcept { cur_ = p; }
    [[nodiscard]] FLEXSER_AINLINE uint32_t remaining_depth() const noexcept { return depth_rem_; }

    template <size_t Len>
    [[nodiscard]] FLEXSER_AINLINE bool match_advance(const char* pat) noexcept {
        if (in_safe_zone()) [[likely]] {
            if (!detail::match_bytes_unchecked<Len>(reinterpret_cast<const char*>(cur_), pat)) return false;
            cur_ += Len;
            return true;
        }
        if (remaining() < Len || std::memcmp(cur_, pat, Len) != 0) return false;
        cur_ += Len;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool enter_depth(Error& err) noexcept {
        if (depth_rem_ == 0u) [[unlikely]] {
            err = Error{ErrorCode::DepthLimitExceeded, offset(), "binary nesting exceeds max_depth"};
            return false;
        }
        --depth_rem_;
        return true;
    }
    FLEXSER_AINLINE void leave_depth() noexcept { ++depth_rem_; }

    [[nodiscard]] FLEXSER_AINLINE bool fail(Error& err, ErrorCode code, const char* msg) const noexcept {
        err = Error{code, offset(), msg};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_u8(uint8_t& out, Error& err) noexcept {
        if (cur_ >= end_) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading tag/u8");
        out = *cur_++;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_be16(uint16_t& out, Error& err) noexcept {
        if (remaining() < 2u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be16");
        uint16_t raw = 0;
        std::memcpy(&raw, cur_, 2u);
        cur_ += 2;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap16(raw) : raw;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_be32(uint32_t& out, Error& err) noexcept {
        if (remaining() < 4u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be32");
        uint32_t raw = 0;
        std::memcpy(&raw, cur_, 4u);
        cur_ += 4;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap32(raw) : raw;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_be64(uint64_t& out, Error& err) noexcept {
        if (remaining() < 8u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading be64");
        uint64_t raw = 0;
        std::memcpy(&raw, cur_, 8u);
        cur_ += 8;
        out = (std::endian::native == std::endian::little) ? flexser::detail::bswap64(raw) : raw;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f32_be(float& out, Error& err) noexcept {
        uint32_t u = 0;
        if (!read_be32(u, err)) return false;
        out = std::bit_cast<float>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f64_be(double& out, Error& err) noexcept {
        uint64_t u = 0;
        if (!read_be64(u, err)) return false;
        out = std::bit_cast<double>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool slice_str(size_t n, StringToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed string");
        out = StringToken{std::string_view(reinterpret_cast<const char*>(cur_), n), StringOrigin::InputBorrowed, offset()};
        cur_ += n;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool slice_bytes(size_t n, BytesToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed binary payload");
        out = BytesToken{std::span<const std::byte>(reinterpret_cast<const std::byte*>(cur_), n),
                         StringOrigin::InputBorrowed, offset()};
        cur_ += n;
        return true;
    }

private:
    const uint8_t* base_ = nullptr;
    const uint8_t* cur_ = nullptr;
    const uint8_t* safe_end_ = nullptr;
    const uint8_t* end_ = nullptr;
    uint32_t depth_rem_ = 512;
};

template <TriviaSpec Spec = kStrictWsTrivia>
[[nodiscard]] FLEXSER_AINLINE bool skip_trivia(
    TextCursor& cur, Error& err, bool* out_saw_nl = nullptr) noexcept {
    if constexpr (Spec.is_pure_ws4()) {
        cur.skip_ws();
        return true;
    } else {
        while (!cur.eof()) {
            const uint8_t b = static_cast<uint8_t>(cur.peek_unchecked());
            if (b == ' ' || b == '\t' || b == '\r') { cur.advance(); continue; }
            if (b == '\n') { if (out_saw_nl) *out_saw_nl = true; cur.advance(); continue; }
            if constexpr (Spec.vtab_ff) {
                if (b == '\v' || b == '\f') { cur.advance(); continue; }
            }
            if constexpr (Spec.hash_comment) {
                if (b == '#') { cur.advance(); cur.advance(cur.find_delim('\n')); continue; }
            }
            if constexpr (Spec.slash_line_comment || Spec.slash_block_comment) {
                if (b == '/' && cur.remaining() >= 2u) {
                    const char n1 = cur.ptr()[1];
                    if constexpr (Spec.slash_line_comment) {
                        if (n1 == '/') {
                            cur.advance(2u);
                            while (!cur.eof()) {
                                const char c = cur.peek_unchecked();
                                if (c == '\n' || c == '\r') break;
                                if constexpr (Spec.unicode_ws) {
                                    if (static_cast<uint8_t>(c) == 0xE2u && cur.remaining() >= 3u &&
                                        static_cast<uint8_t>(cur.ptr()[1]) == 0x80u &&
                                        (static_cast<uint8_t>(cur.ptr()[2]) == 0xA8u ||
                                         static_cast<uint8_t>(cur.ptr()[2]) == 0xA9u)) break;
                                }
                                cur.advance();
                            }
                            continue;
                        }
                    }
                    if constexpr (Spec.slash_block_comment) {
                        if (n1 == '*') {
                            const size_t open_off = cur.offset();
                            cur.advance(2u);
                            bool closed = false;
                            while (cur.remaining() >= 2u) {
                                const char c0 = cur.ptr()[0];
                                if (out_saw_nl && c0 == '\n') *out_saw_nl = true;
                                if (c0 == '*' && cur.ptr()[1] == '/') { cur.advance(2u); closed = true; break; }
                                cur.advance();
                            }
                            if (!closed) [[unlikely]] {
                                err = Error{ErrorCode::UnclosedComment, open_off, "unterminated block comment"};
                                return false;
                            }
                            continue;
                        }
                    }
                }
            }
            if constexpr (Spec.unicode_ws) {
                if (b == 0xC2u && cur.remaining() >= 2u && static_cast<uint8_t>(cur.ptr()[1]) == 0xA0u) {
                    cur.advance(2u);
                    continue;
                }
                if (b == 0xE2u && cur.remaining() >= 3u) {
                    const uint8_t b1 = static_cast<uint8_t>(cur.ptr()[1]);
                    const uint8_t b2 = static_cast<uint8_t>(cur.ptr()[2]);
                    if ((b1 == 0x80u && ((b2 >= 0x80u && b2 <= 0x8Au) || b2 == 0xA8u || b2 == 0xA9u || b2 == 0xAFu)) ||
                        (b1 == 0x81u && b2 == 0x9Fu)) {
                        if (out_saw_nl && b1 == 0x80u && (b2 == 0xA8u || b2 == 0xA9u)) *out_saw_nl = true;
                        cur.advance(3u);
                        continue;
                    }
                }
                if ((b == 0xE3u && cur.remaining() >= 3u &&
                     static_cast<uint8_t>(cur.ptr()[1]) == 0x80u && static_cast<uint8_t>(cur.ptr()[2]) == 0x80u) ||
                    (b == 0xEFu && cur.remaining() >= 3u &&
                     static_cast<uint8_t>(cur.ptr()[1]) == 0xBBu && static_cast<uint8_t>(cur.ptr()[2]) == 0xBFu)) {
                    cur.advance(3u);
                    continue;
                }
            }
            break;
        }
        return true;
    }
}

template <QuoteSpec Spec, char QuoteChar, typename Sink>
[[nodiscard]] __attribute__((noinline)) bool scan_quoted_cold(
    TextCursor& cur, Sink& sink, const char* start, const char* resume,
    size_t start_raw_off, bool prefix_hi, bool prefix_in_target, Error& err) {
    constexpr bool kNeedBytes = !requires(const Sink&) { typename Sink::is_validate_sink_tag; };
    std::string* direct_str = nullptr;
    if constexpr (requires { sink.direct_string_ptr(); }) direct_str = sink.direct_string_ptr();
    uint32_t dummy_aoff = 0;
    const char* out_data = nullptr;
    size_t out_len = 0;
    bool escaped = false;
    const char* after_q = nullptr;
    size_t eoff = 0;
    const ErrorCode ec = detail::scan_or_unescape_quoted_wide(
        start, resume, cur.end_ptr(), QuoteChar, Spec.escape_flags,
        cur.validate_utf8(), prefix_hi, kNeedBytes,
        nullptr, direct_str, dummy_aoff,
        out_data, out_len, escaped, after_q, eoff, cur.base_ptr(), prefix_in_target);
    if (ec != ErrorCode::Ok) [[unlikely]] {
        err = Error{ec, cur.bom_offset() + eoff, "invalid quoted string"};
        return false;
    }
    cur.set_ptr(after_q);
    if (escaped && direct_str != nullptr) [[likely]] return true;
    return sink.on_string(
        StringToken{std::string_view(out_data, out_len),
                    escaped ? StringOrigin::ScratchUnescaped : StringOrigin::InputBorrowed,
                    cur.bom_offset() + start_raw_off},
        err);
}

template <QuoteSpec Spec = kStrictQuoteSpec, char QuoteChar = '"', typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool scan_quoted(TextCursor& cur, Sink& sink, Error& err) {
    const char* const start = cur.ptr();
    const size_t start_raw_off = cur.raw_offset();
    if (start < cur.safe_end_ptr()) [[likely]] {
        const bool chk_u8 = cur.validate_utf8();
        uint64_t hi_acc = 0ULL;
        std::string* dstr = nullptr;
        if constexpr (requires { sink.direct_string_ptr(); }) dstr = sink.direct_string_ptr();
        char* const dst = (dstr != nullptr && dstr->size() >= 64u) ? dstr->data() : nullptr;

        for (size_t off = 0; off < 64u; off += 8u) {
            const uint64_t w = flexser::detail::load_u64_le(start + off);
            if (dst != nullptr) std::memcpy(dst + off, &w, 8u);
            const uint64_t m = simd::quote_bs_ctrl_mask_u64<static_cast<uint8_t>(QuoteChar)>(w);
            if (m == 0ULL) [[likely]] {
                if (chk_u8) hi_acc |= w;
                continue;
            }
            const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
            if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
            const size_t hit = off + in_w;
            const char ch = start[hit];
            const bool p_hi = (hi_acc & 0x8080808080808080ULL) != 0ULL;
            if (ch == QuoteChar) [[likely]] {
                if (chk_u8 && p_hi && !simd::is_valid_utf8_l1(start, hit)) [[unlikely]] {
                    return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, true, false, err);
                }
                cur.set_ptr(start + hit + 1u);
                if (dst != nullptr) {
                    if (dstr->size() != hit) [[unlikely]] dstr->resize(hit);
                    return true;
                }
                if constexpr (requires { sink.on_borrowed_string(start, hit, size_t{}, err); }) {
                    return sink.on_borrowed_string(start, hit, cur.bom_offset() + start_raw_off, err);
                } else {
                    return sink.on_string(
                        StringToken{std::string_view(start, hit), StringOrigin::InputBorrowed,
                                    cur.bom_offset() + start_raw_off}, err);
                }
            }
            if (static_cast<uint8_t>(ch) < 0x20u &&
                !escape::is_allowed_raw_ctrl(static_cast<uint8_t>(ch), Spec.escape_flags)) [[unlikely]] {
                err = Error{ErrorCode::InvalidSyntax, cur.bom_offset() + start_raw_off + hit,
                            "unescaped control character inside string"};
                return false;
            }
            return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start + hit, start_raw_off, p_hi, dst != nullptr, err);
        }
        return scan_quoted_cold<Spec, QuoteChar>(
            cur, sink, start, start + 64u, start_raw_off, (hi_acc & 0x8080808080808080ULL) != 0ULL, dst != nullptr, err);
    }
    return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, false, false, err);
}

template <QuoteSpec Spec, typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool scan_quoted_with(TextCursor& cur, char quote, Sink& sink, Error& err) {
    if constexpr (!Spec.allow_single_quote) return scan_quoted<Spec, '"'>(cur, sink, err);
    else return (quote == '"') ? scan_quoted<Spec, '"'>(cur, sink, err) : scan_quoted<Spec, '\''>(cur, sink, err);
}

template <const auto& StopLut = kDefaultStopLut>
[[nodiscard]] FLEXSER_AINLINE bool scan_safe_f64(const char*& __restrict p, double& out_val) noexcept {
    const bool neg = (*p == '-');
    const char* q = p + neg;
    const uint8_t d0 = static_cast<uint8_t>(*q - '0');
    if (d0 > 9u) [[unlikely]] return false;
    uint64_t mant = d0;
    ++q;
    if (d0 == 0u) {
        if (static_cast<uint8_t>(*q - '0') <= 9u) [[unlikely]] return false;
    } else {
        for (int k = 0; k < 3; ++k) {
            const uint8_t d = static_cast<uint8_t>(*q - '0');
            if (d > 9u) break;
            mant = mant * 10ULL + d;
            ++q;
            if (k == 2 && static_cast<uint8_t>(*q - '0') <= 9u) [[unlikely]] {
                constexpr uint64_t kZero = 0x3030303030303030ULL, kNine = 0x3939393939393939ULL;
                const char* const q0 = p + neg;
                const uint64_t wi = flexser::detail::load_u64_le(q0);
                const uint64_t noni = (wi | (wi - kZero) | (kNine - wi)) & 0x8080808080808080ULL;
                if (noni == 0ULL) [[unlikely]] return false;
                const size_t ri5 = static_cast<size_t>(std::countr_zero(noni) >> 3);
                if (ri5 > 7u) [[unlikely]] return false;
                mant = num::detail::swar_parse_1_to_8_digits_le(wi, ri5);
                q = q0 + ri5;
            }
        }
    }
    static constexpr double kClingerDiv8[9] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8};
    size_t rf = 0u;
    if (*q == '.') [[likely]] {
        ++q;
        const uint64_t wf = flexser::detail::load_u64_le(q);
        constexpr uint64_t kZero = 0x3030303030303030ULL, kNine = 0x3939393939393939ULL;
        const uint64_t nonf = (wf | (wf - kZero) | (kNine - wf)) & 0x8080808080808080ULL;
        if (nonf == 0ULL) [[unlikely]] return false;
        rf = static_cast<size_t>(std::countr_zero(nonf) >> 3);
        if (rf == 0u) [[unlikely]] return false;
        mant = mant * num::detail::kPow10U64_8[rf] + num::detail::swar_parse_1_to_8_digits_le(wf, rf);
        q += rf;
    }
    if ((*q | 0x20) == 'e' || !StopLut[static_cast<uint8_t>(*q)]) [[unlikely]] return false;
    const double d = static_cast<double>(mant) / kClingerDiv8[rf];
    out_val = neg ? -d : d;
    p = q;
    return true;
}

template <NumSpec Spec, typename Sink>
[[nodiscard]] __attribute__((noinline)) bool scan_number_cold(TextCursor& cur, Sink& sink, Error& err) {
    using Target = typename Sink::target_type;
    const char* p = cur.ptr();
    const char* const start = p;
    const char* const end = cur.end_ptr();
    const size_t start_off = cur.offset();

    bool neg = false, non_canonical = false;
    if (*p == '-') {
        neg = true;
        if (++p >= end) [[unlikely]] { err = Error{ErrorCode::InvalidNumber, start_off, "lone minus"}; return false; }
    } else if constexpr (Spec.allow_plus) {
        if (*p == '+') {
            non_canonical = true;
            if (++p >= end) [[unlikely]] { err = Error{ErrorCode::InvalidNumber, start_off, "lone plus"}; return false; }
        }
    }

    if constexpr (Spec.allow_inf_nan) {
        if (static_cast<size_t>(end - p) >= 8u && std::memcmp(p, "Infinity", 8u) == 0 &&
            (p + 8u == end || Spec.stop_lut[static_cast<uint8_t>(p[8])])) {
            cur.set_ptr(p + 8u);
            return sink.on_f64(neg ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity(), start_off, err);
        }
        if (static_cast<size_t>(end - p) >= 3u && std::memcmp(p, "NaN", 3u) == 0 &&
            (p + 3u == end || Spec.stop_lut[static_cast<uint8_t>(p[3])])) {
            cur.set_ptr(p + 3u);
            return sink.on_f64(std::numeric_limits<double>::quiet_NaN(), start_off, err);
        }
    }

    if constexpr (Spec.allow_hex) {
        if (static_cast<size_t>(end - p) >= 2u && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2u;
            if (p >= end || escape::hex_nibble(*p) < 0) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "expected hex digits after 0x"};
                return false;
            }
            uint64_t uacc = 0;
            bool overflow = false;
            while (p < end) {
                const int h = escape::hex_nibble(*p);
                if (h < 0) break;
                if (uacc > (std::numeric_limits<uint64_t>::max() >> 4u)) overflow = true;
                else uacc = (uacc << 4u) | static_cast<uint64_t>(h);
                ++p;
            }
            if ((p < end && !Spec.stop_lut[static_cast<uint8_t>(*p)]) || overflow) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid or overflowing hex number"};
                return false;
            }
            cur.set_ptr(p);
            if (neg) {
                constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
                if (uacc > kMaxNeg) { err = Error{ErrorCode::InvalidNumber, start_off, "negative hex overflow"}; return false; }
                return sink.on_i64((uacc == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(uacc), start_off, err);
            }
            return (uacc <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                ? sink.on_i64(static_cast<int64_t>(uacc), start_off, err)
                : sink.on_u64(uacc, start_off, err);
        }
    }

    uint64_t mant = 0;
    int sig_digits = 0;
    int32_t exp10 = 0;
    bool truncated = false, has_int_digits = false;

    if (p < end && *p == '0') {
        has_int_digits = true;
        if (++p < end && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "leading zero in number"};
            return false;
        }
    } else if (p < end && static_cast<uint8_t>(*p - '1') < 9u) {
        has_int_digits = true;
        do {
            const uint8_t d = static_cast<uint8_t>(*p++ - '0');
            if (sig_digits < 19) { mant = mant * 10ULL + d; ++sig_digits; }
            else { ++exp10; if (d != 0u) truncated = true; }
        } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
    } else if constexpr (!Spec.allow_leading_dot) {
        err = Error{ErrorCode::InvalidNumber, start_off, "expected digit in number"};
        return false;
    } else {
        if (p >= end || *p != '.') [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "expected digit in number"};
            return false;
        }
        non_canonical = true;
    }

    bool is_float = false;
    if (p < end && *p == '.') {
        is_float = true;
        ++p;
        size_t frac_cnt = 0;
        while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) {
            const uint8_t d = static_cast<uint8_t>(*p++ - '0');
            if (mant != 0ULL || d != 0u) {
                if (sig_digits < 19) { mant = mant * 10ULL + d; ++sig_digits; --exp10; }
                else if (d != 0u) truncated = true;
            } else {
                --exp10;
            }
            ++frac_cnt;
        }
        if (frac_cnt == 0u) {
            if (!Spec.allow_trailing_dot || !has_int_digits) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "missing digit after decimal point"};
                return false;
            }
            non_canonical = true;
        }
    }

    if (p < end && (*p == 'e' || *p == 'E')) {
        is_float = true;
        ++p;
        const bool eneg = (p < end && *p == '-');
        if (p < end && (*p == '+' || *p == '-')) ++p;
        if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "missing exponent digits"};
            return false;
        }
        int32_t eacc = 0;
        do {
            if (eacc < 100000) eacc = eacc * 10 + (*p - '0');
            ++p;
        } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
        exp10 += eneg ? -eacc : eacc;
    }

    if (p < end && !Spec.stop_lut[static_cast<uint8_t>(*p)]) [[unlikely]] {
        err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in number"};
        return false;
    }

    const size_t tok_len = static_cast<size_t>(p - start);
    const char* const num_p = (*start == '+') ? (start + 1u) : start;
    const size_t num_n = (*start == '+') ? (tok_len - 1u) : tok_len;

    if constexpr (std::is_integral_v<Target> && !std::same_as<Target, bool> && !std::is_void_v<Target>) {
        if (is_float) [[unlikely]] {
            err = Error{ErrorCode::TypeMismatch, start_off, "expected integer, got float"};
            return false;
        }
        Target parsed{};
        if (!num::detail::read_strict_number<Target>(std::string_view(num_p, num_n), parsed)) [[unlikely]] {
            err = Error{ErrorCode::TypeMismatch, start_off, "integer out of range"};
            return false;
        }
        cur.set_ptr(p);
        if constexpr (std::is_unsigned_v<Target>) return sink.on_u64(static_cast<uint64_t>(parsed), start_off, err);
        else return sink.on_i64(static_cast<int64_t>(parsed), start_off, err);
    } else if constexpr (std::is_floating_point_v<Target>) {
        double dval = 0.0;
        if (mant == 0ULL) {
            dval = neg ? -0.0 : 0.0;
        } else if (!num::detail::eisel_lemire_convert(mant, sig_digits, exp10, neg, dval, truncated)) [[unlikely]] {
            std::string norm;
            const char* fp = num_p;
            size_t fn = num_n;
            if (non_canonical) {
                norm.assign(fp, fn);
                if (!norm.empty() && norm.front() == '.') norm.insert(norm.begin(), '0');
                if (!norm.empty() && norm.back() == '.') norm.push_back('0');
                fp = norm.data();
                fn = norm.size();
            }
            if constexpr (std::same_as<Target, float>) {
                float fv = 0.0f;
                if (!num::detail::fallback_parse_f32(fp, fn, fv)) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "float overflow"};
                    return false;
                }
                cur.set_ptr(p);
                return sink.on_f64(static_cast<double>(fv), start_off, err);
            } else if (!num::detail::fallback_parse_f64(fp, fn, dval)) {
                err = Error{ErrorCode::TypeMismatch, start_off, "floating-point overflow"};
                return false;
            }
        }
        if constexpr (std::same_as<Target, float>) {
            const uint64_t dbits = std::bit_cast<uint64_t>(dval);
            const int32_t dexp = static_cast<int32_t>((dbits >> 52) & 0x7FFu) - 1023;
            const uint64_t rem29 = dbits & 0x1FFFFFFFULL;
            if (dexp < -125 || dexp > 127 ||
                (!truncated ? (rem29 == 0x10000000ULL) : (rem29 >= 0x0FFFFFFEULL && rem29 <= 0x10000002ULL))) [[unlikely]] {
                float fv = 0.0f;
                if (!non_canonical && num::detail::fallback_parse_f32(num_p, num_n, fv)) {
                    cur.set_ptr(p);
                    return sink.on_f64(static_cast<double>(fv), start_off, err);
                }
                if (!std::isfinite(static_cast<float>(dval))) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "float overflow"};
                    return false;
                }
            }
        }
        cur.set_ptr(p);
        return sink.on_f64(dval, start_off, err);
    } else {
        cur.set_ptr(p);
        if (!non_canonical) [[likely]] {
            return sink.on_number(
                NumberToken{std::string_view(start, tok_len), start_off, is_float ? NodeKind::Float : NodeKind::Int}, err);
        }
        if (!is_float && exp10 == 0) {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
            constexpr uint64_t kMaxNeg = kMaxPos + 1ULL;
            if (neg && mant <= kMaxNeg) {
                return sink.on_i64((mant == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(mant), start_off, err);
            }
            if (!neg) {
                return mant <= kMaxPos ? sink.on_i64(static_cast<int64_t>(mant), start_off, err)
                                       : sink.on_u64(mant, start_off, err);
            }
        }
        double dval = 0.0;
        if (mant == 0ULL) {
            dval = neg ? -0.0 : 0.0;
        } else if (!num::detail::eisel_lemire_convert(mant, sig_digits, exp10, neg, dval, truncated)) {
            std::string norm(num_p, num_n);
            if (!norm.empty() && norm.front() == '.') norm.insert(norm.begin(), '0');
            if (!norm.empty() && norm.back() == '.') norm.push_back('0');
            if (!num::detail::fallback_parse_f64(norm.data(), norm.size(), dval)) {
                err = Error{ErrorCode::InvalidNumber, start_off, "floating-point overflow"};
                return false;
            }
        }
        return sink.on_f64(dval, start_off, err);
    }
}

template <NumSpec Spec = kStrictNumSpec, typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool scan_number(TextCursor& cur, Sink& sink, Error& err) {
    using Target = typename Sink::target_type;
    const char* p = cur.ptr();
    const size_t start_off = cur.offset();

    if constexpr (std::endian::native == std::endian::little) {
        if (p < cur.safe_end_ptr()) [[likely]] {
            if constexpr (std::is_integral_v<Target> && !std::same_as<Target, bool> && !std::is_void_v<Target>) {
                Target val{};
                if (num::detail::scan_swar_int<Spec.stop_lut>(p, val)) [[likely]] {
                    cur.set_ptr(p);
                    if constexpr (std::is_unsigned_v<Target>) return sink.on_u64(static_cast<uint64_t>(val), start_off, err);
                    else return sink.on_i64(static_cast<int64_t>(val), start_off, err);
                }
            } else if constexpr ((std::same_as<Target, double> || std::same_as<Target, float>) &&
                                 std::numeric_limits<Target>::is_iec559 && FLT_EVAL_METHOD == 0) {
                double dval = 0.0;
                if (scan_safe_f64<Spec.stop_lut>(p, dval)) [[likely]] {
                    if constexpr (std::same_as<Target, float>) {
                        if (!std::isfinite(static_cast<float>(dval))) [[unlikely]] return scan_number_cold<Spec>(cur, sink, err);
                    }
                    cur.set_ptr(p);
                    return sink.on_f64(dval, start_off, err);
                }
            } else {
                constexpr uint64_t kZero = 0x3030303030303030ULL, kNine = 0x3939393939393939ULL, kHi = 0x8080808080808080ULL;
                const uint32_t neg = (*p == '-') ? 1u : 0u;
                const uint64_t wi = flexser::detail::load_u64_le(p + neg);
                const uint64_t noni = (wi | (wi - kZero) | (kNine - wi)) & kHi;
                if (noni != 0ULL) [[likely]] {
                    const uint32_t ri = static_cast<uint32_t>(std::countr_zero(noni) >> 3);
                    if (ri > 0u && !(ri > 1u && p[neg] == '0')) [[likely]] {
                        const uint32_t ilen = neg + ri;
                        const char nc = p[ilen];
                        if (Spec.stop_lut[static_cast<uint8_t>(nc)]) [[likely]] {
                            cur.set_ptr(p + ilen);
                            return sink.on_number(NumberToken{std::string_view(p, ilen), start_off, NodeKind::Int}, err);
                        }
                        if (nc == '.') [[likely]] {
                            const uint64_t wf = flexser::detail::load_u64_le(p + ilen + 1u);
                            const uint64_t nonf = (wf | (wf - kZero) | (kNine - wf)) & kHi;
                            if (nonf != 0ULL) [[likely]] {
                                const uint32_t rf = static_cast<uint32_t>(std::countr_zero(nonf) >> 3);
                                const uint32_t flen = ilen + 1u + rf;
                                if (rf > 0u && Spec.stop_lut[static_cast<uint8_t>(p[flen])]) [[likely]] {
                                    cur.set_ptr(p + flen);
                                    return sink.on_number(NumberToken{std::string_view(p, flen), start_off, NodeKind::Float}, err);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return scan_number_cold<Spec>(cur, sink, err);
}

} // namespace flexser::dsl
