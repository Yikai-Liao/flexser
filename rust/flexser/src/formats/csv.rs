// SPDX-License-Identifier: MIT

//! Declarative RFC 4180 CSV binding over `core::tabular_engine`.

use crate::core::error::Result;
use crate::core::tabular_engine::{TabularOptions, parse_tabular};
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates RFC 4180 CSV without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_tabular(input, TabularOptions::default(), &mut ValidateSink)
}

/// Parses RFC 4180 CSV into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_tabular(
        input,
        TabularOptions::default(),
        &mut TapeSink::new(&mut doc),
    )?;
    Ok(doc)
}
