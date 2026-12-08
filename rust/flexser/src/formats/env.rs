// SPDX-License-Identifier: MIT

//! Declarative `.env` key-value bindings binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates `.env` key-value bindings without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(input, LineDialectKind::Env, &mut ValidateSink)
}

/// Parses `.env` key-value bindings into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(input, LineDialectKind::Env, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
