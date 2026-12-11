// SPDX-License-Identifier: MIT

//! Unified Safe Rust polyglot multi-format serialization, zero-copy 16-byte DOM tape,
//! and Apache Arrow C Data Interface bridge synchronized 1-to-1 with C++20 `flexser`.

#![warn(missing_docs)]

mod arrow_ffi;
#[forbid(unsafe_code)]
pub mod core;
pub mod formats;

pub use crate::core::error::{Error, ErrorCode, Result};
pub use crate::core::tape::{
    AttributeIter, ChildIter, Document, Format, Node, NodeKind, OverflowSpan, ScopedKeyTable,
    TapeNode, detect_format,
};
pub use crate::formats::{arrow, bencode, json, msgpack, ndjson, xml};

/// Validates `raw` in `fmt` (or auto-detected format when [`Format::Auto`]) without building a DOM.
pub fn validate(raw: &[u8], fmt: Format) -> Result<()> {
    let resolved = if fmt == Format::Auto {
        detect_format(raw)
    } else {
        fmt
    };
    match resolved {
        Format::Json => json::validate(raw),
        Format::Ndjson => ndjson::validate(raw),
        Format::Xml => xml::validate(raw),
        Format::Bencode => bencode::validate(raw),
        Format::MsgPack => msgpack::validate(raw),
        _ => Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "format not yet wired in unified Rust validator",
        )),
    }
}

/// Parses `raw` into a reusable zero-copy [`Document`] in `fmt` (or [`Format::Auto`]).
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], fmt: Format) -> Result<()> {
    let resolved = if fmt == Format::Auto {
        detect_format(raw)
    } else {
        fmt
    };
    match resolved {
        Format::Json => json::parse_into(doc, raw, json::ParseOptions::default()),
        Format::Ndjson => ndjson::parse_into(doc, raw, ndjson::ParseOptions::default()),
        Format::Xml => xml::parse_into(doc, raw, xml::ParseOptions::default()),
        Format::Bencode => bencode::parse_into(doc, raw),
        Format::MsgPack => msgpack::parse_into(doc, raw),
        _ => Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "format not yet wired in unified Rust parser",
        )),
    }
}

/// Parses `raw` into a new zero-copy [`Document`] in `fmt` (or [`Format::Auto`]).
pub fn parse(raw: &[u8], fmt: Format) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, fmt)?;
    Ok(doc)
}
