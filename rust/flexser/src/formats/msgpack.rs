// SPDX-License-Identifier: MIT

//! Declarative binary MessagePack facade over `crate::core::tlv_engine`.

use crate::core::error::Result;
use crate::core::tape::{Document, Node};
use crate::core::tlv_engine::{parse_msgpack_into, validate_msgpack, write_node_msgpack};

/// Validates MessagePack wire bytes without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_msgpack(raw)
}

/// Parses MessagePack wire bytes into a reusable [`Document`] with zero-copy byte/string slices.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_msgpack_into(doc, raw)
}

/// Parses MessagePack wire bytes into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical MessagePack wire bytes.
pub fn write_bytes(doc: &Document<'_>) -> Vec<u8> {
    let mut out = Vec::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_msgpack(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical MessagePack wire bytes.
pub fn write_node(node: Node<'_, '_>) -> Vec<u8> {
    let mut out = Vec::new();
    write_node_msgpack(node, &mut out);
    out
}
