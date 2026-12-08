// SPDX-License-Identifier: MIT

//! Declarative Standard MIDI File (`MThd` 1.0) binding over `core::binary_stream`.

use crate::core::binary_stream::{build_binary_doc, parse_midi_core};
use crate::core::error::Result;
use crate::core::tape::{Document, ValidateSink};

/// Validates Standard MIDI File (`MThd` 1.0) framing and checksums without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_midi_core(input, &mut ValidateSink)
}

/// Parses Standard MIDI File (`MThd` 1.0) metadata & payload slices into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    build_binary_doc(input, |b, sink| parse_midi_core(b, sink))
}
