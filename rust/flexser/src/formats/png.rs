// SPDX-License-Identifier: MIT

//! Declarative Portable Network Graphics (`PNG`) binding over `core::binary_stream`.

use crate::core::binary_stream::{build_binary_doc, parse_png_core};
use crate::core::error::Result;
use crate::core::tape::{Document, ValidateSink};

/// Validates Portable Network Graphics (`PNG`) framing and checksums without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_png_core(input, &mut ValidateSink)
}

/// Parses Portable Network Graphics (`PNG`) metadata & payload slices into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    build_binary_doc(input, |b, sink| parse_png_core(b, sink))
}
