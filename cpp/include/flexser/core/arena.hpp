// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/arena.hpp — Contiguous Uninitialized Buffers (`StringArena`, `PodBuffer`)
// ----------------------------------------------------------------------------
// Eliminates `std::vector` zero-initialization tax on hot parse paths while
// keeping RAII ownership and consistent OOM failure semantics.
// ============================================================================

#include "macros.hpp"

#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser {

namespace detail {
[[noreturn]] inline void fail_oom() {
#if FLEXSER_HAS_EXCEPTIONS
    throw std::bad_alloc();
#else
    std::abort();
#endif
}
} // namespace detail

class StringArena {
public:
    StringArena() noexcept = default;
    ~StringArena() noexcept { if (buf_) std::free(buf_); }

    StringArena(const StringArena&) = delete;
    StringArena& operator=(const StringArena&) = delete;

    StringArena(StringArena&& o) noexcept
        : buf_(std::exchange(o.buf_, nullptr)),
          size_(std::exchange(o.size_, 0)),
          cap_(std::exchange(o.cap_, 0)) {}

    StringArena& operator=(StringArena&& o) noexcept {
        if (this != &o) {
            if (buf_) std::free(buf_);
            buf_ = std::exchange(o.buf_, nullptr);
            size_ = std::exchange(o.size_, 0);
            cap_ = std::exchange(o.cap_, 0);
        }
        return *this;
    }

    void clear() noexcept { size_ = 0; }

    void shrink_if_huge(size_t max_cap_bytes) noexcept {
        if (cap_ > max_cap_bytes) {
            std::free(buf_);
            buf_ = nullptr;
            size_ = 0;
            cap_ = 0;
        }
    }

    void reserve(size_t new_cap) {
        if (new_cap <= cap_) return;
        size_t target = cap_ == 0 ? 16384u : cap_ * 2u;
        if (target < new_cap) target = new_cap;
        auto* p = static_cast<char*>(std::realloc(buf_, target));
        if (!p) [[unlikely]] detail::fail_oom();
        buf_ = p;
        cap_ = target;
    }

    [[nodiscard]] char* alloc_raw(size_t n) {
        if (size_ + n > cap_) [[unlikely]] {
            reserve(size_ + n);
        }
        char* dst = buf_ + size_;
        size_ += n;
        return dst;
    }

    [[nodiscard]] char* alloc_raw(size_t n, uint32_t& out_offset) {
        const size_t offset = size_;
        char* dst = alloc_raw(n);
        out_offset = static_cast<uint32_t>(offset);
        return dst;
    }

    // Relocates a live slice at `io_offset` (`used_len` valid bytes) into a fresh
    // `new_cap`-byte region, copying from the post-realloc base so callers never
    // dereference a stale pre-realloc `char*`.
    [[nodiscard]] char* realloc_slice(uint32_t& io_offset, size_t used_len, size_t new_cap) {
        const uint32_t old_off = io_offset;
        uint32_t new_off = 0;
        char* nb = alloc_raw(new_cap, new_off);
        if (used_len > 0u) std::memcpy(nb, buf_ + old_off, used_len);
        io_offset = new_off;
        return nb;
    }

    void commit_used(size_t offset, size_t actual_len) noexcept {
        size_ = offset + actual_len;
    }

    [[nodiscard]] uint32_t append(std::string_view sv) {
        uint32_t off = 0;
        char* dst = alloc_raw(sv.size(), off);
        if (!sv.empty()) std::memcpy(dst, sv.data(), sv.size());
        return off;
    }

    [[nodiscard]] std::string_view view(uint32_t offset, uint32_t len) const noexcept {
        return std::string_view(buf_ + offset, len);
    }

    [[nodiscard]] char* base() noexcept { return buf_; }
    [[nodiscard]] const char* base() const noexcept { return buf_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] size_t capacity() const noexcept { return cap_; }

private:
    char* buf_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

template <typename T>
class PodBuffer {
    static_assert(std::is_trivially_copyable_v<T>, "PodBuffer requires trivially copyable T");
public:
    PodBuffer() noexcept = default;
    ~PodBuffer() noexcept { if (data_) std::free(data_); }

    PodBuffer(const PodBuffer&) = delete;
    PodBuffer& operator=(const PodBuffer&) = delete;

    PodBuffer(PodBuffer&& o) noexcept
        : data_(std::exchange(o.data_, nullptr)),
          size_(std::exchange(o.size_, 0)),
          cap_(std::exchange(o.cap_, 0)) {}

    PodBuffer& operator=(PodBuffer&& o) noexcept {
        if (this != &o) {
            if (data_) std::free(data_);
            data_ = std::exchange(o.data_, nullptr);
            size_ = std::exchange(o.size_, 0);
            cap_ = std::exchange(o.cap_, 0);
        }
        return *this;
    }

    void clear() noexcept { size_ = 0; }

    void shrink_if_huge(size_t max_retained_elems) noexcept {
        if (cap_ > max_retained_elems) {
            std::free(data_);
            data_ = nullptr;
            size_ = 0;
            cap_ = 0;
        }
    }

    void reserve(size_t new_cap) {
        if (new_cap <= cap_) return;
        size_t target = cap_ == 0 ? 256u : cap_ + (cap_ >> 1) + 64u;
        if (target < new_cap) target = new_cap;
        auto* p = static_cast<T*>(std::realloc(data_, target * sizeof(T)));
        if (!p) [[unlikely]] detail::fail_oom();
        data_ = p;
        cap_ = target;
    }

    FLEXSER_AINLINE void ensure_extra(size_t extra) {
        if (size_ + extra > cap_) [[unlikely]] {
            reserve(size_ + extra);
        }
    }

    FLEXSER_AINLINE uint32_t push_back(const T& item) {
        if (size_ == cap_) [[unlikely]] reserve(size_ + 1u);
        const auto idx = static_cast<uint32_t>(size_++);
        data_[idx] = item;
        return idx;
    }

    FLEXSER_AINLINE void set_size(size_t n) noexcept { size_ = n; }

    [[nodiscard]] FLEXSER_AINLINE T& operator[](size_t i) noexcept { return data_[i]; }
    [[nodiscard]] FLEXSER_AINLINE const T& operator[](size_t i) const noexcept { return data_[i]; }
    [[nodiscard]] FLEXSER_AINLINE T* data() noexcept { return data_; }
    [[nodiscard]] FLEXSER_AINLINE const T* data() const noexcept { return data_; }
    [[nodiscard]] FLEXSER_AINLINE size_t size() const noexcept { return size_; }
    [[nodiscard]] FLEXSER_AINLINE size_t capacity() const noexcept { return cap_; }
    [[nodiscard]] FLEXSER_AINLINE bool empty() const noexcept { return size_ == 0; }

private:
    T* data_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

} // namespace flexser
