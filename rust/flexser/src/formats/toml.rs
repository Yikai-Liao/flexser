// SPDX-License-Identifier: MIT

//! Declarative TOML 1.0 configuration binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates TOML 1.0 configuration without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(input, LineDialectKind::Toml, &mut ValidateSink)
}

/// Parses TOML 1.0 configuration into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(input, LineDialectKind::Toml, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
