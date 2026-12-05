// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dsl.hpp — Composable Cursors & Policy-Parameterized Lexical Primitives
// ----------------------------------------------------------------------------
// Single authority for text/binary cursors, trivia/comment skipping, SWAR +
// Highway quoted-string scanning/unescaping, and SWAR + Clinger/Eisel-Lemire
// numeric lexing across all dialects. Contains zero `<hwy/highway.h>` headers
// and zero format-specific special cases.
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

// ============================================================================
// 1. Declarative Lexical Policy Specifications (`TriviaSpec`, `QuoteSpec`, `NumSpec`)
// ============================================================================

[[nodiscard]] consteval std::array<uint8_t, 256> make_stop_lut(std::string_view extra = {}) noexcept {
    std::array<uint8_t, 256> t{};
    t[uint8_t(' ')]  = 1u;
    t[uint8_t('\t')] = 1u;
    t[uint8_t('\n')] = 1u;
    t[uint8_t('\r')] = 1u;
    t[uint8_t(',')]  = 1u;
    t[uint8_t('}')]  = 1u;
    t[uint8_t(']')]  = 1u;
    for (char c : extra) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}

inline constexpr std::array<uint8_t, 256> kDefaultStopLut = make_stop_lut();

struct TriviaSpec {
    bool slash_line_comment = false;   // // ...
    bool slash_block_comment = false;  // /* ... */
    bool hash_comment = false;         // # ...
    bool vtab_ff = false;              // \v, \f
    bool unicode_ws = false;           // ECMA-262 Zs / LS / PS / BOM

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

[[nodiscard]] ErrorCode unescape_quoted_to_string_wide(
    const char* start, const char* first_bs, const char* end,
    char quote_char, uint8_t esc_flags,
    uint8_t utf8_mode, bool prefix_already_copied, std::string& target, const char*& out_after_quote,
    size_t& out_err_off, const char* base) noexcept;

[[nodiscard]] ErrorCode scan_or_unescape_quoted_wide(
    const char* start, const char* cur, const char* end,
    char quote_char, uint8_t esc_flags,
    bool validate_utf8, bool prefix_has_hi, bool need_output,
    StringArena* opt_arena, std::string* opt_target_str, uint32_t& out_arena_off,
    const char*& out_data, size_t& out_len, bool& out_escaped,
    const char*& out_after_quote, size_t& out_err_off, const char* base) noexcept;

[[nodiscard]] constexpr bool is_ws4(char c) noexcept {
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

template <size_t Len>
[[nodiscard]] FLEXSER_AINLINE bool match_bytes_unchecked(const char* p, const char* pat) noexcept {
    if constexpr (Len == 0) {
        return true;
    } else if constexpr (Len == 1) {
        return p[0] == pat[0];
    } else if constexpr (Len == 2) {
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

// ============================================================================
// 2. `TextCursor` — Safe-Zone Branchless SWAR + Highway Escape-Hatch Cursor
// ============================================================================

class TextCursor {
public:
    constexpr explicit TextCursor(
        std::string_view input, uint32_t max_depth = 512, bool validate_utf8 = true, size_t base_bom = 0) noexcept
        : base_(input.data()),
          cur_(input.data()),
          safe_end_(input.size() >= 64u ? (input.data() + input.size() - 64u) : input.data()),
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

    // Skips 4-char whitespace (`' '`, `'\t'`, `'\n'`, `'\r'`) with 64-bit space-run SWAR.
    FLEXSER_AINLINE void skip_ws() noexcept {
        if (cur_ < end_ && static_cast<uint8_t>(*cur_) > 0x20u) [[likely]] return;
        if (cur_ < safe_end_) {
            if (!detail::is_ws4(*cur_)) return;
            ++cur_;
            if (static_cast<uint8_t>(*cur_) > 0x20u) return;
            while (cur_ < safe_end_ && flexser::detail::load_u64_le(cur_) == 0x2020202020202020ULL) {
                cur_ += 8u;
            }
            if (cur_ < safe_end_ && flexser::detail::load_u32_le(cur_) == 0x20202020u) {
                cur_ += 4u;
            }
            while (cur_ < end_ && detail::is_ws4(*cur_)) ++cur_;
            return;
        }
        while (cur_ < end_ && detail::is_ws4(*cur_)) ++cur_;
    }

    FLEXSER_AINLINE void skip_ascii_ws() noexcept {
        while (cur_ < end_ && static_cast<uint8_t>(*cur_) <= 0x20u) ++cur_;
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
            return fail(err, eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        "missing integer terminator");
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
        const size_t payload_off = offset();
        out = StringToken{std::string_view(cur_, len), StringOrigin::InputBorrowed, payload_off};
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

// ============================================================================
// 3. `ByteCursor` — Bounds-Checked Unaligned Big/Little-Endian Binary Cursor
// ============================================================================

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

    explicit constexpr ByteCursor(std::span<const std::byte> sp, uint32_t max_depth = 512) noexcept
        : ByteCursor(sp.data(), sp.size(), max_depth) {}

    [[nodiscard]] FLEXSER_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] FLEXSER_AINLINE bool in_safe_zone() const noexcept { return cur_ < safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] FLEXSER_AINLINE size_t offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* base_ptr() const noexcept { return base_; }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* raw_ptr() const noexcept { return cur_; }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* safe_end_ptr() const noexcept { return safe_end_; }
    [[nodiscard]] FLEXSER_AINLINE const uint8_t* end_ptr() const noexcept { return end_; }
    [[nodiscard]] FLEXSER_AINLINE size_t total_size() const noexcept { return static_cast<size_t>(end_ - base_); }
    FLEXSER_AINLINE void set_raw_ptr(const uint8_t* p) noexcept { cur_ = p; }
    [[nodiscard]] FLEXSER_AINLINE uint32_t remaining_depth() const noexcept { return depth_rem_; }

    [[nodiscard]] FLEXSER_AINLINE bool seek(size_t abs_offset, Error& err) noexcept {
        if (abs_offset > total_size()) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, abs_offset, "binary seek offset exceeds buffer"};
            return false;
        }
        cur_ = base_ + abs_offset;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool subcursor(
        size_t abs_offset, size_t len, ByteCursor& out, Error& err) const noexcept {
        const size_t tot = total_size();
        if (abs_offset > tot || len > (tot - abs_offset)) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, abs_offset, "binary slice exceeds buffer"};
            return false;
        }
        out = ByteCursor(base_ + abs_offset, len, depth_rem_);
        return true;
    }
    [[nodiscard]] FLEXSER_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(base_), static_cast<size_t>(end_ - base_));
    }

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

    [[nodiscard]] FLEXSER_AINLINE uint8_t peek_u8() const noexcept { return cur_ < end_ ? *cur_ : 0u; }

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

    [[nodiscard]] FLEXSER_AINLINE bool slice_str(size_t n, StringToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed string");
        const size_t off = offset();
        out = StringToken{std::string_view(reinterpret_cast<const char*>(cur_), n), StringOrigin::InputBorrowed, off};
        cur_ += n;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool slice_bytes(size_t n, BytesToken& out, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated length-prefixed binary payload");
        const size_t off = offset();
        out = BytesToken{std::span<const std::byte>(reinterpret_cast<const std::byte*>(cur_), n),
                         StringOrigin::InputBorrowed, off};
        cur_ += n;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_le16(uint16_t& out, Error& err) noexcept {
        if (remaining() < 2u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading le16");
        uint16_t raw = 0;
        std::memcpy(&raw, cur_, 2u);
        cur_ += 2;
        out = (std::endian::native == std::endian::little) ? raw : flexser::detail::bswap16(raw);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_le32(uint32_t& out, Error& err) noexcept {
        if (remaining() < 4u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading le32");
        uint32_t raw = 0;
        std::memcpy(&raw, cur_, 4u);
        cur_ += 4;
        out = (std::endian::native == std::endian::little) ? raw : flexser::detail::bswap32(raw);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_le64(uint64_t& out, Error& err) noexcept {
        if (remaining() < 8u) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unexpected EOF reading le64");
        uint64_t raw = 0;
        std::memcpy(&raw, cur_, 8u);
        cur_ += 8;
        out = (std::endian::native == std::endian::little) ? raw : flexser::detail::bswap64(raw);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_i32_le(int32_t& out, Error& err) noexcept {
        uint32_t u = 0;
        if (!read_le32(u, err)) return false;
        out = static_cast<int32_t>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_i64_le(int64_t& out, Error& err) noexcept {
        uint64_t u = 0;
        if (!read_le64(u, err)) return false;
        out = static_cast<int64_t>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f32_be(float& out, Error& err) noexcept {
        uint32_t u = 0;
        if (!read_be32(u, err)) return false;
        out = std::bit_cast<float>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f32_le(float& out, Error& err) noexcept {
        uint32_t u = 0;
        if (!read_le32(u, err)) return false;
        out = std::bit_cast<float>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f64_be(double& out, Error& err) noexcept {
        uint64_t u = 0;
        if (!read_be64(u, err)) return false;
        out = std::bit_cast<double>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_f64_le(double& out, Error& err) noexcept {
        uint64_t u = 0;
        if (!read_le64(u, err)) return false;
        out = std::bit_cast<double>(u);
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_be_uint_n(size_t nbytes, uint64_t& out, Error& err) noexcept {
        if (nbytes > 8u) [[unlikely]] return fail(err, ErrorCode::InvalidSyntax, "integer width > 8 bytes");
        if (remaining() < nbytes) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated variable-width uint");
        uint64_t acc = 0;
        for (size_t i = 0; i < nbytes; ++i) {
            acc = (acc << 8u) | static_cast<uint64_t>(cur_[i]);
        }
        cur_ += nbytes;
        out = acc;
        return true;
    }

    template <bool StopBitIsZero = true>
    [[nodiscard]] FLEXSER_AINLINE bool read_vlq_be(uint64_t& out, Error& err, size_t max_bytes = 10u) noexcept {
        const size_t start_off = offset();
        uint64_t acc = 0;
        for (size_t i = 0; i < max_bytes; ++i) {
            if (cur_ >= end_) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, offset(), "truncated variable-length quantity"};
                return false;
            }
            const uint8_t b = *cur_++;
            if (acc > (std::numeric_limits<uint64_t>::max() >> 7u)) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "VLQ integer overflow"};
                return false;
            }
            acc = (acc << 7u) | static_cast<uint64_t>(b & 0x7Fu);
            const bool is_last = StopBitIsZero ? ((b & 0x80u) == 0u) : ((b & 0x80u) != 0u);
            if (is_last) {
                out = acc;
                return true;
            }
        }
        err = Error{ErrorCode::InvalidNumber, start_off, "VLQ exceeds maximum byte length"};
        return false;
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_cstring(StringToken& out, Error& err) noexcept {
        const size_t rem = remaining();
        const size_t nul = simd::find_byte_fast(reinterpret_cast<const char*>(cur_), rem, char(0));
        if (nul >= rem) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "unterminated CString");
        const size_t off = offset();
        out = StringToken{std::string_view(reinterpret_cast<const char*>(cur_), nul), StringOrigin::InputBorrowed, off};
        cur_ += nul + 1u;
        return true;
    }

    [[nodiscard]] FLEXSER_AINLINE bool advance(size_t n, Error& err) noexcept {
        if (remaining() < n) [[unlikely]] return fail(err, ErrorCode::UnexpectedEof, "truncated binary payload during skip");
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

[[nodiscard]] inline double decode_ieee_f16(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16u;
    const uint32_t exp  = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t f32 = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            f32 = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0u) { m <<= 1u; --e; }
            f32 = sign | (e << 23u) | ((m & 0x03FFu) << 13u);
        }
    } else if (exp == 31u) {
        f32 = sign | 0x7F800000u | (mant << 13u);
    } else {
        f32 = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
    }
    return static_cast<double>(std::bit_cast<float>(f32));
}

[[nodiscard]] inline bool decode_utf16be_to_utf8(std::span<const uint8_t> raw, std::string& out) noexcept {
    if ((raw.size() & 1u) != 0u) return false;
    out.clear();
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i += 2u) {
        const uint32_t u = (static_cast<uint32_t>(raw[i]) << 8u) | static_cast<uint32_t>(raw[i + 1u]);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 2u >= raw.size()) return false;
            const uint32_t lo = (static_cast<uint32_t>(raw[i + 2u]) << 8u) | static_cast<uint32_t>(raw[i + 3u]);
            if (lo < 0xDC00u || lo > 0xDFFFu) return false;
            i += 2u;
            const uint32_t cp = 0x10000u + (((u - 0xD800u) << 10u) | (lo - 0xDC00u));
            if (!escape::append_utf8(out, cp)) return false;
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return false;
        } else {
            if (!escape::append_utf8(out, u)) return false;
        }
    }
    return true;
}

// ============================================================================
// 4. Policy-Parameterized Trivia, Quoted-String & Numeric Primitives
// ============================================================================

template <TriviaSpec Spec = kStrictWsTrivia>
[[nodiscard]] FLEXSER_AINLINE bool skip_trivia(
    TextCursor& cur, Error& err, bool* out_saw_nl = nullptr) noexcept {
    if constexpr (Spec.is_pure_ws4()) {
        cur.skip_ws();
        return true;
    } else {
        while (!cur.eof()) {
            const uint8_t b = static_cast<uint8_t>(cur.peek_unchecked());
            if (b == ' ' || b == '\t' || b == '\r') {
                cur.advance();
                continue;
            }
            if (b == '\n') {
                if (out_saw_nl) *out_saw_nl = true;
                cur.advance();
                continue;
            }
            if constexpr (Spec.vtab_ff) {
                if (b == '\v' || b == '\f') {
                    cur.advance();
                    continue;
                }
            }
            if constexpr (Spec.hash_comment) {
                if (b == '#') {
                    cur.advance();
                    const size_t nl = cur.find_delim('\n');
                    cur.advance(nl);
                    continue;
                }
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
                                         static_cast<uint8_t>(cur.ptr()[2]) == 0xA9u)) {
                                        break;
                                    }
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
                                if (c0 == '*' && cur.ptr()[1] == '/') {
                                    cur.advance(2u);
                                    closed = true;
                                    break;
                                }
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
                if (b == 0xE3u && cur.remaining() >= 3u &&
                    static_cast<uint8_t>(cur.ptr()[1]) == 0x80u && static_cast<uint8_t>(cur.ptr()[2]) == 0x80u) {
                    cur.advance(3u);
                    continue;
                }
                if (b == 0xEFu && cur.remaining() >= 3u &&
                    static_cast<uint8_t>(cur.ptr()[1]) == 0xBBu && static_cast<uint8_t>(cur.ptr()[2]) == 0xBFu) {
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
    TextCursor& cur, Sink& sink, const char* start, const char* resume, size_t start_raw_off, bool prefix_hi, Error& err) {
    constexpr bool kNeedBytes = !requires(const Sink&) { typename Sink::is_validate_sink_tag; };
    std::string* direct_str = nullptr;
    if constexpr (requires { sink.direct_string_ptr(); }) {
        direct_str = sink.direct_string_ptr();
    }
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
        out_data, out_len, escaped, after_q, eoff, cur.base_ptr());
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

// Cursor points right AFTER opening `QuoteChar`.
template <QuoteSpec Spec = kStrictQuoteSpec, char QuoteChar = '"', typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool scan_quoted(TextCursor& cur, Sink& sink, Error& err) {
    const char* const start = cur.ptr();
    const size_t start_raw_off = cur.raw_offset();
    const char* const safe_end = cur.safe_end_ptr();
    const bool chk_u8 = cur.validate_utf8();
    uint64_t hi_acc = 0ULL;

    if (start < safe_end) [[likely]] {
        if constexpr (requires { sink.direct_string_ptr(); }) {
            if (std::string* dstr = sink.direct_string_ptr(); dstr != nullptr && dstr->size() >= 64u) {
                char* const dst = dstr->data();
                for (size_t off = 0; off < 64u; off += 8u) {
                    const uint64_t w = flexser::detail::load_u64_le(start + off);
                    std::memcpy(dst + off, &w, 8u);
                    const uint64_t m = simd::quote_bs_ctrl_mask_u64<static_cast<uint8_t>(QuoteChar)>(w);
                    if (m == 0ULL) [[likely]] {
                        if (chk_u8) hi_acc |= w;
                        continue;
                    }
                    const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                    if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
                    const size_t hit = off + in_w;
                    const char ch = start[hit];
                    if (ch == QuoteChar) [[likely]] {
                        if (chk_u8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                            if (!simd::is_valid_utf8_l1(dst, hit)) [[unlikely]] {
                                return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, true, err);
                            }
                        }
                        if (dstr->size() != hit) [[unlikely]] dstr->resize(hit);
                        cur.set_ptr(start + hit + 1u);
                        return true;
                    }
                    if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                        if (escape::is_allowed_raw_ctrl(static_cast<uint8_t>(ch), Spec.escape_flags)) {
                            return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start + hit, start_raw_off,
                                                                     (hi_acc & 0x8080808080808080ULL) != 0ULL, err);
                        }
                        err = Error{ErrorCode::InvalidSyntax, cur.bom_offset() + start_raw_off + hit,
                                    "unescaped control character inside string"};
                        return false;
                    }
                    const uint8_t umode = !chk_u8 ? 0u : (((hi_acc & 0x8080808080808080ULL) != 0ULL) ? 2u : 1u);
                    const char* after_q = nullptr;
                    size_t eoff = 0;
                    const ErrorCode ec = detail::unescape_quoted_to_string_wide(
                        start, start + hit, cur.end_ptr(), QuoteChar, Spec.escape_flags,
                        umode, true, *dstr, after_q, eoff, cur.base_ptr());
                    if (ec != ErrorCode::Ok) [[unlikely]] {
                        err = Error{ec, cur.bom_offset() + eoff, "invalid quoted string"};
                        return false;
                    }
                    cur.set_ptr(after_q);
                    return true;
                }
                return scan_quoted_cold<Spec, QuoteChar>(
                    cur, sink, start, start + 64u, start_raw_off, (hi_acc & 0x8080808080808080ULL) != 0ULL, err);
            }
        }
        for (size_t off = 0; off < 64u; off += 8u) {
            const uint64_t w = flexser::detail::load_u64_le(start + off);
            const uint64_t m = simd::quote_bs_ctrl_mask_u64<static_cast<uint8_t>(QuoteChar)>(w);
            if (m == 0ULL) [[likely]] {
                if (chk_u8) hi_acc |= w;
                continue;
            }
            const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
            if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
            const size_t hit = off + in_w;
            const char ch = start[hit];
            if (ch == QuoteChar) [[likely]] {
                if (chk_u8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(start, hit)) [[unlikely]] {
                        return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, true, err);
                    }
                }
                cur.set_ptr(start + hit + 1u);
                if constexpr (requires { sink.on_borrowed_string(start, hit, size_t{}, err); }) {
                    return sink.on_borrowed_string(start, hit, cur.bom_offset() + start_raw_off, err);
                } else {
                    return sink.on_string(
                        StringToken{std::string_view(start, hit), StringOrigin::InputBorrowed,
                                    cur.bom_offset() + start_raw_off}, err);
                }
            }
            if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                if (escape::is_allowed_raw_ctrl(static_cast<uint8_t>(ch), Spec.escape_flags)) {
                    return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start + hit, start_raw_off,
                                                             (hi_acc & 0x8080808080808080ULL) != 0ULL, err);
                }
                err = Error{ErrorCode::InvalidSyntax, cur.bom_offset() + start_raw_off + hit,
                            "unescaped control character inside string"};
                return false;
            }
            if constexpr (requires { sink.direct_string_ptr(); }) {
                if (std::string* dstr = sink.direct_string_ptr(); dstr != nullptr) [[likely]] {
                    const bool p_hi = (hi_acc & 0x8080808080808080ULL) != 0ULL;
                    if (dstr->size() < hit + 8u && chk_u8 && p_hi) {
                        if (!simd::is_valid_utf8_l1(start, hit)) [[unlikely]] {
                            return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, true, err);
                        }
                    }
                    const uint8_t umode = !chk_u8 ? 0u : (p_hi ? 2u : 1u);
                    const char* after_q = nullptr;
                    size_t eoff = 0;
                    const ErrorCode ec = detail::unescape_quoted_to_string_wide(
                        start, start + hit, cur.end_ptr(), QuoteChar, Spec.escape_flags,
                        umode, false, *dstr, after_q, eoff, cur.base_ptr());
                    if (ec != ErrorCode::Ok) [[unlikely]] {
                        err = Error{ec, cur.bom_offset() + eoff, "invalid quoted string"};
                        return false;
                    }
                    cur.set_ptr(after_q);
                    return true;
                }
            }
            return scan_quoted_cold<Spec, QuoteChar>(
                cur, sink, start, start + hit, start_raw_off, (hi_acc & 0x8080808080808080ULL) != 0ULL, err);
        }
        return scan_quoted_cold<Spec, QuoteChar>(
            cur, sink, start, start + 64u, start_raw_off, (hi_acc & 0x8080808080808080ULL) != 0ULL, err);
    }
    return scan_quoted_cold<Spec, QuoteChar>(cur, sink, start, start, start_raw_off, false, err);
}

