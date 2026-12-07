// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/columnar.hpp — Format-Agnostic Reflected SoA Batch & Zero-Copy View
// ============================================================================

#include "arena.hpp"
#include "macros.hpp"
#include "reflect.hpp"
#include "result.hpp"
#include "serde.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace flexser::core::columnar {

namespace detail {

template <typename V> struct UnwrapOptionalHelper { using type = V; };
template <typename U> struct UnwrapOptionalHelper<std::optional<U>> { using type = U; };

template <typename RawFieldT>
struct FieldTraits {
    using Outer = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<RawFieldT&>()))>;
    static constexpr bool kNullable = reflect::is_optional_v<Outer>;
    using T = typename UnwrapOptionalHelper<Outer>::type;

    static constexpr bool kIsBool   = std::same_as<T, bool>;
    static constexpr bool kIsString = std::same_as<T, std::string> || std::same_as<T, std::string_view>;
    static constexpr bool kIsBytes  = reflect::is_byte_span_v<T> || reflect::is_byte_vector_v<T>;
    static constexpr bool kIsPodNum = !kIsBool && std::is_arithmetic_v<T>;

    static_assert(kIsBool || kIsString || kIsBytes || kIsPodNum,
                  "Arrow RecordBatch supports arithmetic scalars, bool, string/string_view, bytes, and std::optional thereof");

    [[nodiscard]] static consteval const char* format_str() noexcept {
        if constexpr (kIsBool) return "b";
        else if constexpr (kIsString) return "u";
        else if constexpr (kIsBytes)  return "z";
        else if constexpr (std::same_as<T, int8_t>)   return "c";
        else if constexpr (std::same_as<T, uint8_t>)  return "C";
        else if constexpr (std::same_as<T, int16_t>)  return "s";
        else if constexpr (std::same_as<T, uint16_t>) return "S";
        else if constexpr (std::same_as<T, int32_t>)  return "i";
        else if constexpr (std::same_as<T, uint32_t>) return "I";
        else if constexpr (std::is_signed_v<T> && sizeof(T) == 8)   return "l";
        else if constexpr (std::is_unsigned_v<T> && sizeof(T) == 8) return "L";
        else if constexpr (std::same_as<T, float>)    return "f";
        else if constexpr (std::same_as<T, double>)   return "g";
    }
};

[[nodiscard]] FLEXSER_AINLINE bool get_bit(const uint8_t* bitmap, size_t i) noexcept {
    return ((bitmap[i >> 3] >> (i & 7u)) & 1u) != 0u;
}

FLEXSER_AINLINE void set_bit(PodBuffer<uint8_t>& bitmap, size_t row_idx, bool v) {
    const size_t byte_idx = row_idx >> 3;
    if (byte_idx >= bitmap.size()) {
        bitmap.ensure_extra(1u);
        bitmap.data()[byte_idx] = 0u;
        bitmap.set_size(byte_idx + 1u);
    }
    if (v) bitmap[byte_idx] |= static_cast<uint8_t>(1u << (row_idx & 7u));
}

template <typename RawFieldT>
struct ColumnStorage {
    using Traits = FieldTraits<RawFieldT>;
    using T = typename Traits::T;

    PodBuffer<uint8_t> validity;
    int64_t null_count = 0;

    using Buf1Elem = std::conditional_t<Traits::kIsBool, uint8_t,
                     std::conditional_t<Traits::kIsString || Traits::kIsBytes, int32_t, T>>;
    PodBuffer<Buf1Elem> values_or_offsets;
    StringArena byte_data;
    const void* exported_bufs[3]{nullptr, nullptr, nullptr};

    void reserve_rows(size_t n) {
        if constexpr (Traits::kIsBool) {
            values_or_offsets.reserve((n + 7u) >> 3);
        } else if constexpr (Traits::kIsString || Traits::kIsBytes) {
            values_or_offsets.reserve(n + 1u);
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            byte_data.reserve(n * 12u + 64u);
        } else {
            values_or_offsets.reserve(n);
        }
    }

