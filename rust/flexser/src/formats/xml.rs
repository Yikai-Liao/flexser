// SPDX-License-Identifier: MIT

//! Declarative W3C XML 1.0 binding over `core::markup_engine`.

use crate::core::error::Result;
use crate::core::markup_engine::parse_xml_core;
use crate::core::tape::Document;

/// Validates XML 1.0 without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_xml_core(input, None)
}

/// Parses XML 1.0 into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_xml_core(input, Some(&mut doc))?;
    Ok(doc)
}
