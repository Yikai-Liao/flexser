// SPDX-License-Identifier: MIT

//! Declarative Free Lossless Audio Codec (`fLaC`) binding over `core::binary_stream`.

use crate::core::binary_stream::{build_binary_doc, parse_flac_core};
use crate::core::error::Result;
use crate::core::tape::{Document, ValidateSink};

/// Validates Free Lossless Audio Codec (`fLaC`) framing and checksums without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_flac_core(input, &mut ValidateSink)
}

/// Parses Free Lossless Audio Codec (`fLaC`) metadata & payload slices into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    build_binary_doc(input, |b, sink| parse_flac_core(b, sink))
}
