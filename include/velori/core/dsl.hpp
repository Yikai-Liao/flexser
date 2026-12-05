// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/dsl.hpp — Lexy-Inspired Composable Deterministic Cursors & Lexical Rules
// ----------------------------------------------------------------------------
// Separates input scanning (`TextCursor`, `ByteCursor`, literal framing,
// quoted-string scanning, and single-pass numeric lexing) from semantic value
// sinks (`ScopedValueSink` in `core/dialect.hpp`).
//
// Zero `<hwy/highway.h>` inclusion in public headers:
//   - Common cases (`< 64B` safe-zone literals, `<= 32B` clean strings,
//     `< 16B` whitespace, SWAR digit runs, Clinger IEEE floats) execute inline
//     in integer/FP registers.
//   - Wide buffers (`>= 32B` strings, escapes, non-ASCII UTF-8 validation,
//     deep indentation blocks) tail-call compiled 64B Highway kernels in
//     `libvelori` (`src/core/core_runtime.cpp`).
// ============================================================================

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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace velori::dsl {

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

namespace detail {

const char* skip_ascii_ws_wide(const char* cur, const char* end) noexcept;

// Scans from `cur` to closing `"`:
//   - If clean unescaped string (including UTF-8!): sets `out_has_escape = false`,
//     `out_close_quote` to `"`, validates UTF-8 when `validate_utf8`, returns `Ok`.
//   - If `\` escape encountered: finds BOTH `out_first_bs` AND `out_close_quote` so
//     `max_decoded_len = out_close_quote - start` is tight (`<= actual raw length`, NEVER remaining doc!).
[[nodiscard]] ErrorCode scan_json_quoted_wide(
    const char* start, const char* cur, const char* end, bool validate_utf8,
    const char*& out_close_quote, const char*& out_first_bs, bool& out_has_escape,
    size_t& out_err_off, const char* base) noexcept;

// Single-pass 16B/64B SIMD copy + RFC 8259 backslash/surrogate unescape over bounded
// `[start .. close_quote)` starting at `first_bs`. If `dst == nullptr`, validates in place.
[[nodiscard]] ErrorCode unescape_json_bounded_wide(
    const char* start, const char* first_bs, const char* close_quote,
    bool validate_utf8, char* dst, size_t& out_written, size_t& out_err_off, const char* base) noexcept;

[[nodiscard]] ErrorCode scan_or_unescape_json_wide(
    const char* start, const char* cur, const char* end,
    bool validate_utf8, bool prefix_has_hi, bool need_output,
    char* stack_buf, size_t stack_cap, std::string& overflow_str,
    const char*& out_data, size_t& out_len, bool& out_escaped,
    const char*& out_after_quote, size_t& out_err_off, const char* base) noexcept;

inline constexpr std::array<uint8_t, 256> kJsonStopLut = []() consteval {
    std::array<uint8_t, 256> t{};
    t[uint8_t(' ')]  = 1u;
    t[uint8_t('\t')] = 1u;
    t[uint8_t('\n')] = 1u;
    t[uint8_t('\r')] = 1u;
    t[uint8_t(',')]  = 1u;
    t[uint8_t('}')]  = 1u;
    t[uint8_t(']')]  = 1u;
    return t;
}();

[[nodiscard]] constexpr bool is_json_ws(char c) noexcept {
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

template <size_t Len>
[[nodiscard]] VELORI_AINLINE bool match_bytes_unchecked(const char* p, const char* pat) noexcept {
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
        return velori::detail::load_u32_le(p) == velori::detail::load_u32_le(pat) &&
               velori::detail::load_u32_le(p + Len - 4u) == velori::detail::load_u32_le(pat + Len - 4u);
    } else if constexpr (Len == 8) {
        return velori::detail::load_u64_le(p) == velori::detail::load_u64_le(pat);
    } else if constexpr (Len <= 16) {
        return velori::detail::load_u64_le(p) == velori::detail::load_u64_le(pat) &&
               velori::detail::load_u64_le(p + Len - 8u) == velori::detail::load_u64_le(pat + Len - 8u);
    } else if constexpr (Len <= 24) {
        return velori::detail::load_u64_le(p) == velori::detail::load_u64_le(pat) &&
               velori::detail::load_u64_le(p + 8u) == velori::detail::load_u64_le(pat + 8u) &&
               velori::detail::load_u64_le(p + Len - 8u) == velori::detail::load_u64_le(pat + Len - 8u);
    } else {
        return std::memcmp(p, pat, Len) == 0;
    }
}

} // namespace detail

// ============================================================================
// 1. `TextCursor` — Safe-Zone Branchless SWAR + Highway Escape-Hatch Cursor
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

    [[nodiscard]] VELORI_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] VELORI_AINLINE bool in_safe_zone() const noexcept { return cur_ < safe_end_; }
    [[nodiscard]] VELORI_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] VELORI_AINLINE size_t offset() const noexcept { return bom_ + static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] VELORI_AINLINE size_t raw_offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] VELORI_AINLINE char peek() const noexcept { return cur_ < end_ ? *cur_ : '\0'; }
    [[nodiscard]] VELORI_AINLINE char peek_unchecked() const noexcept { return *cur_; }
    [[nodiscard]] VELORI_AINLINE const char* ptr() const noexcept { return cur_; }
    [[nodiscard]] VELORI_AINLINE const char* base_ptr() const noexcept { return base_; }
    [[nodiscard]] VELORI_AINLINE const char* safe_end_ptr() const noexcept { return safe_end_; }
    [[nodiscard]] VELORI_AINLINE const char* end_ptr() const noexcept { return end_; }
    [[nodiscard]] VELORI_AINLINE bool validate_utf8() const noexcept { return validate_utf8_; }
    [[nodiscard]] VELORI_AINLINE size_t bom_offset() const noexcept { return bom_; }
    [[nodiscard]] VELORI_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(base_, static_cast<size_t>(end_ - base_));
    }

    VELORI_AINLINE void advance(size_t n = 1u) noexcept { cur_ += n; }
    VELORI_AINLINE void set_ptr(const char* p) noexcept { cur_ = p; }

    [[nodiscard]] VELORI_AINLINE bool consume_if(char c) noexcept {
        if (cur_ < end_ && *cur_ == c) { ++cur_; return true; }
        return false;
    }

    template <size_t Len>
    [[nodiscard]] VELORI_AINLINE bool match_advance_safe(const char* pat) noexcept {
        static_assert(Len <= 64u);
        if (!detail::match_bytes_unchecked<Len>(cur_, pat)) return false;
        cur_ += Len;
        return true;
    }

    template <size_t Len>
    [[nodiscard]] VELORI_AINLINE bool match_advance(const char* pat) noexcept {
        if (in_safe_zone()) [[likely]] return match_advance_safe<Len>(pat);
        if (remaining() < Len || std::memcmp(cur_, pat, Len) != 0) return false;
        cur_ += Len;
        return true;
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
    [[nodiscard]] VELORI_AINLINE uint32_t remaining_depth() const noexcept { return depth_rem_; }

    [[nodiscard]] VELORI_AINLINE bool fail(Error& err, ErrorCode code, const char* msg) const noexcept {
        err = Error{code, offset(), msg};
        return false;
    }

    [[nodiscard]] VELORI_AINLINE bool fail_at(Error& err, ErrorCode code, size_t raw_off, const char* msg) const noexcept {
        err = Error{code, bom_ + raw_off, msg};
        return false;
    }

    VELORI_AINLINE void skip_json_ws() noexcept {
        if (cur_ < end_ && static_cast<uint8_t>(*cur_) > 0x20u) [[likely]] return;
        if (cur_ < safe_end_) {
            if (!detail::is_json_ws(*cur_)) return;
            ++cur_;
            if (static_cast<uint8_t>(*cur_) > 0x20u) return;
            while (cur_ < safe_end_ && velori::detail::load_u64_le(cur_) == 0x2020202020202020ULL) {
                cur_ += 8u;
            }
            if (cur_ < safe_end_ && velori::detail::load_u32_le(cur_) == 0x20202020u) {
                cur_ += 4u;
            }
            while (cur_ < end_ && detail::is_json_ws(*cur_)) ++cur_;
            return;
        }
        while (cur_ < end_ && detail::is_json_ws(*cur_)) ++cur_;
    }

    VELORI_AINLINE void skip_ascii_ws() noexcept {
        while (cur_ < end_ && static_cast<uint8_t>(*cur_) <= 0x20u) ++cur_;
    }

    [[nodiscard]] VELORI_AINLINE size_t find_delim(char target) const noexcept {
        return simd::find_byte_fast(cur_, remaining(), target);
    }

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
    const char* safe_end_ = nullptr;
    const char* end_ = nullptr;
    size_t bom_ = 0;
    uint32_t depth_rem_ = 512;
    bool validate_utf8_ = true;
};

