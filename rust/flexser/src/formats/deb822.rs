// SPDX-License-Identifier: MIT

//! Declarative Debian RFC 822 stanzas (`deb822`) binding over `core::section_engine`.

use crate::core::error::Result;
use crate::core::section_engine::{LineDialectKind, parse_line_dialect};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates Debian RFC 822 stanzas (`deb822`) without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_line_dialect(input, LineDialectKind::Deb822, &mut ValidateSink)
}

/// Parses Debian RFC 822 stanzas (`deb822`) into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_line_dialect(input, LineDialectKind::Deb822, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
