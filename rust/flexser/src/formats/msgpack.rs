// SPDX-License-Identifier: MIT

//! Declarative binary MessagePack binding over `core::tlv_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, TapeSink, ValidateSink};
use crate::core::tlv_engine::parse_msgpack_core;

/// Validates binary MessagePack without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_msgpack_core(input, &mut ValidateSink)
}

/// Parses binary MessagePack into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_msgpack_core(input, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
