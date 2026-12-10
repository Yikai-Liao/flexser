// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/attribute.hpp — Stateless Zero-Copy & Arena-Backed Tag Attributes
// ----------------------------------------------------------------------------
// 100% immutable and thread-safe on `const Document`:
//   - Unescaped tags (`>99%`): zero-copy slice scan directly over raw input
//     (`0` parse overhead, `0` heap bytes).
//   - Escaped tags (`<1%`): reads pre-unescaped length-prefixed records from
//     `Document::arena_` (`0` delimiter collisions, `0` `const_cast`, `0` alloc).
// ============================================================================

#include "macros.hpp"
#include "numbers.hpp"
#include "tape.hpp"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string_view>

namespace flexser {

class Attribute {
public:
    constexpr Attribute() noexcept = default;
    constexpr Attribute(std::string_view name, std::string_view val) noexcept
        : name_(name), val_(val), valid_(true) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return valid_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return !valid_; }
    [[nodiscard]] constexpr std::string_view name() const noexcept { return name_; }
    [[nodiscard]] constexpr std::string_view local_name() const noexcept {
        const auto pos = name_.find(':');
        return pos == std::string_view::npos ? name_ : name_.substr(pos + 1u);
    }
    [[nodiscard]] constexpr std::string_view prefix() const noexcept {
        const auto pos = name_.find(':');
        return pos == std::string_view::npos ? std::string_view{} : name_.substr(0, pos);
    }
    [[nodiscard]] constexpr std::string_view value() const noexcept { return val_; }

    template <typename T>
    [[nodiscard]] std::optional<T> try_as() const noexcept {
        if (!valid_) return std::nullopt;
        return num::parse_scalar<T>(val_);
    }

    template <typename T>
    [[nodiscard]] T as(T fallback = T{}) const noexcept {
        return try_as<T>().value_or(fallback);
    }

private:
    std::string_view name_{};
    std::string_view val_{};
    bool valid_ = false;
};

namespace detail {

// Single-authority raw quoted attribute slice scanner shared by `Iterator` and `find`.
[[nodiscard]] inline bool next_raw_quoted_attr(
    const char*& cur, const char* end, std::string_view& out_name, std::string_view& out_val) noexcept {
    const char* p = cur;
    while (p < end && (static_cast<uint8_t>(*p) <= 0x20u || *p == '/')) ++p;
    if (p >= end) { cur = end; return false; }

    const char* ns = p;
    while (p < end && *p != '=' && static_cast<uint8_t>(*p) > 0x20u && *p != '/' && *p != '>') ++p;
    const char* ne = p;
    while (p < end && static_cast<uint8_t>(*p) <= 0x20u) ++p;
    if (p >= end || *p != '=' || ne == ns) { cur = end; return false; }
    ++p; // skip '='
    while (p < end && static_cast<uint8_t>(*p) <= 0x20u) ++p;
    if (p >= end || (*p != '"' && *p != '\'')) { cur = end; return false; }

    const char q = *p++;
    const char* vs = p;
    const char* const ve = static_cast<const char*>(std::memchr(p, q, static_cast<size_t>(end - p)));
    if (!ve) { cur = end; return false; }
    cur = ve + 1;
    out_name = std::string_view(ns, static_cast<size_t>(ne - ns));
    out_val  = std::string_view(vs, static_cast<size_t>(ve - vs));
    return true;
}

} // namespace detail

class AttributeRange {
public:
    constexpr AttributeRange() noexcept = default;

    // Mode 0: Zero-copy raw attribute slice `[raw.data(), raw.data() + raw.size())`
    explicit constexpr AttributeRange(std::string_view raw) noexcept
        : raw_ptr_(raw.data()), raw_len_(static_cast<uint32_t>(raw.size())), is_arena_(false) {}

    // Mode 1: Pre-unescaped length-prefixed records in `StringArena`
    constexpr AttributeRange(const char* arena_base, uint32_t block_off) noexcept
        : raw_ptr_(arena_base), raw_len_(block_off), is_arena_(true) {}

    class Iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = Attribute;
        using difference_type = ptrdiff_t;

        constexpr Iterator() noexcept = default;

        // Raw constructor
        Iterator(const char* cur, const char* end) noexcept
            : cur_(cur), end_(end), is_arena_(false) {
            advance();
        }

        // Arena constructor
        Iterator(const char* arena_base, uint32_t block_off, uint32_t count) noexcept
            : cur_(arena_base), arena_off_(block_off + 4u), rem_(count), is_arena_(true) {
            advance();
        }

        [[nodiscard]] Attribute operator*() const noexcept { return current_; }
        Iterator& operator++() noexcept { advance(); return *this; }
        void operator++(int) noexcept { advance(); }

        [[nodiscard]] bool operator==(const Iterator& o) const noexcept {
            return done_ == o.done_;
        }
        [[nodiscard]] bool operator!=(const Iterator& o) const noexcept { return !(*this == o); }

    private:
        void advance() noexcept {
            if (is_arena_) {
                if (rem_ == 0) { done_ = true; current_ = Attribute{}; return; }
                --rem_;
                const auto rec = detail::step_arena_attr(cur_, arena_off_);
                current_ = Attribute(rec.name, rec.value);
                done_ = false;
                return;
            }
            std::string_view nm, vl;
            if (!detail::next_raw_quoted_attr(cur_, end_, nm, vl)) {
                done_ = true;
                current_ = Attribute{};
                return;
            }
            current_ = Attribute(nm, vl);
            done_ = false;
        }

        const char* cur_ = nullptr;
        const char* end_ = nullptr;
        uint32_t arena_off_ = 0;
        uint32_t rem_ = 0;
        Attribute current_{};
        bool is_arena_ = false;
        bool done_ = true;
    };

    [[nodiscard]] Iterator begin() const noexcept {
        if (!raw_ptr_) return Iterator{};
        if (is_arena_) {
            const uint32_t cnt = detail::read_arena_attr_count(raw_ptr_, raw_len_);
            return cnt == 0 ? Iterator{} : Iterator(raw_ptr_, raw_len_, cnt);
        }
        return raw_len_ == 0 ? Iterator{} : Iterator(raw_ptr_, raw_ptr_ + raw_len_);
    }

    [[nodiscard]] Iterator end() const noexcept { return Iterator{}; }

    [[nodiscard]] Attribute find(std::string_view target_name) const noexcept {
        if (!raw_ptr_) return Attribute{};
        if (is_arena_) {
            const uint32_t cnt = detail::read_arena_attr_count(raw_ptr_, raw_len_);
            uint32_t off = raw_len_ + 4u;
            for (uint32_t i = 0; i < cnt; ++i) {
                const auto rec = detail::step_arena_attr(raw_ptr_, off);
                if (detail::bytes_eq(rec.name, target_name)) {
                    return Attribute(rec.name, rec.value);
                }
            }
            return Attribute{};
        }
        const char* cur = raw_ptr_;
        const char* const e = raw_ptr_ + raw_len_;
        std::string_view nm, vl;
        while (detail::next_raw_quoted_attr(cur, e, nm, vl)) {
            if (detail::bytes_eq(nm, target_name)) {
                return Attribute(nm, vl);
            }
        }
        return Attribute{};
    }

private:
    const char* raw_ptr_ = nullptr;
    uint32_t raw_len_ = 0;
    bool is_arena_ = false;
};

} // namespace flexser
