// SPDX-License-Identifier: MIT

//! Declarative ECMA-51 JSON5 binding over `core::brace_engine`.

use crate::core::brace_engine::{BraceKeyMode, BraceSpec, parse_brace_dialect};
use crate::core::error::Result;
use crate::core::tape::{Document, TapeSink, ValidateSink};

const SPEC: BraceSpec = BraceSpec {
    slash_comments: true,
    hash_comments: false,
    single_quotes: true,
    triple_single_multiline: false,
    trailing_comma: true,
    newline_sep: false,
    braceless_root: false,
    quoteless_strings: false,
    extended_numbers: true,
    key_mode: BraceKeyMode::EcmaIdentOrQuoted,
    reject_duplicate_keys: false,
};

/// Validates ECMA-51 JSON5 without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_brace_dialect(input, &SPEC, &mut ValidateSink)
}

/// Parses ECMA-51 JSON5 into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_brace_dialect(input, &SPEC, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
