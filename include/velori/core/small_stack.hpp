// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/small_stack.hpp — Bounded Small-Buffer Container Stack (`SmallStack`)
// ----------------------------------------------------------------------------
// Single authority for parser/writer nesting depth enforcement. Keeps the
// common `<= InlineCap` depth completely on the CPU stack with 0 heap allocs,
// seamlessly spills to `PodBuffer<T>` when `max_depth > InlineCap`, and rejects
// inputs exceeding `max_depth` cleanly without stack buffer overflow.
// ============================================================================

#include "arena.hpp"

#include <cstddef>
#include <cstring>
#include <type_traits>

namespace velori::detail {

template <typename T, size_t InlineCap = 64>
class SmallStack {
    static_assert(std::is_trivially_copyable_v<T>, "SmallStack requires trivially copyable T");
public:
    SmallStack() noexcept : ptr_(inline_) {}

    SmallStack(const SmallStack&) = delete;
    SmallStack& operator=(const SmallStack&) = delete;

    [[nodiscard]] VELORI_AINLINE bool push_checked(const T& item, size_t max_depth) {
        if (size_ >= max_depth) [[unlikely]] return false;
        if (size_ == cap_) [[unlikely]] grow();
        ptr_[size_++] = item;
        return true;
    }

    VELORI_AINLINE void push_unchecked_within_cap(const T& item) {
        if (size_ == cap_) [[unlikely]] grow();
        ptr_[size_++] = item;
    }

    VELORI_AINLINE T pop() noexcept { return ptr_[--size_]; }
    VELORI_AINLINE void pop_n(size_t n) noexcept { size_ -= n; }
    VELORI_AINLINE void clear() noexcept { size_ = 0; }

    [[nodiscard]] VELORI_AINLINE T& back() noexcept { return ptr_[size_ - 1]; }
    [[nodiscard]] VELORI_AINLINE const T& back() const noexcept { return ptr_[size_ - 1]; }
    [[nodiscard]] VELORI_AINLINE T& operator[](size_t i) noexcept { return ptr_[i]; }
    [[nodiscard]] VELORI_AINLINE const T& operator[](size_t i) const noexcept { return ptr_[i]; }
    [[nodiscard]] VELORI_AINLINE size_t size() const noexcept { return size_; }
    [[nodiscard]] VELORI_AINLINE bool empty() const noexcept { return size_ == 0; }

private:
    void grow() {
        const size_t next_cap = cap_ * 2u;
        heap_.reserve(next_cap);
        if (ptr_ == inline_) {
            std::memcpy(heap_.data(), inline_, size_ * sizeof(T));
        }
        ptr_ = heap_.data();
        cap_ = heap_.capacity();
    }

    T inline_[InlineCap];
    PodBuffer<T> heap_;
    T* ptr_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = InlineCap;
};

} // namespace velori::detail
