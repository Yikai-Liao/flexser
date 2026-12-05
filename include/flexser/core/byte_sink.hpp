// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/byte_sink.hpp — Format-Agnostic Text & Binary `ByteSink`
// ----------------------------------------------------------------------------
// Maintains 64 bytes of writable SIMD tail slack past `end_` and supports both
// text primitives and big/little-endian binary primitives (`put_u8`, `put_be*`).
// ============================================================================

#include "macros.hpp"
#include "numbers.hpp"
#include "simd_scan.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace flexser::detail {

[[nodiscard]] constexpr uint16_t bswap16(uint16_t v) noexcept {
    return static_cast<uint16_t>((v << 8) | (v >> 8));
}
[[nodiscard]] constexpr uint32_t bswap32(uint32_t v) noexcept {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}
[[nodiscard]] constexpr uint64_t bswap64(uint64_t v) noexcept {
    return ((v & 0x00000000000000FFULL) << 56) | ((v & 0x000000000000FF00ULL) << 40) |
           ((v & 0x0000000000FF0000ULL) << 24) | ((v & 0x00000000FF000000ULL) << 8)  |
           ((v & 0x000000FF00000000ULL) >> 8)  | ((v & 0x0000FF0000000000ULL) >> 24) |
           ((v & 0x00FF000000000000ULL) >> 40) | ((v & 0xFF00000000000000ULL) >> 56);
}

class ByteSink {
public:
    static constexpr size_t kSimdSlack = 64u;

    explicit ByteSink(size_t initial_cap = 1024) {
        const size_t cap = initial_cap < 128u ? 128u : initial_cap;
        owned_.resize(cap + kSimdSlack);
        sync_ptrs(0u);
    }

    explicit ByteSink(std::string& target, size_t min_cap = 512)
        : target_(&target) {
        owned_.swap(recycled_buffer());
        const size_t min_total = (min_cap < 128u ? 128u : min_cap) + kSimdSlack;
        const size_t headroom = owned_.capacity() - owned_.size();
        const size_t writable = owned_.size() + (headroom < 128u ? headroom : 128u);
        owned_.resize(writable < min_total ? min_total : writable);
        sync_ptrs(0u);
    }

    ~ByteSink() {
        if (target_) owned_.swap(recycled_buffer());
    }

    ByteSink(const ByteSink&) = delete;
    ByteSink& operator=(const ByteSink&) = delete;

    FLEXSER_AINLINE void ensure(size_t extra) {
        if (static_cast<size_t>(end_ - cur_) < extra) [[unlikely]] {
            grow(extra);
        }
    }

    FLEXSER_AINLINE void put_char(char c) {
        ensure(1u);
        *cur_++ = c;
    }

    FLEXSER_AINLINE void put_u8(uint8_t b) {
        ensure(1u);
        *cur_++ = static_cast<char>(b);
    }

    FLEXSER_AINLINE void put_2chars(char a, char b) {
        ensure(2u);
        cur_[0] = a;
        cur_[1] = b;
        cur_ += 2;
    }

    FLEXSER_AINLINE void put_be16(uint16_t v) {
        ensure(2u);
        const uint16_t w = (std::endian::native == std::endian::little) ? bswap16(v) : v;
        std::memcpy(cur_, &w, 2u);
        cur_ += 2;
    }

    FLEXSER_AINLINE void put_be32(uint32_t v) {
        ensure(4u);
        const uint32_t w = (std::endian::native == std::endian::little) ? bswap32(v) : v;
        std::memcpy(cur_, &w, 4u);
        cur_ += 4;
    }

    FLEXSER_AINLINE void put_be64(uint64_t v) {
        ensure(8u);
        const uint64_t w = (std::endian::native == std::endian::little) ? bswap64(v) : v;
        std::memcpy(cur_, &w, 8u);
        cur_ += 8;
    }

    FLEXSER_AINLINE void put_tag_be16(uint8_t tag, uint16_t v) {
        ensure(3u);
        *cur_++ = static_cast<char>(tag);
        const uint16_t w = (std::endian::native == std::endian::little) ? bswap16(v) : v;
        std::memcpy(cur_, &w, 2u);
        cur_ += 2;
    }

