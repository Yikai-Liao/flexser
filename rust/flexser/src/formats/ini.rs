// SPDX-License-Identifier: MIT

//! Declarative INI sectioned configuration binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates INI sectioned configuration without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(
        input,
        LineDialectKind::Ini {
            allow_subsection: false,
        },
        &mut ValidateSink,
    )
}

/// Parses INI sectioned configuration into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(
        input,
        LineDialectKind::Ini {
            allow_subsection: false,
        },
        &mut TapeSink::new(&mut doc),
    )?;
    Ok(doc)
}
