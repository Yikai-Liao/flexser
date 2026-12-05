// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/arrow.hpp — Apache Arrow C Data Interface (`ArrowSchema`/`ArrowArray`) Bridge
// ============================================================================

#include "../core/columnar.hpp"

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

using ::flexser::core::columnar::RecordBatch;
using ::flexser::core::columnar::RecordBatchView;

namespace detail = ::flexser::core::columnar::detail;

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
    view.set_length(static_cast<size_t>(array.length));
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
            typename RecordBatchView<StructT>::BoundColumn bc{};
            bc.validity = static_cast<const uint8_t*>(ca.buffers[0]);
            bc.null_count = ca.null_count;
            bc.buf1 = ca.buffers[1];
            bc.buf2 = (req_bufs == 3) ? static_cast<const char*>(ca.buffers[2]) : nullptr;
            bc.base_offset = root_off + static_cast<size_t>(ca.offset);
            bc.is_large_offset = large_off;
            view.bind_column(I, bc);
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
