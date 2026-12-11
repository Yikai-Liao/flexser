// SPDX-License-Identifier: MIT

//! Declarative Java `.properties` configuration facade over `crate::core::line_engine`.

use crate::core::error::Result;
use crate::core::line_engine::{parse_properties_into, validate_properties, write_doc_properties};
use crate::core::tape::Document;

/// Validates Java `.properties` configuration text without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_properties(raw)
}

/// Parses Java `.properties` entries into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_properties_into(doc, raw)
}

/// Parses Java `.properties` entries into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into `.properties` `key=value` lines.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_properties(doc, &mut out);
    out
}
