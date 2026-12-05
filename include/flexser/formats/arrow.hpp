// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/arrow.hpp — Zero-Dependency Apache Arrow C Data Interface Bridge
// ----------------------------------------------------------------------------
// Implements the frozen ABI-stable two-struct Apache Arrow C Data Interface
// (`ArrowSchema` + `ArrowArray`, Apache-2.0 specification) with ZERO external
// dependency on `libarrow`:
//   1. Native Reflected SoA Columnar Batch (`flexser::arrow::RecordBatch<T>`):
//      Stores each struct field in Flexser's contiguous `PodBuffer<FieldT>` +
//      `StringArena` (`int32_t` offsets + UTF-8 bytes + `uint8_t` null bitmaps)
//      and exports to `ArrowArray` in `O(1)` via zero-copy pointer handover!
//   2. Zero-Copy Columnar View (`flexser::arrow::RecordBatchView<T>`):
//      Validates any external `ArrowSchema` + `ArrowArray` (`+s` RecordBatch)
//      and exposes `O(1)` typed `std::span<const FieldT>` columns + zero-copy
//      `std::string_view` cells (`buffers[2]`) + column-wise vectorized scatter
//      into `std::vector<T>`!
// ============================================================================

#include "../core/arena.hpp"
#include "../core/macros.hpp"
#include "../core/reflect.hpp"
#include "../core/result.hpp"
#include "../core/serde.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE

#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4

extern "C" {

struct ArrowSchema {
    const char* format;
    const char* name;
    const char* metadata;
    int64_t flags;
    int64_t n_children;
    struct ArrowSchema** children;
    struct ArrowSchema* dictionary;
    void (*release)(struct ArrowSchema*);
    void* private_data;
};

struct ArrowArray {
    int64_t length;
    int64_t null_count;
    int64_t offset;
    int64_t n_buffers;
    int64_t n_children;
    const void** buffers;
    struct ArrowArray** children;
    struct ArrowArray* dictionary;
    void (*release)(struct ArrowArray*);
    void* private_data;
};

} // extern "C"
#endif // ARROW_C_DATA_INTERFACE