// ============================================================================
// 2. `ByteCursor` — Bounds-Checked Unaligned Big/Little-Endian Binary Cursor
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

    [[nodiscard]] VELORI_AINLINE bool eof() const noexcept { return cur_ >= end_; }
    [[nodiscard]] VELORI_AINLINE bool in_safe_zone() const noexcept { return cur_ < safe_end_; }
    [[nodiscard]] VELORI_AINLINE size_t remaining() const noexcept { return static_cast<size_t>(end_ - cur_); }
    [[nodiscard]] VELORI_AINLINE size_t offset() const noexcept { return static_cast<size_t>(cur_ - base_); }
    [[nodiscard]] VELORI_AINLINE const uint8_t* raw_ptr() const noexcept { return cur_; }
    [[nodiscard]] VELORI_AINLINE const uint8_t* end_ptr() const noexcept { return end_; }
    VELORI_AINLINE void set_raw_ptr(const uint8_t* p) noexcept { cur_ = p; }
    [[nodiscard]] VELORI_AINLINE std::string_view full_view() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(base_), static_cast<size_t>(end_ - base_));
    }

    template <size_t Len>
    [[nodiscard]] VELORI_AINLINE bool match_advance(const char* pat) noexcept {
        if (in_safe_zone()) [[likely]] {
            if (!detail::match_bytes_unchecked<Len>(reinterpret_cast<const char*>(cur_), pat)) return false;
            cur_ += Len;
            return true;
        }
        if (remaining() < Len || std::memcmp(cur_, pat, Len) != 0) return false;
        cur_ += Len;
        return true;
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

    [[nodiscard]] VELORI_AINLINE uint8_t peek_u8() const noexcept { return cur_ < end_ ? *cur_ : 0u; }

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
    const uint8_t* safe_end_ = nullptr;
    const uint8_t* end_ = nullptr;
    uint32_t depth_rem_ = 512;
};

