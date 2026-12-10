// SPDX-License-Identifier: MIT

//! Safe zero-copy columnar batch storage and borrowed views backing `formats::arrow`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::validate_utf8_at;

/// Owned column storage matching standard Arrow C Data Interface primitive and UTF-8 layouts.
#[derive(Clone, Debug, PartialEq)]
pub enum ColumnBuffer {
    /// 64-bit signed integer column (Arrow format `"l"`).
    Int64(Vec<i64>),
    /// 64-bit IEEE-754 floating-point column (Arrow format `"g"`).
    Float64(Vec<f64>),
    /// 32-bit offset UTF-8 string column (Arrow format `"u"`).
    Utf8 {
        /// `num_rows + 1` monotonically non-decreasing byte offsets into `data`.
        offsets: Vec<i32>,
        /// Contiguous UTF-8 payload buffer.
        data: Vec<u8>,
    },
}

impl ColumnBuffer {
    /// Constructs a UTF-8 [`ColumnBuffer`] from string slices.
    pub fn from_strings<S: AsRef<str>>(rows: &[S]) -> Result<Self> {
        let mut offsets = Vec::with_capacity(rows.len() + 1);
        offsets.push(0);
        let total: usize = rows.iter().map(|s| s.as_ref().len()).sum();
        if total > i32::MAX as usize {
            return Err(Error::new(
                ErrorCode::InputTooLarge,
                total,
                "Arrow 'u' UTF-8 column exceeds 2 GiB 32-bit offset range",
            ));
        }
        let mut data = Vec::with_capacity(total);
        for s in rows {
            data.extend_from_slice(s.as_ref().as_bytes());
            offsets.push(data.len() as i32);
        }
        Ok(Self::Utf8 { offsets, data })
    }

    /// Logical row count of this column.
    #[inline]
    pub fn len(&self) -> usize {
        match self {
            Self::Int64(v) => v.len(),
            Self::Float64(v) => v.len(),
            Self::Utf8 { offsets, .. } => offsets.len().saturating_sub(1),
        }
    }

    /// Returns `true` when the column contains zero rows.
    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Canonical Arrow C Data Interface format string (`"l"`, `"g"`, or `"u"`).
    #[inline]
    pub const fn arrow_format_cstr(&self) -> &'static [u8] {
        match self {
            Self::Int64(_) => b"l\0",
            Self::Float64(_) => b"g\0",
            Self::Utf8 { .. } => b"u\0",
        }
    }
}

/// Named column entry inside an owned [`StructBatch`].
#[derive(Clone, Debug, PartialEq)]
pub struct NamedColumn {
    /// Column field name.
    pub name: String,
    /// Owned column buffer.
    pub buffer: ColumnBuffer,
}

/// Owned columnar struct batch (`+s`) ready for zero-copy export over Arrow's C Data Interface.
#[derive(Clone, Debug, PartialEq)]
pub struct StructBatch {
    num_rows: usize,
    columns: Vec<NamedColumn>,
}

