// SPDX-License-Identifier: MIT

//! Declarative `.env` shell environment facade over `crate::core::line_engine`.

use crate::core::error::Result;
use crate::core::line_engine::{parse_env_into, validate_env, write_doc_env};
use crate::core::tape::Document;

/// Validates `.env` shell bindings without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_env(raw)
}

/// Parses `.env` shell bindings into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_env_into(doc, raw)
}

/// Parses `.env` shell bindings into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into `.env` `KEY=VALUE` lines.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_env(doc, &mut out);
    out
}