    FLEXSER_AINLINE void append_non_null(const T& val, size_t row_idx) {
        if (null_count > 0) [[unlikely]] set_bit(validity, row_idx, true);
        if constexpr (Traits::kIsBool) {
            set_bit(values_or_offsets, row_idx, val);
        } else if constexpr (Traits::kIsString || Traits::kIsBytes) {
            const std::string_view sv(reinterpret_cast<const char*>(val.data()), val.size());
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            if (!sv.empty()) (void)byte_data.append(sv);
            (void)values_or_offsets.push_back(static_cast<int32_t>(byte_data.size()));
        } else {
            (void)values_or_offsets.push_back(val);
        }
    }

    void append_null(size_t row_idx) {
        if (null_count == 0 && row_idx > 0u) {
            const size_t prev_bytes = (row_idx + 7u) >> 3;
            validity.reserve(prev_bytes + 8u);
            std::memset(validity.data(), 0xFF, prev_bytes);
            if ((row_idx & 7u) != 0u) {
                validity.data()[prev_bytes - 1u] = static_cast<uint8_t>((1u << (row_idx & 7u)) - 1u);
            }
            validity.set_size(prev_bytes);
        }
        set_bit(validity, row_idx, false);
        ++null_count;
        if constexpr (Traits::kIsBool) {
            set_bit(values_or_offsets, row_idx, false);
        } else if constexpr (Traits::kIsString || Traits::kIsBytes) {
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            (void)values_or_offsets.push_back(static_cast<int32_t>(byte_data.size()));
        } else {
            (void)values_or_offsets.push_back(T{});
        }
    }

    template <typename FieldRef>
    FLEXSER_AINLINE void append_field(const FieldRef& raw_f, size_t row_idx) {
        const auto& f = serde::detail::unwrap_all(raw_f);
        if constexpr (Traits::kNullable) {
            if (f.has_value()) append_non_null(*f, row_idx);
            else append_null(row_idx);
        } else {
            append_non_null(f, row_idx);
        }
    }

    template <typename CArrayT>
    void populate_c_array(CArrayT& out, int64_t num_rows) noexcept {
        exported_bufs[0] = (null_count > 0) ? validity.data() : nullptr;
        if constexpr (Traits::kIsString || Traits::kIsBytes) {
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            exported_bufs[1] = values_or_offsets.data();
            exported_bufs[2] = byte_data.base();
            out.n_buffers = 3;
        } else {
            exported_bufs[1] = values_or_offsets.data();
            out.n_buffers = 2;
        }
        out.length = num_rows;
        out.null_count = null_count;
        out.offset = 0;
        out.n_children = 0;
        out.buffers = exported_bufs;
        out.children = nullptr;
        out.dictionary = nullptr;
        out.release = [](CArrayT* a) noexcept { a->release = nullptr; };
        out.private_data = nullptr;
    }
};

template <typename Tup, typename Seq>
struct ColumnsTuple;

template <typename Tup, size_t... Is>
struct ColumnsTuple<Tup, std::index_sequence<Is...>> {
    using type = std::tuple<ColumnStorage<std::tuple_element_t<Is, Tup>>...>;
};

} // namespace detail

template <reflect::ReflectableAggregate StructT>
class RecordBatch {
public:
    static constexpr size_t kNumColumns = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;
    using StorageTuple = typename detail::ColumnsTuple<TupleT, std::make_index_sequence<kNumColumns>>::type;

