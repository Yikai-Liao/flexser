// SPDX-License-Identifier: MIT

//! Declarative RFC 8259 JSON facade over `crate::core::brace_engine`.

use crate::core::brace_engine::{
    BraceParseOptions, parse_json_into, validate_json, write_escaped_json_str, write_node_json,
};
use crate::core::error::Result;
use crate::core::tape::{Document, Node};

/// Options controlling JSON structural recursion limits.
pub type ParseOptions = BraceParseOptions;

/// Validates strict RFC 8259 JSON without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates strict RFC 8259 JSON with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_json(raw, opts)
}

/// Parses strict RFC 8259 JSON into a reusable [`Document`] buffer.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_json_into(doc, raw, opts)
}

/// Parses strict RFC 8259 JSON into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses strict RFC 8259 JSON with custom [`ParseOptions`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes any [`Document`] into compact RFC 8259 JSON text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_json(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into compact RFC 8259 JSON text.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_json(node, &mut out);
    out
}

/// Appends an RFC 8259 escaped double-quoted string literal to `out`.
#[inline]
pub fn write_escaped_string(s: &str, out: &mut String) {
    write_escaped_json_str(s, out);
}
