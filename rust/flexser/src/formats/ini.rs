// SPDX-License-Identifier: MIT

//! Declarative sectioned INI configuration facade over `crate::core::line_engine`.

use crate::core::error::Result;
use crate::core::line_engine::{parse_ini_into, validate_ini, write_doc_ini};
use crate::core::tape::Document;

/// Validates sectioned INI configuration text without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_ini(raw)
}

/// Parses sectioned INI configuration text into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_ini_into(doc, raw)
}

/// Parses sectioned INI configuration text into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical sectioned INI text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_ini(doc, &mut out);
    out
}
