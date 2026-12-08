// SPDX-License-Identifier: MIT

//! Declarative Hjson binding over `core::brace_engine`.

use crate::core::brace_engine::{BraceKeyMode, BraceSpec, parse_brace_dialect};
use crate::core::error::Result;
use crate::core::tape::{Document, TapeSink, ValidateSink};

const SPEC: BraceSpec = BraceSpec {
    slash_comments: true,
    hash_comments: true,
    single_quotes: true,
    triple_single_multiline: true,
    trailing_comma: true,
    newline_sep: true,
    braceless_root: true,
    quoteless_strings: true,
    extended_numbers: false,
    key_mode: BraceKeyMode::HjsonKey,
    reject_duplicate_keys: false,
};

/// Validates Hjson without allocating a DOM.
pub fn validate(input: &[u8]) -> Result<()> {
    parse_brace_dialect(input, &SPEC, &mut ValidateSink)
}

/// Parses Hjson into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let mut doc = Document::new();
    parse_brace_dialect(input, &SPEC, &mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
