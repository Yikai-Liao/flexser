// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/arrow.hpp — Declarative Apache Arrow C Data Interface Bridge
// ----------------------------------------------------------------------------
// Thin C-ABI adapter binding `ArrowSchema` + `ArrowArray` directly onto
// `core::columnar::RecordBatch<StructT>` and `RecordBatchView<StructT>`.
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

template <typename CStructT>
struct ScopedArrowCData {
    CStructT value{};
    ScopedArrowCData() noexcept = default;
    ~ScopedArrowCData() noexcept { if (value.release) value.release(&value); }
    ScopedArrowCData(const ScopedArrowCData&) = delete;
    ScopedArrowCData& operator=(const ScopedArrowCData&) = delete;
    ScopedArrowCData(ScopedArrowCData&& o) noexcept : value(std::exchange(o.value, CStructT{})) {}
    ScopedArrowCData& operator=(ScopedArrowCData&& o) noexcept {
        if (this != &o) {
            if (value.release) value.release(&value);
            value = std::exchange(o.value, CStructT{});
        }
        return *this;
    }
    [[nodiscard]] CStructT* get() noexcept { return &value; }
    [[nodiscard]] const CStructT& ref() const noexcept { return value; }
};

using ScopedArrowSchema = ScopedArrowCData<ArrowSchema>;
using ScopedArrowArray  = ScopedArrowCData<ArrowArray>;
using ::flexser::core::columnar::RecordBatch;
using ::flexser::core::columnar::RecordBatchView;
namespace detail = ::flexser::core::columnar::detail;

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
            cs.flags = Traits::kNullable ? ARROW_FLAG_NULLABLE : 0;
            cs.release = [](ArrowSchema* s) noexcept { s->release = nullptr; };
            holder->child_ptrs[I] = &cs;
        };
        (init_col.template operator()<Is>(), ...);
    }(std::make_index_sequence<N>{});

    *out_schema = ArrowSchema{};
    out_schema->format = "+s";
    out_schema->name = "";
    out_schema->n_children = static_cast<int64_t>(N);
    out_schema->children = N > 0 ? holder->child_ptrs.data() : nullptr;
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
        ((std::get<Is>(holder->owned_batch.columns()).populate_c_array(holder->child_vals[Is], nrows),
          holder->child_ptrs[Is] = &holder->child_vals[Is]), ...);
    }(std::make_index_sequence<N>{});

    *out_array = ArrowArray{};
    out_array->length = nrows;
    out_array->n_buffers = 1;
    out_array->buffers = holder->root_buffers;
    out_array->n_children = static_cast<int64_t>(N);
    out_array->children = N > 0 ? holder->child_ptrs.data() : nullptr;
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

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<RecordBatchView<StructT>> import_view_from_c(
    const ArrowSchema& schema, const ArrowArray& array) {
    if (!schema.release || !array.release) {
        return Error{ErrorCode::InvalidSyntax, 0, "released ArrowSchema or ArrowArray passed to import"};
    }
    if (!schema.format || std::string_view(schema.format) != "+s") {
        return Error{ErrorCode::TypeMismatch, 0, "expected Arrow struct/RecordBatch format '+s'"};
    }
    if (schema.n_children < 0 || schema.n_children != array.n_children ||
        array.length < 0 || array.offset < 0) {
        return Error{ErrorCode::InvalidSyntax, 0, "invalid ArrowSchema/ArrowArray metadata"};
    }
    if (schema.n_children > 0 && (!schema.children || !array.children)) {
        return Error{ErrorCode::InvalidSyntax, 0, "null children array in ArrowSchema/ArrowArray"};
    }

    constexpr size_t N = reflect::field_count_v<StructT>;
    using KeyMap = reflect::CompileTimeKeyMap<StructT>;
    RecordBatchView<StructT> view{};
    view.set_length(static_cast<size_t>(array.length));
    const auto root_off = static_cast<size_t>(array.offset);

    std::array<int, N ? N : 1> col_map{};
    col_map.fill(-1);
    for (int64_t ci = 0; ci < schema.n_children; ++ci) {
        const ArrowSchema* cs = schema.children[ci];
        if (cs && cs->name) {
            const int fidx = KeyMap::lookup(cs->name, false);
            if (fidx >= 0) col_map[static_cast<size_t>(fidx)] = static_cast<int>(ci);
        }
    }

    Error bind_err{};
    bool ok = true;
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        auto bind_one = [&]<size_t I>() {
            if (!ok) return;
            const int ci = col_map[I];
            if (ci < 0) {
                bind_err = Error{ErrorCode::MissingRequiredField, I, "missing struct column in ArrowSchema"};
                ok = false;
                return;
            }
            const ArrowSchema* csp = schema.children[ci];
            const ArrowArray* cap = array.children[ci];
            if (!csp || !cap || cap->length < 0 || cap->offset < 0 ||
                cap->length < array.length ||
                static_cast<uint64_t>(array.offset) > static_cast<uint64_t>(cap->length - array.length)) {
                bind_err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(ci), "invalid child ArrowArray bounds"};
                ok = false;
                return;
            }
            ok = view.template bind_c_column<I>(
                csp->format ? std::string_view(csp->format) : std::string_view{},
                cap->null_count, cap->n_buffers, cap->buffers,
                root_off + static_cast<size_t>(cap->offset), static_cast<size_t>(ci), bind_err);
        };
        (bind_one.template operator()<Is>(), ...);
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
[[nodiscard]] Result<std::vector<StructT>> from_c_batch(const ArrowSchema& schema, const ArrowArray& array) {
    std::vector<StructT> out;
    auto r = from_c_batch_into<StructT>(schema, array, out);
    if (!r) return r.error();
    return out;
}

} // namespace flexser::arrow