template <QuoteSpec Spec, typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool scan_quoted_with(TextCursor& cur, char quote, Sink& sink, Error& err) {
    if constexpr (!Spec.allow_single_quote) {
        return scan_quoted<Spec, '"'>(cur, sink, err);
    } else {
        return (quote == '"') ? scan_quoted<Spec, '"'>(cur, sink, err)
                              : scan_quoted<Spec, '\''>(cur, sink, err);
    }
}

// Clinger 0-ULP binary64 fast path (`1..7` int digits + `0..8` frac digits, `ri + rf <= 15`).
// Fast-paths 1..4 integer digits with zero digit-count tracking and handles 5..7 digits on fallback.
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
        uint8_t d = static_cast<uint8_t>(*q - '0');
        if (d <= 9u) {
            mant = mant * 10ULL + d; ++q;
            d = static_cast<uint8_t>(*q - '0');
            if (d <= 9u) {
                mant = mant * 10ULL + d; ++q;
                d = static_cast<uint8_t>(*q - '0');
                if (d <= 9u) {
                    mant = mant * 10ULL + d; ++q;
                    if (static_cast<uint8_t>(*q - '0') <= 9u) [[unlikely]] {
                        constexpr uint64_t kZero = 0x3030303030303030ULL;
                        constexpr uint64_t kNine = 0x3939393939393939ULL;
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
        }
    }
    static constexpr double kClingerDiv8[9] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8
    };
    size_t rf = 0u;
    if (*q == '.') [[likely]] {
        ++q;
        const uint64_t wf = flexser::detail::load_u64_le(q);
        constexpr uint64_t kZero = 0x3030303030303030ULL;
        constexpr uint64_t kNine = 0x3939393939393939ULL;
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

    bool neg = false;
    bool non_canonical = false;
    if (*p == '-') {
        neg = true;
        if (++p >= end) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "lone minus in number"};
            return false;
        }
    } else if constexpr (Spec.allow_plus) {
        if (*p == '+') {
            non_canonical = true;
            if (++p >= end) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "lone plus in number"};
                return false;
            }
        }
    }

    if constexpr (Spec.allow_inf_nan) {
        if (static_cast<size_t>(end - p) >= 8u && std::memcmp(p, "Infinity", 8u) == 0 &&
            (p + 8u == end || Spec.stop_lut[static_cast<uint8_t>(p[8])])) {
            cur.set_ptr(p + 8u);
            const double inf_v = neg ? -std::numeric_limits<double>::infinity()
                                     : std::numeric_limits<double>::infinity();
            return sink.on_f64(inf_v, start_off, err);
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
            if (p < end && !Spec.stop_lut[static_cast<uint8_t>(*p)]) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character after hex number"};
                return false;
            }
            if (overflow) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "hex integer overflow"};
                return false;
            }
            cur.set_ptr(p);
            if (neg) {
                constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
                if (uacc > kMaxNeg) {
                    err = Error{ErrorCode::InvalidNumber, start_off, "negative hex integer overflow"};
                    return false;
                }
                const int64_t iv = (uacc == kMaxNeg) ? std::numeric_limits<int64_t>::min()
                                                     : -static_cast<int64_t>(uacc);
                return sink.on_i64(iv, start_off, err);
            }
            if (uacc <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                return sink.on_i64(static_cast<int64_t>(uacc), start_off, err);
            }
            return sink.on_u64(uacc, start_off, err);
        }
    }

    uint64_t mant = 0;
    int sig_digits = 0;
    int32_t exp10 = 0;
    bool truncated = false;
    bool has_int_digits = false;

    if (p < end && *p == '0') {
        has_int_digits = true;
        ++p;
        if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "leading zero in number"};
            return false;
        }
    } else if (p < end && static_cast<uint8_t>(*p - '1') < 9u) {
        has_int_digits = true;
        do {
            const uint8_t d = static_cast<uint8_t>(*p - '0');
            if (sig_digits < 19) {
                mant = mant * 10ULL + d;
                ++sig_digits;
            } else {
                ++exp10;
                if (d != 0u) truncated = true;
            }
            ++p;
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
            const uint8_t d = static_cast<uint8_t>(*p - '0');
            if (mant != 0ULL || d != 0u) {
                if (sig_digits < 19) {
                    mant = mant * 10ULL + d;
                    ++sig_digits;
                    --exp10;
                } else if (d != 0u) {
                    truncated = true;
                }
            } else {
                --exp10;
            }
            ++frac_cnt;
            ++p;
        }
        if (frac_cnt == 0u) {
            if constexpr (!Spec.allow_trailing_dot) {
                err = Error{ErrorCode::InvalidNumber, start_off, "missing digit after decimal point"};
                return false;
            } else {
                if (!has_int_digits) [[unlikely]] {
                    err = Error{ErrorCode::InvalidNumber, start_off, "lone decimal point"};
                    return false;
                }
                non_canonical = true;
            }
        }
    }

    if (p < end && (*p == 'e' || *p == 'E')) {
        is_float = true;
        ++p;
        bool eneg = false;
        if (p < end && (*p == '+' || *p == '-')) { eneg = (*p == '-'); ++p; }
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

    if constexpr (std::is_integral_v<Target> && !std::same_as<Target, bool> && !std::is_void_v<Target>) {
        if (is_float) [[unlikely]] {
            err = Error{ErrorCode::TypeMismatch, start_off, "expected integer, got floating-point number"};
            return false;
        }
        if constexpr (std::is_unsigned_v<Target>) {
            if (neg) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, start_off, "negative integer for unsigned target"};
                return false;
            }
            if (exp10 > 0) [[unlikely]] {
                Target parsed{};
                const char* num_p = (*start == '+') ? (start + 1u) : start;
                const size_t num_n = (*start == '+') ? (tok_len - 1u) : tok_len;
                if (!num::detail::fallback_parse_strict_int<Target>(num_p, num_n, parsed)) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "unsigned integer overflow"};
                    return false;
                }
                cur.set_ptr(p);
                return sink.on_u64(static_cast<uint64_t>(parsed), start_off, err);
            }
            if (mant > static_cast<uint64_t>(std::numeric_limits<Target>::max())) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, start_off, "unsigned integer overflow"};
                return false;
            }
            cur.set_ptr(p);
            return sink.on_u64(mant, start_off, err);
        } else {
            if (exp10 > 0) [[unlikely]] {
                Target parsed{};
                const char* num_p = (*start == '+') ? (start + 1u) : start;
                const size_t num_n = (*start == '+') ? (tok_len - 1u) : tok_len;
                if (!num::detail::fallback_parse_strict_int<Target>(num_p, num_n, parsed)) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "signed integer overflow"};
                    return false;
                }
                cur.set_ptr(p);
                return sink.on_i64(static_cast<int64_t>(parsed), start_off, err);
            }
            constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<Target>::max());
            constexpr uint64_t kMaxNeg =
                static_cast<uint64_t>(-(static_cast<int64_t>(std::numeric_limits<Target>::min() + 1))) + 1ULL;
            if (neg) {
                if (mant > kMaxNeg) [[unlikely]] {
                    err = Error{ErrorCode::TypeMismatch, start_off, "integer underflow"};
                    return false;
                }
                const int64_t iv = (mant == kMaxNeg) ? static_cast<int64_t>(std::numeric_limits<Target>::min())
                                                     : -static_cast<int64_t>(mant);
                cur.set_ptr(p);
                return sink.on_i64(iv, start_off, err);
            }
            if (mant > kMaxPos) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, start_off, "integer overflow"};
                return false;
            }
            cur.set_ptr(p);
            return sink.on_i64(static_cast<int64_t>(mant), start_off, err);
        }
    } else if constexpr (std::is_floating_point_v<Target>) {
        double dval = 0.0;
        if (mant == 0ULL) {
            dval = neg ? -0.0 : 0.0;
        } else if (!num::detail::eisel_lemire_convert(mant, sig_digits, exp10, neg, dval, truncated)) [[unlikely]] {
            std::string norm;
            const char* fp = start;
            size_t fn = tok_len;
            if (non_canonical) {
                if (*fp == '+') { ++fp; --fn; }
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
            } else {
                if (!num::detail::fallback_parse_f64(fp, fn, dval)) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "floating-point overflow"};
                    return false;
                }
            }
        }
        if constexpr (std::same_as<Target, float>) {
            // Exact float tie check when Eisel-Lemire double might sit on a float midpoint:
            const uint64_t dbits = std::bit_cast<uint64_t>(dval);
            const int32_t dexp = static_cast<int32_t>((dbits >> 52) & 0x7FFu) - 1023;
            const uint64_t rem29 = dbits & 0x1FFFFFFFULL;
            if (dexp < -125 || dexp > 127 ||
                (!truncated ? (rem29 == 0x10000000ULL)
                            : (rem29 >= 0x0FFFFFFEULL && rem29 <= 0x10000002ULL))) [[unlikely]] {
                float fv = 0.0f;
                const char* fp = (*start == '+') ? (start + 1u) : start;
                const size_t fn = (*start == '+') ? (tok_len - 1u) : tok_len;
                if (!non_canonical && num::detail::fallback_parse_f32(fp, fn, fv)) {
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
                NumberToken{std::string_view(start, tok_len), start_off, is_float ? NodeKind::Float : NodeKind::Int},
                err);
        }
        if (!is_float && exp10 == 0) {
            if (neg) {
                constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
                if (mant <= kMaxNeg) {
                    const int64_t iv = (mant == kMaxNeg) ? std::numeric_limits<int64_t>::min()
                                                         : -static_cast<int64_t>(mant);
                    return sink.on_i64(iv, start_off, err);
                }
            } else if (mant <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                return sink.on_i64(static_cast<int64_t>(mant), start_off, err);
            } else {
                return sink.on_u64(mant, start_off, err);
            }
        }
        double dval = 0.0;
        if (mant == 0ULL) {
            dval = neg ? -0.0 : 0.0;
        } else if (!num::detail::eisel_lemire_convert(mant, sig_digits, exp10, neg, dval, truncated)) {
            std::string norm(start[0] == '+' ? start + 1 : start, start[0] == '+' ? tok_len - 1 : tok_len);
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
    const char* const safe_end = cur.safe_end_ptr();
    const size_t start_off = cur.offset();

    if constexpr (std::is_integral_v<Target> && !std::same_as<Target, bool> && !std::is_void_v<Target>) {
        if constexpr (std::endian::native == std::endian::little) {
            if (p < safe_end) [[likely]] {
                if (*p == '0' && Spec.stop_lut[static_cast<uint8_t>(p[1])]) {
                    cur.set_ptr(p + 1u);
                    if constexpr (std::is_signed_v<Target>) return sink.on_i64(0, start_off, err);
                    else return sink.on_u64(0ULL, start_off, err);
                }
                if constexpr (std::is_unsigned_v<Target>) {
                    if (static_cast<uint8_t>(*p - '1') < 9u) [[likely]] {
                        const uint64_t wi = flexser::detail::load_u64_le(p);
                        const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
                        if (noni != 0ULL) [[likely]] {
                            const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                            if (Spec.stop_lut[static_cast<uint8_t>(p[r])]) [[likely]] {
                                const uint64_t v = num::detail::swar_parse_1_to_8_digits_le(wi, r);
                                if (v <= static_cast<uint64_t>(std::numeric_limits<Target>::max())) [[likely]] {
                                    cur.set_ptr(p + r);
                                    return sink.on_u64(v, start_off, err);
                                }
                            }
                        } else if constexpr (sizeof(Target) == 8u) {
                            const uint64_t wi2 = flexser::detail::load_u64_le(p + 8u);
                            const uint64_t noni2 = (wi2 | (wi2 - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi2)) & 0x8080808080808080ULL;
                            if (noni2 != 0ULL) [[likely]] {
                                const size_t r2 = static_cast<size_t>(std::countr_zero(noni2) >> 3);
                                if (Spec.stop_lut[static_cast<uint8_t>(p[8u + r2])]) [[likely]] {
                                    const uint64_t v = num::detail::swar_parse_1_to_8_digits_le(wi, 8u) * num::detail::kPow10U64_8[r2] +
                                                       num::detail::swar_parse_1_to_8_digits_le(wi2, r2);
                                    cur.set_ptr(p + 8u + r2);
                                    return sink.on_u64(v, start_off, err);
                                }
                            }
                        }
                    }
                } else {
                    const uint32_t neg = (*p == '-') ? 1u : 0u;
                    if (static_cast<uint8_t>(p[neg] - '1') < 9u) [[likely]] {
                        const uint64_t wi = flexser::detail::load_u64_le(p + neg);
                        const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
                        if (noni != 0ULL) [[likely]] {
                            const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                            if (Spec.stop_lut[static_cast<uint8_t>(p[neg + r])]) [[likely]] {
                                const int64_t v = static_cast<int64_t>(num::detail::swar_parse_1_to_8_digits_le(wi, r));
                                const int64_t sv = neg ? -v : v;
                                if (sv >= static_cast<int64_t>(std::numeric_limits<Target>::min()) &&
                                    sv <= static_cast<int64_t>(std::numeric_limits<Target>::max())) [[likely]] {
                                    cur.set_ptr(p + neg + r);
                                    return sink.on_i64(sv, start_off, err);
                                }
                            }
                        }
                    }
                }
            }
        }
        return scan_number_cold<Spec>(cur, sink, err);
    } else if constexpr ((std::same_as<Target, double> || std::same_as<Target, float>) &&
                         std::numeric_limits<Target>::is_iec559 && FLT_EVAL_METHOD == 0) {
        if constexpr (std::endian::native == std::endian::little) {
            if (p < safe_end) [[likely]] {
                double dval = 0.0;
                if (scan_safe_f64<Spec.stop_lut>(p, dval)) [[likely]] {
                    if constexpr (std::same_as<Target, float>) {
                        if (!std::isfinite(static_cast<float>(dval))) [[unlikely]] {
                            return scan_number_cold<Spec>(cur, sink, err);
                        }
                    }
                    cur.set_ptr(p);
                    return sink.on_f64(dval, start_off, err);
                }
            }
        }
        return scan_number_cold<Spec>(cur, sink, err);
    } else {
        if constexpr (std::endian::native == std::endian::little) {
            if (p < safe_end) [[likely]] {
                constexpr uint64_t kZero = 0x3030303030303030ULL;
                constexpr uint64_t kNine = 0x3939393939393939ULL;
                constexpr uint64_t kHi   = 0x8080808080808080ULL;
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
        return scan_number_cold<Spec>(cur, sink, err);
    }
}

} // namespace flexser::dsl
