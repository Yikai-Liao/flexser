// SPDX-License-Identifier: MIT

//! Declarative Git configuration (`gitconfig`) facade over `crate::core::line_engine`.

use crate::core::error::Result;
use crate::core::line_engine::{parse_gitconfig_into, validate_gitconfig, write_doc_gitconfig};
use crate::core::tape::Document;

/// Validates Git configuration (`gitconfig`) text without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_gitconfig(raw)
}

/// Parses Git configuration (`gitconfig`) text into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_gitconfig_into(doc, raw)
}

/// Parses Git configuration (`gitconfig`) text into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical `gitconfig` text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_gitconfig(doc, &mut out);
    out
}