impl StructBatch {
    /// Constructs a validated [`StructBatch`], checking uniform column lengths and UTF-8 offsets.
    pub fn new(columns: Vec<(impl Into<String>, ColumnBuffer)>) -> Result<Self> {
        let mut named = Vec::with_capacity(columns.len());
        let mut expected_rows: Option<usize> = None;
        for (idx, (raw_name, buf)) in columns.into_iter().enumerate() {
            let name = raw_name.into();
            if name.as_bytes().contains(&0) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    idx,
                    "Arrow column name must not contain interior NUL bytes",
                ));
            }
            if let ColumnBuffer::Utf8 { offsets, data } = &buf {
                if offsets.is_empty() || offsets[0] < 0 {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        idx,
                        "Arrow UTF-8 column requires non-empty non-negative offsets",
                    ));
                }
                for pair in offsets.windows(2) {
                    if pair[1] < pair[0] {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            idx,
                            "Arrow UTF-8 column offsets must be monotonically non-decreasing",
                        ));
                    }
                }
                let last = *offsets.last().unwrap_or(&0) as usize;
                if last > data.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        idx,
                        "Arrow UTF-8 column offset exceeds data buffer",
                    ));
                }
                let _ = validate_utf8_at(&data[..last], 0)?;
            }
            let r = buf.len();
            if let Some(exp) = expected_rows {
                if r != exp {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        idx,
                        "mismatched column row counts in StructBatch",
                    ));
                }
            } else {
                expected_rows = Some(r);
            }
            named.push(NamedColumn { name, buffer: buf });
        }
        Ok(Self {
            num_rows: expected_rows.unwrap_or(0),
            columns: named,
        })
    }

    /// Logical row count.
    #[inline]
    pub const fn num_rows(&self) -> usize {
        self.num_rows
    }

    /// Columns in schema order.
    #[inline]
    pub fn columns(&self) -> &[NamedColumn] {
        &self.columns
    }

    pub(crate) fn into_parts(self) -> (usize, Vec<NamedColumn>) {
        (self.num_rows, self.columns)
    }
}

/// Validated zero-copy view over a single imported Arrow column.
#[derive(Clone, Copy, Debug)]
pub enum ColumnView<'a> {
    /// Zero-copy slice of 64-bit signed integers (`"l"`).
    Int64(&'a [i64]),
    /// Zero-copy slice of 64-bit floats (`"g"`).
    Float64(&'a [f64]),
    /// Zero-copy view of 32-bit offset UTF-8 strings (`"u"`).
    Utf8 {
        /// Validated monotonic `i32` offsets slice of length `num_rows + 1`.
        offsets: &'a [i32],
        /// Validated UTF-8 byte buffer.
        data: &'a [u8],
    },
}

impl<'a> ColumnView<'a> {
    /// Returns the `row`-th UTF-8 string in O(1) when this column is [`Self::Utf8`].
    #[inline]
    pub fn str_at(self, row: usize) -> Option<&'a str> {
        match self {
            Self::Utf8 { offsets, data } => {
                if row + 1 >= offsets.len() {
                    return None;
                }
                let s = offsets[row] as usize;
                let e = offsets[row + 1] as usize;
                std::str::from_utf8(&data[s..e]).ok()
            }
            _ => None,
        }
    }
}

/// Validated zero-copy borrowed view over an imported Apache Arrow `+s` struct batch.
#[derive(Clone, Debug)]
pub struct RecordBatchView<'a> {
    num_rows: usize,
    columns: Vec<(&'a str, ColumnView<'a>)>,
}

impl<'a> RecordBatchView<'a> {
    pub(crate) fn new(num_rows: usize, columns: Vec<(&'a str, ColumnView<'a>)>) -> Self {
        Self { num_rows, columns }
    }

    /// Number of rows in the imported batch slice.
    #[inline]
    pub const fn num_rows(&self) -> usize {
        self.num_rows
    }

    /// Number of child columns in the struct batch.
    #[inline]
    pub fn num_columns(&self) -> usize {
        self.columns.len()
    }

    /// Looks up a [`ColumnView`] by field name.
    pub fn column(&self, name: &str) -> Option<ColumnView<'a>> {
        self.columns
            .iter()
            .find_map(|&(n, c)| (n == name).then_some(c))
    }

    /// Looks up an `i64` column slice by field name.
    pub fn i64_column(&self, name: &str) -> Option<&'a [i64]> {
        match self.column(name)? {
            ColumnView::Int64(s) => Some(s),
            _ => None,
        }
    }

    /// Looks up an `f64` column slice by field name.
    pub fn f64_column(&self, name: &str) -> Option<&'a [f64]> {
        match self.column(name)? {
            ColumnView::Float64(s) => Some(s),
            _ => None,
        }
    }

    /// Reads the `row`-th string from a UTF-8 column in O(1).
    pub fn utf8_at(&self, name: &str, row: usize) -> Option<&'a str> {
        self.column(name)?.str_at(row)
    }
}
