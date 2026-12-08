// SPDX-License-Identifier: MIT

//! Declarative Git configuration (`gitconfig`) binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates Git configuration (`gitconfig`) without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(
        input,
        LineDialectKind::Ini {
            allow_subsection: true,
        },
        &mut ValidateSink,
    )
}

/// Parses Git configuration (`gitconfig`) into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(
        input,
        LineDialectKind::Ini {
            allow_subsection: true,
        },
        &mut TapeSink::new(&mut doc),
    )?;
    Ok(doc)
}
