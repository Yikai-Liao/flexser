// SPDX-License-Identifier: MIT

//! Declarative Newline-Delimited JSON (NDJSON) facade over `crate::core::brace_engine`.

use crate::core::brace_engine::{
    BraceParseOptions, for_each_ndjson_line, parse_ndjson_into, validate_ndjson, write_doc_ndjson,
};
use crate::core::error::Result;
use crate::core::tape::Document;

/// Options controlling per-record JSON structural limits.
pub type ParseOptions = BraceParseOptions;

/// Streams every non-blank line `(line_bytes, abs_byte_offset)` in an NDJSON buffer.
#[inline]
pub fn for_each_line<F>(raw: &[u8], on_line: F) -> Result<()>
where
    F: FnMut(&[u8], usize) -> Result<()>,
{
    for_each_ndjson_line(raw, on_line)
}

/// Validates an NDJSON byte stream without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates an NDJSON byte stream with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_ndjson(raw, opts)
}

/// Parses an NDJSON byte stream into `doc` as a root array of zero-copy records.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_ndjson_into(doc, raw, opts)
}

/// Parses an NDJSON byte stream into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses an NDJSON byte stream with custom [`ParseOptions`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes any [`Document`] into Newline-Delimited JSON text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_ndjson(doc, &mut out);
    out
}
