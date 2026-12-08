// SPDX-License-Identifier: MIT

//! Declarative SoA columnar / Arrow binary frame binding over `core::columnar`.

use crate::core::columnar::{ColumnFrameReader, ColumnFrameWriter, SectionView};
use crate::core::error::Result;

/// Magic header for standalone Flexser Arrow/columnar frames (`FXAR`).
pub const ARROW_FRAME_MAGIC: [u8; 4] = *b"FXAR";

/// Opens a zero-copy columnar batch reader verifying `ARROW_FRAME_MAGIC`.
#[inline]
pub fn open_batch(bytes: &[u8]) -> Result<ColumnFrameReader<'_>> {
    ColumnFrameReader::open(bytes, ARROW_FRAME_MAGIC)
}

/// Re-exported columnar writer and section view.
pub type BatchWriter = ColumnFrameWriter;
/// Re-exported zero-copy column slice.
pub type ColumnSlice<'a> = SectionView<'a>;
