// SPDX-License-Identifier: MIT

//! Declarative BEP-0003 Bencode binding over `core::tlv_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, TapeSink, ValidateSink};
use crate::core::tlv_engine::parse_bencode_core;

/// Validates BEP-0003 Bencode without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_bencode_core(input, &mut ValidateSink)
}

/// Parses BEP-0003 Bencode into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_bencode_core(input, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
