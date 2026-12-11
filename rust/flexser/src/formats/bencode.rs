// SPDX-License-Identifier: MIT

//! Declarative canonical BEP-0003 Bencode facade over `crate::core::tlv_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, Node};
use crate::core::tlv_engine::{parse_bencode_into, validate_bencode, write_node_bencode};

/// Validates canonical BEP-0003 Bencode without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_bencode(raw)
}

/// Parses canonical BEP-0003 Bencode into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_bencode_into(doc, raw)
}

/// Parses canonical BEP-0003 Bencode into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical BEP-0003 Bencode wire bytes.
pub fn write_bytes(doc: &Document<'_>) -> Vec<u8> {
    let mut out = Vec::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_bencode(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical BEP-0003 Bencode wire bytes.
pub fn write_node(node: Node<'_, '_>) -> Vec<u8> {
    let mut out = Vec::new();
    write_node_bencode(node, &mut out);
    out
}
