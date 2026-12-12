// SPDX-License-Identifier: MIT

//! Declarative strict W3C XML 1.0 Fifth Edition and compiled XPath facade over
//! `crate::core::markup_engine` and `crate::core::model::xpath`.

use crate::core::error::Result;
use crate::core::markup_engine::{
    MarkupParseOptions, parse_xml_into, validate_xml, write_node_xml,
};
pub use crate::core::model::xpath::{CompiledXPath, XPathAxis, XPathHit, xpath, xpath_count};
use crate::core::tape::{Document, Node};

/// Options controlling strict XML 1.0 recursion limits and comment/PI retention.
pub type ParseOptions = MarkupParseOptions;

/// Validates strict W3C XML 1.0 Fifth Edition well-formedness without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates strict W3C XML 1.0 Fifth Edition well-formedness with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    validate_xml(raw, opts)
}

/// Parses strict W3C XML 1.0 Fifth Edition markup into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    parse_xml_into(doc, raw, opts)
}

/// Parses strict W3C XML 1.0 Fifth Edition markup into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses strict W3C XML 1.0 Fifth Edition markup with custom [`ParseOptions`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes an XML [`Document`] into canonical XML 1.0 markup.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        write_node_xml(root, &mut out);
    }
    out
}

/// Serializes an XML [`Node`] subtree into canonical XML 1.0 markup.
pub fn write_node(node: Node<'_, '_>) -> String {
    let mut out = String::new();
    write_node_xml(node, &mut out);
    out
}