    FLEXSER_AINLINE void put_tag_be32(uint8_t tag, uint32_t v) {
        ensure(5u);
        *cur_++ = static_cast<char>(tag);
        const uint32_t w = (std::endian::native == std::endian::little) ? bswap32(v) : v;
        std::memcpy(cur_, &w, 4u);
        cur_ += 4;
    }

    FLEXSER_AINLINE void put_tag_be64(uint8_t tag, uint64_t v) {
        ensure(9u);
        *cur_++ = static_cast<char>(tag);
        const uint64_t w = (std::endian::native == std::endian::little) ? bswap64(v) : v;
        std::memcpy(cur_, &w, 8u);
        cur_ += 8;
    }

    FLEXSER_AINLINE void put_raw(const char* p, size_t n) {
        if (n == 0) return;
        ensure(n);
        std::memcpy(cur_, p, n);
        cur_ += n;
    }

    FLEXSER_AINLINE void put_bytes(std::span<const std::byte> b) {
        put_raw(reinterpret_cast<const char*>(b.data()), b.size());
    }

    FLEXSER_AINLINE void put_raw_unchecked(const char* p, size_t n) noexcept {
        std::memcpy(cur_, p, n);
        cur_ += n;
    }

    FLEXSER_AINLINE void put_sv(std::string_view sv) {
        put_raw(sv.data(), sv.size());
    }

    FLEXSER_AINLINE void put_spaces(size_t n) {
        if (n == 0) return;
        ensure(n);
        std::memset(cur_, ' ', n);
        cur_ += n;
    }

    FLEXSER_AINLINE void put_u64(uint64_t v) {
        ensure(24u);
        cur_ = num::write_u64_radix100(cur_, v);
    }

    FLEXSER_AINLINE void put_i64(int64_t v) {
        ensure(24u);
        cur_ = num::write_i64_radix100(cur_, v);
    }

    template <num::FloatStyle Style = num::FloatStyle::ForceDecimal,
              num::NonFiniteStyle NfStyle = num::NonFiniteStyle::NullWord,
              std::floating_point T>
    FLEXSER_AINLINE void put_f64(T v) {
        ensure(40u);
        cur_ = num::format_f64_into<Style, NfStyle>(cur_, cur_ + 40, v);
    }

    FLEXSER_AINLINE void put_bool(bool v) {
        ensure(5u);
        if (v) { std::memcpy(cur_, "true", 4);  cur_ += 4; }
        else   { std::memcpy(cur_, "false", 5); cur_ += 5; }
    }

    void put_backslash_escaped(std::string_view sv);

    FLEXSER_AINLINE void put_double_quoted(std::string_view sv) {
        ensure(sv.size() + 4u);
        *cur_++ = '"';
        const size_t hit = simd::copy_json_escaped_fast(sv.data(), sv.size(), cur_);
        cur_ += hit;
        if (hit == sv.size()) [[likely]] {
            *cur_++ = '"';
        } else {
            put_backslash_escaped(sv.substr(hit));
            put_char('"');
        }
    }

    [[nodiscard]] size_t size() const noexcept { return static_cast<size_t>(cur_ - buf_); }
    [[nodiscard]] std::string_view view() const noexcept { return std::string_view(buf_, size()); }
    [[nodiscard]] char* raw_cursor() noexcept { return cur_; }
    [[nodiscard]] char* raw_end() noexcept { return end_; }
    void set_raw_cursor(char* p) noexcept { cur_ = p; }

    [[nodiscard]] std::string to_string() {
        owned_.resize(size());
        return std::move(owned_);
    }

    void finish_into_target() {
        owned_.resize(size());
        target_->swap(owned_);
    }

private:
    static std::string& recycled_buffer();
    void grow(size_t extra);

    void sync_ptrs(size_t used) noexcept {
        buf_ = owned_.data();
        cur_ = buf_ + used;
        end_ = buf_ + (owned_.size() - kSimdSlack);
    }

    std::string owned_{};
    std::string* target_ = nullptr;
    char* buf_ = nullptr;
    char* cur_ = nullptr;
    char* end_ = nullptr;
};

} // namespace flexser::detail
