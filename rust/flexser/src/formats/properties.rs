// SPDX-License-Identifier: MIT

//! Declarative Java `.properties` configuration binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates Java `.properties` configuration without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(input, LineDialectKind::Properties, &mut ValidateSink)
}

/// Parses Java `.properties` configuration into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(
        input,
        LineDialectKind::Properties,
        &mut TapeSink::new(&mut doc),
    )?;
    Ok(doc)
}
