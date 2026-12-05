// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/small_stack.hpp — Bounded Zero-Init-Free Small-Buffer Stack (`SmallStack`)
// ----------------------------------------------------------------------------
// Single authority for parser/writer nesting depth enforcement. Uses raw
// uninitialized storage for `InlineCap` slots so construction is O(1) (`0` bytes
// zeroed on stack entry), spills to `PodBuffer<T>` when `max_depth > InlineCap`,
// and rejects inputs exceeding `max_depth` cleanly without stack overflow.
// ============================================================================

#include "arena.hpp"

#include <cstddef>
#include <cstring>
#include <new>
#include <type_traits>

namespace flexser::detail {

template <typename T, size_t InlineCap = 64>
class SmallStack {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
                  "SmallStack requires trivially copyable & destructible T");
public:
    SmallStack() noexcept : ptr_(reinterpret_cast<T*>(raw_inline_)) {}

    SmallStack(const SmallStack&) = delete;
    SmallStack& operator=(const SmallStack&) = delete;

    [[nodiscard]] FLEXSER_AINLINE bool push_checked(const T& item, size_t max_depth) {
        if (size_ >= max_depth) [[unlikely]] return false;
        if (size_ == cap_) [[unlikely]] grow();
        new (ptr_ + size_++) T(item);
        return true;
    }

    FLEXSER_AINLINE void push_unchecked_within_cap(const T& item) {
        if (size_ == cap_) [[unlikely]] grow();
        new (ptr_ + size_++) T(item);
    }

    [[nodiscard]] FLEXSER_AINLINE T* push_uninit_checked(size_t max_depth) {
        if (size_ >= max_depth) [[unlikely]] return nullptr;
        if (size_ == cap_) [[unlikely]] grow();
        return new (ptr_ + size_++) T;
    }

    FLEXSER_AINLINE T pop() noexcept { return ptr_[--size_]; }
    FLEXSER_AINLINE void pop_n(size_t n) noexcept { size_ -= n; }
    FLEXSER_AINLINE void clear() noexcept { size_ = 0; }

    [[nodiscard]] FLEXSER_AINLINE T& back() noexcept { return ptr_[size_ - 1]; }
    [[nodiscard]] FLEXSER_AINLINE const T& back() const noexcept { return ptr_[size_ - 1]; }
    [[nodiscard]] FLEXSER_AINLINE T& operator[](size_t i) noexcept { return ptr_[i]; }
    [[nodiscard]] FLEXSER_AINLINE const T& operator[](size_t i) const noexcept { return ptr_[i]; }
    [[nodiscard]] FLEXSER_AINLINE size_t size() const noexcept { return size_; }
    [[nodiscard]] FLEXSER_AINLINE bool empty() const noexcept { return size_ == 0; }

private:
    void grow() {
        const size_t next_cap = cap_ * 2u;
        heap_.reserve(next_cap);
        if (ptr_ == reinterpret_cast<T*>(raw_inline_)) {
            std::memcpy(heap_.data(), raw_inline_, size_ * sizeof(T));
        }
        ptr_ = heap_.data();
        cap_ = heap_.capacity();
    }

    alignas(T) unsigned char raw_inline_[InlineCap * sizeof(T)];
    PodBuffer<T> heap_;
    T* ptr_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = InlineCap;
};

} // namespace flexser::detail
