// SPDX-License-Identifier: MIT

//! Unified Safe Rust polyglot multi-format serialization, zero-copy 16-byte DOM tape,
//! read-only compiled XPath, and Apache Arrow C Data Interface bridge synchronized 1-to-1
//! with C++20 `flexser`.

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
pub use crate::core::xpath::{CompiledXPath, XPathAxis, XPathHit, xpath, xpath_count};
pub use crate::formats::{
    arrow, bencode, csv, deb822, env, gitconfig, hjson, ini, json, json5, msgpack, ndjson,
    properties, toml, xml, yaml,
};

/// Validates `raw` in `fmt` (or auto-detected format when [`Format::Auto`]) without building a DOM.
pub fn validate(raw: &[u8], fmt: Format) -> Result<()> {
    let resolved = if fmt == Format::Auto {
        detect_format(raw)
    } else {
        fmt
    };
    match resolved {
        Format::Json | Format::Auto => json::validate(raw),
        Format::Json5 => json5::validate(raw),
        Format::Hjson => hjson::validate(raw),
        Format::Ndjson => ndjson::validate(raw),
        Format::Xml => xml::validate(raw),
        Format::Toml => toml::validate(raw),
        Format::Yaml => yaml::validate(raw),
        Format::Ini => ini::validate(raw),
        Format::Env => env::validate(raw),
        Format::Properties => properties::validate(raw),
        Format::GitConfig => gitconfig::validate(raw),
        Format::Deb822 => deb822::validate(raw),
        Format::Csv => csv::validate(raw),
        Format::Bencode => bencode::validate(raw),
        Format::MsgPack => msgpack::validate(raw),
        Format::Arrow => Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "Format::Arrow uses arrow::RecordBatch C Data Interface FFI rather than byte streams",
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
        Format::Json | Format::Auto => json::parse_into(doc, raw, json::ParseOptions::default()),
        Format::Json5 => json5::parse_into(doc, raw, json5::ParseOptions::default()),
        Format::Hjson => hjson::parse_into(doc, raw, hjson::ParseOptions::default()),
        Format::Ndjson => ndjson::parse_into(doc, raw, ndjson::ParseOptions::default()),
        Format::Xml => xml::parse_into(doc, raw, xml::ParseOptions::default()),
        Format::Toml => toml::parse_into(doc, raw),
        Format::Yaml => yaml::parse_into(doc, raw),
        Format::Ini => ini::parse_into(doc, raw),
        Format::Env => env::parse_into(doc, raw),
        Format::Properties => properties::parse_into(doc, raw),
        Format::GitConfig => gitconfig::parse_into(doc, raw),
        Format::Deb822 => deb822::parse_into(doc, raw),
        Format::Csv => csv::parse_into(doc, raw, csv::ParseOptions::default()),
        Format::Bencode => bencode::parse_into(doc, raw),
        Format::MsgPack => msgpack::parse_into(doc, raw),
        Format::Arrow => Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "Format::Arrow uses arrow::RecordBatch C Data Interface FFI rather than byte streams",
        )),
    }
}

/// Parses `raw` into a new zero-copy [`Document`] in `fmt` (or [`Format::Auto`]).
pub fn parse(raw: &[u8], fmt: Format) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, fmt)?;
    Ok(doc)
}