// ============================================================================
// 3. Composable `dsl::` Lexical Rules Over Polymorphic `Sink`
// ============================================================================

template <typename Sink>
[[nodiscard]] VELORI_AINLINE bool scan_json_quoted(TextCursor& cur, Sink& sink, Error& err) {
    const char* const start = cur.ptr();
    const size_t start_raw_off = cur.raw_offset();
    const char* resume = start;
    uint64_t hi_acc = 0ULL;

    if (cur.in_safe_zone()) [[likely]] {
        for (size_t off = 0; off < 64u; off += 8u) {
            const uint64_t w = velori::detail::load_u64_le(start + off);
            const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
            if (m == 0ULL) [[likely]] {
                hi_acc |= w;
                continue;
            }
            const size_t rel = static_cast<size_t>(std::countr_zero(m) >> 3);
            const size_t hit = off + rel;
            if (rel > 0u) hi_acc |= (w << ((8u - rel) * 8u));
            const char ch = start[hit];
            if (ch == '"') [[likely]] {
                if (cur.validate_utf8() && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                    const size_t ok_len = utf8::valid_up_to(std::string_view(start, hit));
                    if (ok_len != hit) [[unlikely]] {
                        err = Error{ErrorCode::InvalidUtf8, cur.bom_offset() + start_raw_off + ok_len,
                                    "invalid UTF-8 in JSON string"};
                        return false;
                    }
                }
                cur.set_ptr(start + hit + 1u);
                return sink.on_string(
                    StringToken{std::string_view(start, hit), StringOrigin::InputBorrowed,
                                cur.bom_offset() + start_raw_off},
                    err);
            }
            if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                err = Error{ErrorCode::InvalidSyntax, cur.bom_offset() + start_raw_off + hit,
                            "unescaped ASCII control character inside JSON string"};
                return false;
            }
            resume = start + hit;
            goto wide_path;
        }
        resume = start + 64u;
    }

