// SPDX-License-Identifier: MIT

//! Declarative YAML 1.2 binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::parse_yaml_dialect;
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates YAML 1.2 without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_yaml_dialect(input, &mut ValidateSink)
}

/// Parses YAML 1.2 into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_yaml_dialect(input, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