namespace flexser::arrow {

// RAII guards for callers holding `ArrowSchema` / `ArrowArray` on the stack
struct ScopedArrowSchema {
    ArrowSchema value{};
    ScopedArrowSchema() noexcept = default;
    ~ScopedArrowSchema() noexcept { if (value.release) value.release(&value); }
    ScopedArrowSchema(const ScopedArrowSchema&) = delete;
    ScopedArrowSchema& operator=(const ScopedArrowSchema&) = delete;
    ScopedArrowSchema(ScopedArrowSchema&& o) noexcept : value(std::exchange(o.value, ArrowSchema{})) {}
    ScopedArrowSchema& operator=(ScopedArrowSchema&& o) noexcept {
        if (this != &o) {
            if (value.release) value.release(&value);
            value = std::exchange(o.value, ArrowSchema{});
        }
        return *this;
    }
    [[nodiscard]] ArrowSchema* get() noexcept { return &value; }
    [[nodiscard]] const ArrowSchema& ref() const noexcept { return value; }
};

struct ScopedArrowArray {
    ArrowArray value{};
    ScopedArrowArray() noexcept = default;
    ~ScopedArrowArray() noexcept { if (value.release) value.release(&value); }
    ScopedArrowArray(const ScopedArrowArray&) = delete;
    ScopedArrowArray& operator=(const ScopedArrowArray&) = delete;
    ScopedArrowArray(ScopedArrowArray&& o) noexcept : value(std::exchange(o.value, ArrowArray{})) {}
    ScopedArrowArray& operator=(ScopedArrowArray&& o) noexcept {
        if (this != &o) {
            if (value.release) value.release(&value);
            value = std::exchange(o.value, ArrowArray{});
        }
        return *this;
    }
    [[nodiscard]] ArrowArray* get() noexcept { return &value; }
    [[nodiscard]] const ArrowArray& ref() const noexcept { return value; }
};

namespace detail {

template <typename RawFieldT>
struct UnwrappedField {
    using CleanOuter = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<RawFieldT&>()))>;
    static constexpr bool kNullable = reflect::is_optional_v<CleanOuter>;
    using ValueType = std::conditional_t<kNullable, typename CleanOuter::value_type, CleanOuter>;
};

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

    PodBuffer<uint8_t> validity; // Used only when `null_count > 0`
    int64_t null_count = 0;

    // Buffer 1: packed bits (`bool`), `int32_t` offsets (`u`/`z`), or `T` (`PodNum`)
    using Buf1Elem = std::conditional_t<Traits::kIsBool, uint8_t,
                     std::conditional_t<Traits::kIsString || Traits::kIsBytes, int32_t, T>>;
    PodBuffer<Buf1Elem> values_or_offsets;
    StringArena byte_data; // Used for `u` (UTF-8) and `z` (Binary)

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
        if (null_count > 0) [[unlikely]] {
            set_bit(validity, row_idx, true);
        }
        if constexpr (Traits::kIsBool) {
            set_bit(values_or_offsets, row_idx, val);
        } else if constexpr (Traits::kIsString) {
            const std::string_view sv(val);
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            if (!sv.empty()) (void)byte_data.append(sv);
            (void)values_or_offsets.push_back(static_cast<int32_t>(byte_data.size()));
        } else if constexpr (Traits::kIsBytes) {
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

    void populate_c_array(ArrowArray& out, int64_t num_rows) noexcept {
        if constexpr (Traits::kIsString || Traits::kIsBytes) {
            if (values_or_offsets.empty()) (void)values_or_offsets.push_back(0);
            exported_bufs[0] = (null_count > 0) ? validity.data() : nullptr;
            exported_bufs[1] = values_or_offsets.data();
            exported_bufs[2] = byte_data.base();
            out.n_buffers = 3;
        } else {
            exported_bufs[0] = (null_count > 0) ? validity.data() : nullptr;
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
        out.release = [](ArrowArray* a) noexcept { a->release = nullptr; };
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

// ============================================================================
// 1. Native Reflected SoA Columnar `RecordBatch<StructT>`
// ============================================================================
template <reflect::ReflectableAggregate StructT>
class RecordBatch {
public:
    static constexpr size_t kNumColumns = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;
    using StorageTuple = typename detail::ColumnsTuple<TupleT, std::make_index_sequence<kNumColumns>>::type;

    RecordBatch() = default;

    void reserve(size_t n_rows) {
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (std::get<Is>(cols_).reserve_rows(n_rows), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

    void append(const StructT& row) {
        const auto refs = reflect::detail::tie_fields<kNumColumns>(row);
        const size_t r = length_;
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (std::get<Is>(cols_).append_field(std::get<Is>(refs), r), ...);
        }(std::make_index_sequence<kNumColumns>{});
        ++length_;
    }

    // Column-wise batch append (`O(columns)` tight loops auto-vectorized on fixed-width fields!)
    void append_rows(std::span<const StructT> rows) {
        if (rows.empty()) return;
        const size_t base_r = length_;
        const size_t count = rows.size();
        reserve(base_r + count);

        [&]<size_t... Is>(std::index_sequence<Is...>) {
            auto append_col = [&]<size_t I>() {
                auto& col = std::get<I>(cols_);
                using Traits = typename std::remove_reference_t<decltype(col)>::Traits;
                if constexpr (Traits::kIsPodNum && !Traits::kNullable) {
                    col.values_or_offsets.ensure_extra(count);
                    auto* __restrict dst = col.values_or_offsets.data() + base_r;
                    for (size_t k = 0; k < count; ++k) {
                        const auto refs = reflect::detail::tie_fields<kNumColumns>(rows[k]);
                        dst[k] = serde::detail::unwrap_all(std::get<I>(refs));
                    }
                    col.values_or_offsets.set_size(base_r + count);
                } else {
                    for (size_t k = 0; k < count; ++k) {
                        const auto refs = reflect::detail::tie_fields<kNumColumns>(rows[k]);
                        col.append_field(std::get<I>(refs), base_r + k);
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

// ============================================================================
// 2. O(1) Zero-Copy `export_to_c` (`ArrowSchema` + `ArrowArray`)
// ============================================================================
template <reflect::ReflectableAggregate StructT>
void export_schema_to_c(ArrowSchema* out_schema) {
    constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;

    struct SchemaHolder {
        std::array<ArrowSchema, N ? N : 1> child_vals{};
        std::array<ArrowSchema*, N ? N : 1> child_ptrs{};
        std::array<std::string, N ? N : 1> names{};
    };
    auto* holder = new SchemaHolder{};

    [&]<size_t... Is>(std::index_sequence<Is...>) {
        auto init_col = [&]<size_t I>() {
            using Traits = detail::FieldTraits<std::tuple_element_t<I, TupleT>>;
            holder->names[I] = std::string(KeyMap::kNames[I]);
            ArrowSchema& cs = holder->child_vals[I];
            cs.format = Traits::format_str();
            cs.name = holder->names[I].c_str();
            cs.metadata = nullptr;
            cs.flags = Traits::kNullable ? ARROW_FLAG_NULLABLE : 0;
            cs.n_children = 0;
            cs.children = nullptr;
            cs.dictionary = nullptr;
            cs.release = [](ArrowSchema* s) noexcept { s->release = nullptr; };
            cs.private_data = nullptr;
            holder->child_ptrs[I] = &cs;
        };
        (init_col.template operator()<Is>(), ...);
    }(std::make_index_sequence<N>{});

    out_schema->format = "+s";
    out_schema->name = "";
    out_schema->metadata = nullptr;
    out_schema->flags = 0;
    out_schema->n_children = static_cast<int64_t>(N);
    out_schema->children = N > 0 ? holder->child_ptrs.data() : nullptr;
    out_schema->dictionary = nullptr;
    out_schema->private_data = holder;
    out_schema->release = [](ArrowSchema* s) noexcept {
        if (!s || !s->release) return;
        for (int64_t i = 0; i < s->n_children; ++i) {
            if (s->children[i] && s->children[i]->release) s->children[i]->release(s->children[i]);
        }
        delete static_cast<SchemaHolder*>(s->private_data);
        s->private_data = nullptr;
        s->release = nullptr;
    };
}

template <reflect::ReflectableAggregate StructT>
void export_to_c(RecordBatch<StructT>&& batch, ArrowSchema* out_schema, ArrowArray* out_array) {
    if (out_schema) export_schema_to_c<StructT>(out_schema);
    if (!out_array) return;

    constexpr size_t N = reflect::field_count_v<StructT>;
    struct ArrayHolder {
        RecordBatch<StructT> owned_batch;
        const void* root_buffers[1]{nullptr};
        std::array<ArrowArray, N ? N : 1> child_vals{};
        std::array<ArrowArray*, N ? N : 1> child_ptrs{};
    };

    const auto nrows = static_cast<int64_t>(batch.num_rows());
    auto* holder = new ArrayHolder{std::move(batch)};

    [&]<size_t... Is>(std::index_sequence<Is...>) {
        auto bind_col = [&]<size_t I>() {
            std::get<I>(holder->owned_batch.columns()).populate_c_array(holder->child_vals[I], nrows);
            holder->child_ptrs[I] = &holder->child_vals[I];
        };
        (bind_col.template operator()<Is>(), ...);
    }(std::make_index_sequence<N>{});

    out_array->length = nrows;
    out_array->null_count = 0;
    out_array->offset = 0;
    out_array->n_buffers = 1;
    out_array->buffers = holder->root_buffers;
    out_array->n_children = static_cast<int64_t>(N);
    out_array->children = N > 0 ? holder->child_ptrs.data() : nullptr;
    out_array->dictionary = nullptr;
    out_array->private_data = holder;
    out_array->release = [](ArrowArray* a) noexcept {
        if (!a || !a->release) return;
        for (int64_t i = 0; i < a->n_children; ++i) {
            if (a->children[i] && a->children[i]->release) a->children[i]->release(a->children[i]);
        }
        delete static_cast<ArrayHolder*>(a->private_data);
        a->private_data = nullptr;
        a->release = nullptr;
    };
}

// ============================================================================
// 3. Zero-Copy `RecordBatchView<StructT>` & Vectorized Column->Row Importer
// ============================================================================
template <reflect::ReflectableAggregate StructT>
class RecordBatchView {
public:
    static constexpr size_t kNumColumns = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;

    struct BoundCol {
        const ArrowArray* arr = nullptr;
        const uint8_t* validity = nullptr;
        const void* buf1 = nullptr;
        const char* buf2 = nullptr;
        size_t base_offset = 0;
        bool is_large_offset = false; // `"U"` / `"Z"` 64-bit offsets vs `"u"` / `"z"` 32-bit
    };

    [[nodiscard]] size_t num_rows() const noexcept { return length_; }
    [[nodiscard]] constexpr size_t num_columns() const noexcept { return kNumColumns; }

    // Direct O(1) zero-copy contiguous `std::span<const T>` over any non-bool arithmetic column!
    template <size_t ColIdx>
    [[nodiscard]] auto column_span() const noexcept {
        using Traits = detail::FieldTraits<std::tuple_element_t<ColIdx, TupleT>>;
        static_assert(Traits::kIsPodNum, "column_span<ColIdx>() requires a fixed-width numeric column");
        const BoundCol& c = cols_[ColIdx];
        const auto* base = static_cast<const typename Traits::T*>(c.buf1);
        return std::span<const typename Traits::T>(base + c.base_offset, length_);
    }

    template <size_t ColIdx>
    [[nodiscard]] FLEXSER_AINLINE bool is_null(size_t row) const noexcept {
        const BoundCol& c = cols_[ColIdx];
        return c.validity != nullptr && c.arr->null_count != 0 && !detail::get_bit(c.validity, c.base_offset + row);
    }

    template <size_t ColIdx>
    [[nodiscard]] FLEXSER_AINLINE std::string_view string_at(size_t row) const noexcept {
        const BoundCol& c = cols_[ColIdx];
        const size_t idx = c.base_offset + row;
        if (!c.is_large_offset) [[likely]] {
            const auto* offs = static_cast<const int32_t*>(c.buf1);
            const int32_t s = offs[idx], e = offs[idx + 1u];
            return std::string_view(c.buf2 + s, static_cast<size_t>(e - s));
        } else {
            const auto* offs = static_cast<const int64_t*>(c.buf1);
            const int64_t s = offs[idx], e = offs[idx + 1u];
            return std::string_view(c.buf2 + s, static_cast<size_t>(e - s));
        }
    }

    [[nodiscard]] StructT row(size_t r) const {
        StructT out{};
        read_row_into(r, out);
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
                using RawF = std::tuple_element_t<I, TupleT>;
                using Traits = detail::FieldTraits<RawF>;
                using T = typename Traits::T;
                const BoundCol& c = cols_[I];
                const bool has_nulls = (c.validity != nullptr && c.arr->null_count != 0);

                if constexpr (Traits::kIsPodNum && !Traits::kNullable) {
                    const T* __restrict src = static_cast<const T*>(c.buf1) + c.base_offset;
                    for (size_t r = 0; r < n; ++r) {
                        auto refs = reflect::detail::tie_fields<kNumColumns>(rows[r]);
                        serde::detail::unwrap_all(std::get<I>(refs)) = src[r];
                    }
                } else if constexpr (Traits::kIsBool && !Traits::kNullable) {
                    const auto* __restrict bits = static_cast<const uint8_t*>(c.buf1);
                    const size_t boff = c.base_offset;
                    for (size_t r = 0; r < n; ++r) {
                        auto refs = reflect::detail::tie_fields<kNumColumns>(rows[r]);
                        serde::detail::unwrap_all(std::get<I>(refs)) = detail::get_bit(bits, boff + r);
                    }
                } else if constexpr (Traits::kIsString && !Traits::kNullable) {
                    if (!c.is_large_offset) [[likely]] {
                        const auto* __restrict offs = static_cast<const int32_t*>(c.buf1) + c.base_offset;
                        const char* __restrict chars = c.buf2;
                        for (size_t r = 0; r < n; ++r) {
                            auto refs = reflect::detail::tie_fields<kNumColumns>(rows[r]);
                            auto& dst = serde::detail::unwrap_all(std::get<I>(refs));
                            const int32_t s = offs[r], e = offs[r + 1u];
                            dst = T(chars + s, static_cast<size_t>(e - s));
                        }
                    } else {
                        for (size_t r = 0; r < n; ++r) read_cell<I>(r, rows[r]);
                    }
                } else {
                    (void)has_nulls;
                    for (size_t r = 0; r < n; ++r) read_cell<I>(r, rows[r]);
                }
            };
            (scatter_col.template operator()<Is>(), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

private:
    template <reflect::ReflectableAggregate S>
    friend Result<RecordBatchView<S>> import_view_from_c(const ArrowSchema&, const ArrowArray&);

    template <size_t I>
    FLEXSER_AINLINE void read_cell(size_t r, StructT& target) const {
        using RawF = std::tuple_element_t<I, TupleT>;
        using Traits = detail::FieldTraits<RawF>;
        using T = typename Traits::T;
        auto refs = reflect::detail::tie_fields<kNumColumns>(target);
        auto& field = serde::detail::unwrap_all(std::get<I>(refs));
        const BoundCol& c = cols_[I];
        const size_t idx = c.base_offset + r;

        if constexpr (Traits::kNullable) {
            if (is_null<I>(r)) { field.reset(); return; }
            if constexpr (Traits::kIsBool) field = detail::get_bit(static_cast<const uint8_t*>(c.buf1), idx);
            else if constexpr (Traits::kIsPodNum) field = static_cast<const T*>(c.buf1)[idx];
            else if constexpr (Traits::kIsString) field = T(string_at<I>(r));
            else {
                const std::string_view sv = string_at<I>(r);
                if constexpr (reflect::is_byte_span_v<T>) {
                    using E = typename T::element_type;
                    field = T(reinterpret_cast<E*>(sv.data()), sv.size());
                } else {
                    using E = typename T::value_type;
                    const auto* p = reinterpret_cast<const E*>(sv.data());
                    field = T(p, p + sv.size());
                }
            }
        } else {
            if constexpr (Traits::kIsBool) field = detail::get_bit(static_cast<const uint8_t*>(c.buf1), idx);
            else if constexpr (Traits::kIsPodNum) field = static_cast<const T*>(c.buf1)[idx];
            else if constexpr (Traits::kIsString) field = T(string_at<I>(r));
            else {
                const std::string_view sv = string_at<I>(r);
                if constexpr (reflect::is_byte_span_v<T>) {
                    using E = typename T::element_type;
                    field = T(reinterpret_cast<E*>(sv.data()), sv.size());
                } else {
                    using E = typename T::value_type;
                    const auto* p = reinterpret_cast<const E*>(sv.data());
                    field = T(p, p + sv.size());
                }
            }
        }
    }

    void read_row_into(size_t r, StructT& out) const {
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            (read_cell<Is>(r, out), ...);
        }(std::make_index_sequence<kNumColumns>{});
    }

    std::array<BoundCol, kNumColumns ? kNumColumns : 1> cols_{};
    size_t length_ = 0;
};

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<RecordBatchView<StructT>> import_view_from_c(
    const ArrowSchema& schema, const ArrowArray& array) {
    if (!schema.release || !array.release) {
        return Error{ErrorCode::InvalidSyntax, 0, "released ArrowSchema or ArrowArray passed to import"};
    }
    if (!schema.format || std::string_view(schema.format) != "+s") {
        return Error{ErrorCode::TypeMismatch, 0, "expected Arrow struct/RecordBatch format '+s'"};
    }
    if (schema.n_children != array.n_children || array.length < 0) {
        return Error{ErrorCode::InvalidSyntax, 0, "mismatched ArrowSchema/ArrowArray child count"};
    }

    constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    using TupleT = typename KeyMap::TupleT;

    RecordBatchView<StructT> view{};
    view.length_ = static_cast<size_t>(array.length);
    const auto root_off = static_cast<size_t>(array.offset);

    std::array<int, N ? N : 1> col_map{};
    col_map.fill(-1);
    for (int64_t ci = 0; ci < schema.n_children; ++ci) {
        const ArrowSchema* cs = schema.children[ci];
        if (!cs || !cs->name) continue;
        const int fidx = KeyMap::lookup(cs->name, false);
        if (fidx >= 0) col_map[static_cast<size_t>(fidx)] = static_cast<int>(ci);
    }

    Error bind_err{};
    bool ok = true;
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        auto bind_field = [&]<size_t I>() {
            if (!ok) return;
            using Traits = detail::FieldTraits<std::tuple_element_t<I, TupleT>>;
            const int ci = col_map[I];
            if (ci < 0) {
                bind_err = Error{ErrorCode::MissingRequiredField, I, "missing struct column in ArrowSchema"};
                ok = false;
                return;
            }
            const ArrowSchema& cs = *schema.children[ci];
            const ArrowArray& ca = *array.children[ci];
            const std::string_view fmt = cs.format ? std::string_view(cs.format) : std::string_view{};
            constexpr std::string_view exp = Traits::format_str();

            bool fmt_ok = (fmt == exp);
            bool large_off = false;
            if constexpr (Traits::kIsString) {
                if (fmt == "U") { fmt_ok = true; large_off = true; }
            } else if constexpr (Traits::kIsBytes) {
                if (fmt == "Z") { fmt_ok = true; large_off = true; }
            }
            if (!fmt_ok) {
                bind_err = Error{ErrorCode::TypeMismatch, static_cast<size_t>(ci), "Arrow column format string mismatch"};
                ok = false;
                return;
            }
            if (!Traits::kNullable && ca.null_count > 0) {
                bind_err = Error{ErrorCode::TypeMismatch, static_cast<size_t>(ci),
                                 "Arrow column contains nulls for non-optional struct field"};
                ok = false;
                return;
            }
            const int64_t req_bufs = (Traits::kIsString || Traits::kIsBytes) ? 3 : 2;
            if (ca.n_buffers < req_bufs || !ca.buffers) {
                bind_err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(ci), "insufficient ArrowArray buffers"};
                ok = false;
                return;
            }
            typename RecordBatchView<StructT>::BoundCol bc{};
            bc.arr = &ca;
            bc.validity = static_cast<const uint8_t*>(ca.buffers[0]);
            bc.buf1 = ca.buffers[1];
            bc.buf2 = (req_bufs == 3) ? static_cast<const char*>(ca.buffers[2]) : nullptr;
            bc.base_offset = root_off + static_cast<size_t>(ca.offset);
            bc.is_large_offset = large_off;
            view.cols_[I] = bc;
        };
        (bind_field.template operator()<Is>(), ...);
    }(std::make_index_sequence<N>{});

    if (!ok) return bind_err;
    return view;
}

template <reflect::ReflectableAggregate StructT>
void to_c_batch(std::span<const StructT> rows, ArrowSchema* out_schema, ArrowArray* out_array) {
    RecordBatch<StructT> batch;
    batch.append_rows(rows);
    export_to_c(std::move(batch), out_schema, out_array);
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<void> from_c_batch_into(
    const ArrowSchema& schema, const ArrowArray& array, std::vector<StructT>& out) {
    auto view = import_view_from_c<StructT>(schema, array);
    if (!view) return view.error();
    view->materialize_into(out);
    return {};
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<std::vector<StructT>> from_c_batch(
    const ArrowSchema& schema, const ArrowArray& array) {
    std::vector<StructT> out;
    auto r = from_c_batch_into<StructT>(schema, array, out);
    if (!r) return r.error();
    return out;
}

} // namespace flexser::arrow
