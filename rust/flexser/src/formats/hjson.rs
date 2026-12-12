// SPDX-License-Identifier: MIT

//! Declarative Hjson facade over `crate::core::brace_engine`.

use crate::core::brace_engine::{
    BraceParseOptions, HJSON_SPEC, parse_hjson_into, validate_hjson, write_node_hjson,
};
use crate::core::error::Result;
use crate::core::tape::{Document, Node};

/// Options controlling Hjson structural recursion limits.
pub type ParseOptions = BraceParseOptions;

/// Declarative Hjson dialect specification (`HJSON_SPEC`).
pub use crate::core::brace_engine::BraceSpec;

/// Returns the declarative [`BraceSpec`] for Hjson.
#[inline]
pub const fn spec() -> BraceSpec {
    HJSON_SPEC
}

/// Validates Hjson without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates Hjson with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_hjson(raw, opts)
}

/// Parses Hjson into a reusable [`Document`] buffer.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_hjson_into(doc, raw, opts)
}

/// Parses Hjson into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses Hjson with custom [`ParseOptions`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical Hjson text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_hjson(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical Hjson text.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_hjson(node, &mut out);
    out
}