    void reserve(size_t n_rows) {
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (std::get<Is>(cols_).reserve_rows(n_rows), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

    void append(const StructT& row) {
        const auto refs = reflect::detail::tie_fields<kNumColumns>(row);
        const size_t r = length_++;
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (std::get<Is>(cols_).append_field(std::get<Is>(refs), r), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

    void append_rows(std::span<const StructT> rows) {
        if (rows.empty()) return;
        const size_t base_r = length_, count = rows.size();
        reserve(base_r + count);
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            auto append_col = [&]<size_t I>() {
                auto& col = std::get<I>(cols_);
                using Traits = typename std::remove_reference_t<decltype(col)>::Traits;
                if constexpr (Traits::kIsPodNum && !Traits::kNullable) {
                    col.values_or_offsets.ensure_extra(count);
                    auto* __restrict dst = col.values_or_offsets.data() + base_r;
                    for (size_t k = 0; k < count; ++k) {
                        dst[k] = serde::detail::unwrap_all(std::get<I>(reflect::detail::tie_fields<kNumColumns>(rows[k])));
                    }
                    col.values_or_offsets.set_size(base_r + count);
                } else {
                    for (size_t k = 0; k < count; ++k) {
                        col.append_field(std::get<I>(reflect::detail::tie_fields<kNumColumns>(rows[k])), base_r + k);
                    }
                }
            };
            (append_col.template operator()<Is>(), ...);
        }(std::make_index_sequence<kNumColumns>{});
        length_ += count;
    }

    [[nodiscard]] static RecordBatch from_rows(std::span<const StructT> rows) {
        RecordBatch batch;
        batch.append_rows(rows);
        return batch;
    }

    [[nodiscard]] size_t num_rows() const noexcept { return length_; }
    [[nodiscard]] size_t size() const noexcept { return length_; }
    [[nodiscard]] constexpr size_t num_columns() const noexcept { return kNumColumns; }
    [[nodiscard]] StorageTuple& columns() noexcept { return cols_; }
    [[nodiscard]] const StorageTuple& columns() const noexcept { return cols_; }

private:
    StorageTuple cols_{};
    size_t length_ = 0;
};

template <reflect::ReflectableAggregate StructT>
class RecordBatchView {
public:
    static constexpr size_t kNumColumns = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;

    struct BoundCol {
        const uint8_t* validity = nullptr;
        int64_t null_count = 0;
        const void* buf1 = nullptr;
        const char* buf2 = nullptr;
        size_t base_offset = 0;
        bool is_large_offset = false;
    };
    using BoundColumn = BoundCol;

    [[nodiscard]] size_t num_rows() const noexcept { return length_; }
    [[nodiscard]] constexpr size_t num_columns() const noexcept { return kNumColumns; }

    template <size_t ColIdx>
    [[nodiscard]] auto column_span() const noexcept {
        using Traits = detail::FieldTraits<std::tuple_element_t<ColIdx, TupleT>>;
        static_assert(Traits::kIsPodNum, "column_span<ColIdx>() requires a fixed-width numeric column");
        const BoundCol& c = cols_[ColIdx];
        return std::span<const typename Traits::T>(
            static_cast<const typename Traits::T*>(c.buf1) + c.base_offset, length_);
    }

    template <size_t ColIdx>
    [[nodiscard]] FLEXSER_AINLINE bool is_null(size_t row) const noexcept {
        const BoundCol& c = cols_[ColIdx];
        return c.validity != nullptr && c.null_count != 0 && !detail::get_bit(c.validity, c.base_offset + row);
    }

    template <size_t ColIdx>
    [[nodiscard]] FLEXSER_AINLINE std::string_view string_at(size_t row) const noexcept {
        const BoundCol& c = cols_[ColIdx];
        const size_t idx = c.base_offset + row;
        if (!c.is_large_offset) [[likely]] {
            const auto* offs = static_cast<const int32_t*>(c.buf1);
            return std::string_view(c.buf2 + offs[idx], static_cast<size_t>(offs[idx + 1u] - offs[idx]));
        }
        const auto* offs = static_cast<const int64_t*>(c.buf1);
        return std::string_view(c.buf2 + offs[idx], static_cast<size_t>(offs[idx + 1u] - offs[idx]));
    }

    [[nodiscard]] StructT row(size_t r) const {
        StructT out{};
        [&]<size_t... Is>(std::index_sequence<Is...>) { (read_cell<Is>(r, out), ...); }(std::make_index_sequence<kNumColumns>{});
        return out;
    }

    void materialize_into(std::vector<StructT>& out) const {
        out.clear();
        out.resize(length_);
        if (length_ == 0) return;
        StructT* __restrict rows = out.data();
        const size_t n = length_;
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            auto scatter_col = [&]<size_t I>() {
                using Traits = detail::FieldTraits<std::tuple_element_t<I, TupleT>>;
                using T = typename Traits::T;
                const BoundCol& c = cols_[I];
                if constexpr (Traits::kIsPodNum && !Traits::kNullable) {
                    const T* __restrict src = static_cast<const T*>(c.buf1) + c.base_offset;
                    for (size_t r = 0; r < n; ++r) {
                        serde::detail::unwrap_all(std::get<I>(reflect::detail::tie_fields<kNumColumns>(rows[r]))) = src[r];
                    }
                } else if constexpr (Traits::kIsString && !Traits::kNullable) {
                    if (!c.is_large_offset) [[likely]] {
                        const auto* __restrict offs = static_cast<const int32_t*>(c.buf1) + c.base_offset;
                        const char* __restrict chars = c.buf2;
                        for (size_t r = 0; r < n; ++r) {
                            serde::detail::unwrap_all(std::get<I>(reflect::detail::tie_fields<kNumColumns>(rows[r]))) =
                                T(chars + offs[r], static_cast<size_t>(offs[r + 1u] - offs[r]));
                        }
                        return;
                    }
                    for (size_t r = 0; r < n; ++r) read_cell<I>(r, rows[r]);
                } else {
                    for (size_t r = 0; r < n; ++r) read_cell<I>(r, rows[r]);
                }
            };
            (scatter_col.template operator()<Is>(), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

    void bind_column(size_t i, const BoundCol& bc) noexcept { cols_[i] = bc; }
    void set_length(size_t n) noexcept { length_ = n; }

    template <size_t I>
    [[nodiscard]] bool bind_c_column(
        std::string_view fmt, int64_t null_count, int64_t n_buffers,
        const void* const* buffers, size_t col_offset, size_t diag_col, Error& err) noexcept {
        using Traits = detail::FieldTraits<std::tuple_element_t<I, TupleT>>;
        bool fmt_ok = (fmt == Traits::format_str());
        bool large_off = false;
        if constexpr (Traits::kIsString) { if (fmt == "U") { fmt_ok = true; large_off = true; } }
        else if constexpr (Traits::kIsBytes) { if (fmt == "Z") { fmt_ok = true; large_off = true; } }
        if (!fmt_ok) { err = Error{ErrorCode::TypeMismatch, diag_col, "Arrow column format string mismatch"}; return false; }
        if (!Traits::kNullable && null_count > 0) {
            err = Error{ErrorCode::TypeMismatch, diag_col, "Arrow column contains nulls for non-optional struct field"};
            return false;
        }
        const int64_t req_bufs = (Traits::kIsString || Traits::kIsBytes) ? 3 : 2;
        if (n_buffers < req_bufs || !buffers || (length_ > 0u && !buffers[1])) {
            err = Error{ErrorCode::InvalidSyntax, diag_col, "insufficient ArrowArray buffers"};
            return false;
        }
        cols_[I] = BoundCol{
            static_cast<const uint8_t*>(buffers[0]), null_count, buffers[1],
            (req_bufs == 3) ? static_cast<const char*>(buffers[2]) : nullptr, col_offset, large_off};
        return true;
    }

private:
    template <size_t I>
    FLEXSER_AINLINE void read_cell(size_t r, StructT& target) const {
        using Traits = detail::FieldTraits<std::tuple_element_t<I, TupleT>>;
        using T = typename Traits::T;
        auto& field = serde::detail::unwrap_all(std::get<I>(reflect::detail::tie_fields<kNumColumns>(target)));
        const BoundCol& c = cols_[I];
        const size_t idx = c.base_offset + r;
        auto assign_val = [&](auto& dst) {
            if constexpr (Traits::kIsBool) dst = detail::get_bit(static_cast<const uint8_t*>(c.buf1), idx);
            else if constexpr (Traits::kIsPodNum) dst = static_cast<const T*>(c.buf1)[idx];
            else if constexpr (Traits::kIsString) dst = T(string_at<I>(r));
            else if constexpr (reflect::is_byte_span_v<T>) {
                const auto sv = string_at<I>(r);
                dst = T(reinterpret_cast<typename T::element_type*>(sv.data()), sv.size());
            } else {
                const auto sv = string_at<I>(r);
                const auto* p = reinterpret_cast<const typename T::value_type*>(sv.data());
                dst = T(p, p + sv.size());
            }
        };
        if constexpr (Traits::kNullable) {
            if (is_null<I>(r)) { field.reset(); return; }
            T tmp{};
            assign_val(tmp);
            field = std::move(tmp);
        } else {
            assign_val(field);
        }
    }

    std::array<BoundCol, kNumColumns ? kNumColumns : 1> cols_{};
    size_t length_ = 0;
};

} // namespace flexser::core::columnar
