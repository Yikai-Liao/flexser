// SPDX-License-Identifier: MIT

//! Declarative RFC 4180 CSV tabular facade over `crate::core::tabular_engine`.

use crate::core::error::Result;
use crate::core::tabular_engine::{
    TabularParseOptions, check_tabular_delimiter, parse_csv_into, validate_csv, write_doc_csv,
};
use crate::core::tape::Document;

/// Options controlling CSV ASCII delimiter and header-row interpretation.
pub type ParseOptions = TabularParseOptions;

/// Validates that `delimiter` is a supported single-byte ASCII tabular delimiter.
#[inline]
pub const fn check_delimiter(delimiter: u8) -> Result<()> {
    check_tabular_delimiter(delimiter)
}

/// Validates RFC 4180 CSV with default comma delimiter and header row.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates RFC 4180 CSV with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_csv(raw, opts)
}

/// Parses RFC 4180 CSV into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_csv_into(doc, raw, opts)
}

/// Parses RFC 4180 CSV with default options into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses RFC 4180 CSV with custom [`ParseOptions`] into a new zero-copy [`Document`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes a tabular [`Document`] into RFC 4180 CSV using `,` as delimiter.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    write_doc_csv(doc, b',', &mut out).expect("',' is a valid ASCII CSV delimiter");
    out
}

/// Serializes a tabular [`Document`] into delimited text using a validated ASCII `delimiter`.
pub fn write_string_with(doc: &Document<'_>, delimiter: u8) -> Result<String> {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    write_doc_csv(doc, delimiter, &mut out)?;
    Ok(out)
}
