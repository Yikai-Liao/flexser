// SPDX-License-Identifier: MIT

//! Declarative Apache Arrow C Data Interface (`ArrowSchema` + `ArrowArray`) zero-copy facade,
//! synchronized 1-to-1 with C++ `flexser/formats/arrow.hpp`.

pub use crate::arrow_ffi::{ArrowArray, ArrowSchema, ScopedArrowArray, ScopedArrowSchema};
use crate::arrow_ffi::{export_batch_to_c, import_batch_view_from_c};
pub use crate::core::columnar::{
    ColumnBuffer, ColumnView, NamedColumn, RecordBatchView, StructBatch,
};
use crate::core::error::Result;

/// Arrow schema flag indicating dictionary values are ordered.
pub const ARROW_FLAG_DICTIONARY_ORDERED: i64 = 1;
/// Arrow schema flag indicating the field is nullable.
pub const ARROW_FLAG_NULLABLE: i64 = 2;
/// Arrow schema flag indicating map keys are sorted.
pub const ARROW_FLAG_MAP_KEYS_SORTED: i64 = 4;

/// Exports an owned [`StructBatch`] in O(1) to standard Arrow C Data Interface structs (`+s`).
#[inline]
pub fn export_to_c(batch: StructBatch) -> (ScopedArrowSchema, ScopedArrowArray) {
    export_batch_to_c(batch)
}

/// Validates and borrows an imported Arrow C Data Interface `+s` struct batch in O(1).
///
/// # Safety
/// Non-null pointers inside `schema` and `array` must obey the Arrow C Data Interface for `'a`.
#[inline]
pub unsafe fn import_view_from_c<'a>(
    schema: &'a ArrowSchema,
    array: &'a ArrowArray,
) -> Result<RecordBatchView<'a>> {
    // SAFETY: Caller upholds the Arrow C Data Interface pointer validity contract for `'a`.
    unsafe { import_batch_view_from_c(schema, array) }
}

/// Safe wrapper importing a [`RecordBatchView`] from RAII [`ScopedArrowSchema`] + [`ScopedArrowArray`].
#[inline]
pub fn import_scoped_view<'a>(
    schema: &'a ScopedArrowSchema,
    array: &'a ScopedArrowArray,
) -> Result<RecordBatchView<'a>> {
    // SAFETY: `ScopedArrowSchema` and `ScopedArrowArray` own live C Data Interface allocations.
    unsafe { import_batch_view_from_c(&schema.0, &array.0) }
}
