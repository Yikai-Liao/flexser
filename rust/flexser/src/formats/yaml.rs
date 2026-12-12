// SPDX-License-Identifier: MIT

//! Declarative YAML 1.2.2 Core Schema facade over `crate::core::yaml_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, Node};
use crate::core::yaml_engine::{parse_yaml_into, validate_yaml, write_doc_yaml, write_node_yaml};

/// Validates YAML 1.2.2 without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_yaml(raw)
}

/// Parses YAML 1.2.2 into a reusable [`Document`] buffer.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_yaml_into(doc, raw)
}

/// Parses YAML 1.2.2 into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes a [`Document`] into canonical YAML 1.2.2 text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    write_doc_yaml(doc, &mut out);
    out
}

/// Serializes a [`Node`] subtree into canonical YAML 1.2.2 text.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_yaml(node, &mut out);
    out
}
