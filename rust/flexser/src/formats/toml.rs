// SPDX-License-Identifier: MIT

//! Declarative TOML v1.0.0 facade over `crate::core::toml_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, Node};
use crate::core::toml_engine::{
    parse_toml_into, validate_toml, write_doc_toml, write_node_toml, write_typed_toml_json,
};

/// Validates TOML v1.0.0 without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_toml(raw)
}

/// Parses TOML v1.0.0 into a reusable [`Document`] buffer.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_toml_into(doc, raw)
}

/// Parses TOML v1.0.0 into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes a [`Document`] into canonical TOML v1.0.0 text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    write_doc_toml(doc, &mut out);
    out
}

/// Serializes a [`Node`] subtree into canonical TOML v1.0.0 text.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_toml(node, &mut out);
    out
}

/// Serializes a parsed TOML [`Document`] into the `toml-test` typed JSON format (`conformance/`).
pub fn write_typed_json(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() * 2 + 32);
    if let Some(root) = doc.root() {
        write_typed_toml_json(root, &mut out);
    } else {
        out.push_str("{}");
    }
    out
}
