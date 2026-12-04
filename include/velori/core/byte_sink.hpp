// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/byte_sink.hpp — Format-Agnostic `std::string`-Backed `ByteSink`
// ----------------------------------------------------------------------------
// Maintains 64 bytes of writable SIMD tail slack past `end_` so unmasked 16B/64B
// vector stores execute safely without masked store penalties. Contains ZERO
// format-specific methods; format encoders compose over `ensure`, `raw_cursor`,
// and parameterized backslash/quote helpers.
// ============================================================================

#include "macros.hpp"
#include "numbers.hpp"
#include "simd_scan.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace velori::detail {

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

    VELORI_AINLINE void ensure(size_t extra) {
        if (static_cast<size_t>(end_ - cur_) < extra) [[unlikely]] {
            grow(extra);
        }
    }

    VELORI_AINLINE void put_char(char c) {
        ensure(1u);
        *cur_++ = c;
    }

    VELORI_AINLINE void put_2chars(char a, char b) {
        ensure(2u);
        cur_[0] = a;
        cur_[1] = b;
        cur_ += 2;
    }

    VELORI_AINLINE void put_raw(const char* p, size_t n) {
        if (n == 0) return;
        ensure(n);
        std::memcpy(cur_, p, n);
        cur_ += n;
    }

    VELORI_AINLINE void put_raw_unchecked(const char* p, size_t n) noexcept {
        std::memcpy(cur_, p, n);
        cur_ += n;
    }

    VELORI_AINLINE void put_sv(std::string_view sv) {
        put_raw(sv.data(), sv.size());
    }

    VELORI_AINLINE void put_spaces(size_t n) {
        if (n == 0) return;
        ensure(n);
        std::memset(cur_, ' ', n);
        cur_ += n;
    }

    VELORI_AINLINE void put_u64(uint64_t v) {
        ensure(24u);
        cur_ = num::write_u64_radix100(cur_, v);
    }

    VELORI_AINLINE void put_i64(int64_t v) {
        ensure(24u);
        cur_ = num::write_i64_radix100(cur_, v);
    }

    template <num::FloatStyle Style = num::FloatStyle::ForceDecimal,
              num::NonFiniteStyle NfStyle = num::NonFiniteStyle::NullWord,
              std::floating_point T>
    VELORI_AINLINE void put_f64(T v) {
        ensure(40u);
        cur_ = num::format_f64_into<Style, NfStyle>(cur_, cur_ + 40, v);
    }

    VELORI_AINLINE void put_bool(bool v) {
        ensure(5u);
        if (v) { std::memcpy(cur_, "true", 4);  cur_ += 4; }
        else   { std::memcpy(cur_, "false", 5); cur_ += 5; }
    }

    // Generic C-style backslash-escaped body writer (`\"`, `\\`, `\b\f\n\r\t`, `\u00XX`).
    inline void put_backslash_escaped(std::string_view sv) {
        const char* p = sv.data();
        const size_t len = sv.size();
        size_t pos = 0;
        while (pos < len) {
            const size_t hit = simd::scan_escaped_prefix<false, 0x20u, uint8_t('"'), uint8_t('\\')>(
                p + pos, len - pos, nullptr);
            if (hit > 0) {
                put_raw(p + pos, hit);
                pos += hit;
                if (pos >= len) break;
            }
            ensure(6u);
            const auto uc = static_cast<uint8_t>(p[pos++]);
            switch (uc) {
                case '"':  cur_[0] = '\\'; cur_[1] = '"';  cur_ += 2; break;
                case '\\': cur_[0] = '\\'; cur_[1] = '\\'; cur_ += 2; break;
                case '\b': cur_[0] = '\\'; cur_[1] = 'b';  cur_ += 2; break;
                case '\f': cur_[0] = '\\'; cur_[1] = 'f';  cur_ += 2; break;
                case '\n': cur_[0] = '\\'; cur_[1] = 'n';  cur_ += 2; break;
                case '\r': cur_[0] = '\\'; cur_[1] = 'r';  cur_ += 2; break;
                case '\t': cur_[0] = '\\'; cur_[1] = 't';  cur_ += 2; break;
                default: {
                    static constexpr char kHex[] = "0123456789abcdef";
                    cur_[0] = '\\'; cur_[1] = 'u'; cur_[2] = '0'; cur_[3] = '0';
                    cur_[4] = kHex[uc >> 4]; cur_[5] = kHex[uc & 0x0Fu];
                    cur_ += 6;
                    break;
                }
            }
        }
    }

    VELORI_AINLINE void put_double_quoted(std::string_view sv) {
        ensure(sv.size() + 4u);
        *cur_++ = '"';
        const size_t hit = simd::scan_escaped_prefix<true, 0x20u, uint8_t('"'), uint8_t('\\')>(
            sv.data(), sv.size(), cur_);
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
    static std::string& recycled_buffer() {
        thread_local std::string buffer;
        return buffer;
    }

    void sync_ptrs(size_t used) noexcept {
        buf_ = owned_.data();
        cur_ = buf_ + used;
        end_ = buf_ + (owned_.size() - kSimdSlack);
    }

    void grow(size_t extra) {
        const size_t used = size();
        size_t next_cap = owned_.size() * 2u;
        const size_t needed = used + extra + kSimdSlack + 64u;
        if (next_cap < needed) next_cap = needed;
        owned_.resize(next_cap);
        sync_ptrs(used);
    }

    std::string owned_{};
    std::string* target_ = nullptr;
    char* buf_ = nullptr;
    char* cur_ = nullptr;
    char* end_ = nullptr;
};

} // namespace velori::detail
