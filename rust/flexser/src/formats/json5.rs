// SPDX-License-Identifier: MIT

//! Declarative ECMA-51 JSON5 facade over `crate::core::brace_engine`.

use crate::core::brace_engine::{
    BraceParseOptions, JSON5_SPEC, parse_json5_into, validate_json5, write_node_json5,
};
use crate::core::error::Result;
use crate::core::tape::{Document, Node};

/// Options controlling JSON5 structural recursion limits.
pub type ParseOptions = BraceParseOptions;

/// Declarative ECMA-51 JSON5 dialect specification (`JSON5_SPEC`).
pub use crate::core::brace_engine::BraceSpec;

/// Returns the declarative [`BraceSpec`] for ECMA-51 JSON5.
#[inline]
pub const fn spec() -> BraceSpec {
    JSON5_SPEC
}

/// Validates ECMA-51 JSON5 without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates ECMA-51 JSON5 with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_json5(raw, opts)
}

/// Parses ECMA-51 JSON5 into a reusable [`Document`] buffer.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_json5_into(doc, raw, opts)
}

/// Parses ECMA-51 JSON5 into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses ECMA-51 JSON5 with custom [`ParseOptions`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical ECMA-51 JSON5 text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_json5(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical ECMA-51 JSON5 text.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_json5(node, &mut out);
    out
}