wide_path:
    constexpr bool kNeedBytes = !requires(const Sink&) { typename Sink::is_validate_sink_tag; };
    char stack_buf[1024];
    std::string overflow_str;
    const char* out_data = nullptr;
    size_t out_len = 0;
    bool escaped = false;
    const char* after_q = nullptr;
    size_t eoff = 0;
    const ErrorCode ec = detail::scan_or_unescape_json_wide(
        start, resume, cur.end_ptr(), cur.validate_utf8(),
        (hi_acc & 0x8080808080808080ULL) != 0ULL, kNeedBytes,
        stack_buf, sizeof(stack_buf), overflow_str,
        out_data, out_len, escaped, after_q, eoff, cur.base_ptr());
    if (ec != ErrorCode::Ok) [[unlikely]] {
        err = Error{ec, cur.bom_offset() + eoff, "invalid JSON string"};
        return false;
    }
    cur.set_ptr(after_q);
    return sink.on_string(
        StringToken{std::string_view(out_data, out_len),
                    escaped ? StringOrigin::ScratchUnescaped : StringOrigin::InputBorrowed,
                    cur.bom_offset() + start_raw_off},
        err);
}

template <typename Sink>
[[nodiscard]] VELORI_AINLINE bool scan_json_number(TextCursor& cur, Sink& sink, Error& err) {
    using Target = typename Sink::target_type;
    const char* p = cur.ptr();
    const char* const start = p;
    const char* const safe_end = cur.safe_end_ptr();
    const char* const end = cur.end_ptr();
    const size_t start_off = cur.offset();

    if constexpr (std::is_integral_v<Target> && !std::same_as<Target, bool> && !std::is_void_v<Target>) {
        bool neg = false;
        if (*p == '-') {
            if constexpr (std::is_unsigned_v<Target>) {
                err = Error{ErrorCode::TypeMismatch, start_off, "negative integer for unsigned target"};
                return false;
            }
            neg = true;
            if (++p >= end) [[unlikely]] return cur.fail_at(err, ErrorCode::InvalidNumber, static_cast<size_t>(start - cur.base_ptr()), "invalid JSON number");
        }
        const uint8_t d0 = static_cast<uint8_t>(*p - '0');
        if (d0 > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON number"};
            return false;
        }
        uint64_t acc = d0;
        ++p;
        if (d0 == 0u) {
            if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "leading zero in JSON number"};
                return false;
            }
        } else {
            int digits = 1;
            while (p < end) {
                const uint8_t d = static_cast<uint8_t>(*p - '0');
                if (d > 9u) break;
                if (++digits > 19) [[unlikely]] {
                    while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
                    if (p < end && (*p == '.' || *p == 'e' || *p == 'E')) {
                        err = Error{ErrorCode::TypeMismatch, start_off, "expected integer, got float"};
                        return false;
                    }
                    if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) {
                        err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON number"};
                        return false;
                    }
                    Target parsed{};
                    if (!num::detail::fallback_parse_strict_int<Target>(start, static_cast<size_t>(p - start), parsed)) {
                        err = Error{ErrorCode::TypeMismatch, start_off, "integer overflow"};
                        return false;
                    }
                    cur.set_ptr(p);
                    if constexpr (std::is_signed_v<Target>) return sink.on_i64(static_cast<int64_t>(parsed), start_off, err);
                    else return sink.on_u64(static_cast<uint64_t>(parsed), start_off, err);
                }
                acc = acc * 10ULL + d;
                ++p;
            }
        }
        if (p < end && (*p == '.' || *p == 'e' || *p == 'E')) [[unlikely]] {
            if (*p == '.') {
                ++p;
                if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                    err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON fraction"};
                    return false;
                }
                do { ++p; } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
            }
            if (p < end && (*p == 'e' || *p == 'E')) {
                ++p;
                if (p < end && (*p == '+' || *p == '-')) ++p;
                if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                    err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON exponent"};
                    return false;
                }
                do { ++p; } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
            }
            if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON number"};
                return false;
            }
            err = Error{ErrorCode::TypeMismatch, start_off, "expected integer, got floating-point JSON number"};
            return false;
        }
        if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON number"};
            return false;
        }
        cur.set_ptr(p);
        if constexpr (std::is_signed_v<Target>) {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<Target>::max());
            constexpr uint64_t kMaxNeg = static_cast<uint64_t>(-(static_cast<int64_t>(std::numeric_limits<Target>::min() + 1))) + 1ULL;
            if (neg) {
                if (acc > kMaxNeg) [[unlikely]] { err = Error{ErrorCode::TypeMismatch, start_off, "integer underflow"}; return false; }
                const int64_t iv = (acc == kMaxNeg) ? static_cast<int64_t>(std::numeric_limits<Target>::min()) : -static_cast<int64_t>(acc);
                return sink.on_i64(iv, start_off, err);
            }
            if (acc > kMaxPos) [[unlikely]] { err = Error{ErrorCode::TypeMismatch, start_off, "integer overflow"}; return false; }
            return sink.on_i64(static_cast<int64_t>(acc), start_off, err);
        } else {
            if (acc > static_cast<uint64_t>(std::numeric_limits<Target>::max())) [[unlikely]] {
                err = Error{ErrorCode::TypeMismatch, start_off, "unsigned integer overflow"};
                return false;
            }
            return sink.on_u64(acc, start_off, err);
        }
    } else if constexpr ((std::same_as<Target, double> || std::same_as<Target, float>) &&
                         std::numeric_limits<Target>::is_iec559 && FLT_EVAL_METHOD == 0) {
        const bool neg = (*p == '-');
        if (neg && ++p >= end) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON minus"};
            return false;
        }
        const uint8_t d0 = static_cast<uint8_t>(*p - '0');
        if (d0 > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON number"};
            return false;
        }
        uint64_t mant = d0;
        int digits = (d0 != 0u) ? 1 : 0;
        ++p;
        if (d0 == 0u) {
            if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "leading zero in JSON number"};
                return false;
            }
        } else if constexpr (std::endian::native == std::endian::little) {
            if (p < safe_end) [[likely]] {
                uint64_t w = 0;
                std::memcpy(&w, p, 8u);
                constexpr uint64_t kZero = 0x3030303030303030ULL;
                constexpr uint64_t kNine = 0x3939393939393939ULL;
                const uint64_t non = (w | (w - kZero) | (kNine - w)) & 0x8080808080808080ULL;
                const size_t ri = (non == 0ULL) ? 8u : static_cast<size_t>(std::countr_zero(non) >> 3);
                if (ri > 0u) {
                    mant = mant * num::detail::kPow10U64_8[ri] + num::detail::swar_parse_1_to_8_digits_le(w, ri);
                    digits += static_cast<int>(ri);
                    p += ri;
                }
                if (ri == 8u) [[unlikely]] {
                    while (p < end) {
                        const uint8_t d = static_cast<uint8_t>(*p - '0');
                        if (d > 9u) break;
                        if (digits < 19) [[likely]] { mant = mant * 10ULL + d; ++digits; ++p; }
                        else goto slow_float_scan;
                    }
                }
            } else {
                while (p < end) {
                    const uint8_t d = static_cast<uint8_t>(*p - '0');
                    if (d > 9u) break;
                    if (digits < 19) [[likely]] { mant = mant * 10ULL + d; ++digits; ++p; }
                    else goto slow_float_scan;
                }
            }
        } else {
            while (p < end) {
                const uint8_t d = static_cast<uint8_t>(*p - '0');
                if (d > 9u) break;
                if (digits < 19) [[likely]] { mant = mant * 10ULL + d; ++digits; ++p; }
                else goto slow_float_scan;
            }
        }
        {
            int32_t exp10 = 0;
            if (p < end && *p == '.') {
                ++p;
                bool frac_done = false;
                if constexpr (std::endian::native == std::endian::little) {
                    if (p < safe_end && digits <= 10) [[likely]] {
                        uint64_t wf = 0;
                        std::memcpy(&wf, p, 8u);
                        constexpr uint64_t kZero = 0x3030303030303030ULL;
                        constexpr uint64_t kNine = 0x3939393939393939ULL;
                        const uint64_t nonf = (wf | (wf - kZero) | (kNine - wf)) & 0x8080808080808080ULL;
                        const size_t rf = (nonf == 0ULL) ? 8u : static_cast<size_t>(std::countr_zero(nonf) >> 3);
                        if (rf == 0u) [[unlikely]] {
                            err = Error{ErrorCode::InvalidNumber, start_off, "missing digit after decimal point"};
                            return false;
                        }
                        if (rf < 8u) [[likely]] {
                            mant = mant * num::detail::kPow10U64_8[rf] +
                                   num::detail::swar_parse_1_to_8_digits_le(wf, rf);
                            digits += static_cast<int>(rf);
                            exp10 = -static_cast<int32_t>(rf);
                            p += rf;
                            frac_done = true;
                        } else {
                            mant = mant * 100000000ULL + num::detail::swar_parse_1_to_8_digits_le(wf, 8u);
                            digits += 8;
                            p += 8u;
                            const char* const frac_start = p - 8u;
                            while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) {
                                if (digits < 19) { mant = mant * 10ULL + static_cast<uint8_t>(*p - '0'); ++digits; ++p; }
                                else goto slow_float_scan;
                            }
                            exp10 = -static_cast<int32_t>(p - frac_start);
                            frac_done = true;
                        }
                    }
                }
                if (!frac_done) {
                    if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) [[unlikely]] {
                        err = Error{ErrorCode::InvalidNumber, start_off, "missing digit after decimal point"};
                        return false;
                    }
                    const char* const frac_start = p;
                    do {
                        const uint8_t d = static_cast<uint8_t>(*p - '0');
                        if (digits < 19) [[likely]] {
                            mant = mant * 10ULL + d;
                            if (mant != 0ULL) ++digits;
                            ++p;
                        } else {
                            goto slow_float_scan;
                        }
                    } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
                    exp10 = -static_cast<int32_t>(p - frac_start);
                }
            }
            if (p < end && (*p == 'e' || *p == 'E')) [[unlikely]] {
                ++p;
                bool eneg = false;
                if (p < end && (*p == '+' || *p == '-')) { eneg = (*p == '-'); ++p; }
                if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                    err = Error{ErrorCode::InvalidNumber, start_off, "invalid JSON exponent"};
                    return false;
                }
                int32_t eacc = 0;
                do {
                    if (eacc < 100000) eacc = eacc * 10 + (*p - '0');
                    ++p;
                } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
                exp10 += eneg ? -eacc : eacc;
            }
            if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON number"};
                return false;
            }
            cur.set_ptr(p);
            double dval = 0.0;
            if (mant == 0ULL) {
                dval = neg ? -0.0 : 0.0;
            } else if (!num::detail::eisel_lemire_convert(mant, digits, exp10, neg, dval, false)) [[unlikely]] {
                if (!num::detail::fallback_parse_f64(start, static_cast<size_t>(p - start), dval)) {
                    err = Error{ErrorCode::TypeMismatch, start_off, "floating-point overflow"};
                    return false;
                }
            }
            if constexpr (std::same_as<Target, float>) {
                if (!std::isfinite(static_cast<float>(dval))) [[unlikely]] {
                    err = Error{ErrorCode::TypeMismatch, start_off, "float overflow"};
                    return false;
                }
            }
            return sink.on_f64(dval, start_off, err);
        }

    slow_float_scan:
        p = start;
        if (*p == '-') ++p;
        while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        if (p < end && *p == '.') {
            ++p;
            if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid fraction"};
                return false;
            }
            while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            ++p;
            if (p < end && (*p == '+' || *p == '-')) ++p;
            if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                err = Error{ErrorCode::InvalidNumber, start_off, "invalid exponent"};
                return false;
            }
            while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }
        if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON number"};
            return false;
        }
        Target parsed{};
        if (!num::detail::read_strict_number<Target>(std::string_view(start, static_cast<size_t>(p - start)), parsed)) {
            err = Error{ErrorCode::TypeMismatch, start_off, "floating-point out of range"};
            return false;
        }
        cur.set_ptr(p);
        return sink.on_f64(static_cast<double>(parsed), start_off, err);
    } else {
        if (*p == '-') {
            if (++p >= end) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "lone minus in JSON"};
                return false;
            }
        }
        const uint8_t d0 = static_cast<uint8_t>(*p - '0');
        if (d0 > 9u) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "expected digit in JSON number"};
            return false;
        }
        ++p;
        if (d0 == 0u) {
            if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) [[unlikely]] {
                err = Error{ErrorCode::InvalidNumber, start_off, "leading zero in JSON number"};
                return false;
            }
        } else if (p < safe_end) [[likely]] {
            size_t r = num::detail::swar_digit_run8(p);
            p += r;
            if (r == 8u) [[unlikely]] {
                while (p < safe_end) { r = num::detail::swar_digit_run8(p); p += r; if (r < 8u) break; }
                while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
            }
        } else {
            while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }

        NodeKind kind = NodeKind::Int;
        if (p < end && *p == '.') {
            kind = NodeKind::Float;
            ++p;
            if (p < safe_end) [[likely]] {
                size_t rf = num::detail::swar_digit_run8(p);
                if (rf == 0u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidNumber, start_off, "missing fraction digits"};
                    return false;
                }
                p += rf;
                if (rf == 8u) [[unlikely]] {
                    while (p < safe_end) { rf = num::detail::swar_digit_run8(p); p += rf; if (rf < 8u) break; }
                    while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
                }
            } else {
                if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                    err = Error{ErrorCode::InvalidNumber, start_off, "missing fraction digits"};
                    return false;
                }
                do { ++p; } while (p < end && static_cast<uint8_t>(*p - '0') <= 9u);
            }
        }
        if (p < end && (*p == 'e' || *p == 'E')) [[unlikely]] {
            kind = NodeKind::Float;
            ++p;
            if (p < end && (*p == '+' || *p == '-')) ++p;
            if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) {
                err = Error{ErrorCode::InvalidNumber, start_off, "missing exponent digits"};
                return false;
            }
            ++p;
            while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
        }
        if (p < end && !detail::kJsonStopLut[static_cast<uint8_t>(*p)]) [[unlikely]] {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON number"};
            return false;
        }
        cur.set_ptr(p);
        return sink.on_number(NumberToken{std::string_view(start, static_cast<size_t>(p - start)), start_off, kind}, err);
    }
}

} // namespace velori::dsl
