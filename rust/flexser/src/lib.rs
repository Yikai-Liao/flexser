// SPDX-License-Identifier: MIT
#![forbid(unsafe_code)]

//! Flexser native Rust Universal Single-Engine: synchronized with C++ `flexser`
//! (`feat/universal-single-engine`), providing portable SIMD scanning, zero-staging
//! [`JsonCursor`]/[`ndjson`], 16-byte preorder [`Document`] tape across 20 text & binary
//! dialects, zero-copy [`columnar`] frames, and native Lean 4 [`.olean`](formats::olean)
//! compacted object-graph parsing.

pub mod core;
pub mod formats;

pub use core::binary_stream::{CompactedRegionSet, PtrOrScalar, RegionLoc, RegionSegment};
pub use core::columnar::{ColumnFrameReader, ColumnFrameWriter, SectionView};
pub use core::error::{Error, ErrorCode, Result};
pub use core::json_cursor::{JsonCursor, StrVal};
pub use core::simd_scan::SafeInputWindow;
pub use core::tape::{
    Document, Format, NodeKind, ScopeKeyGuard, TapeNode, TapeSink, ValidateSink, detect_format,
};
pub use formats::json::{from_json_tape, validate_json};
pub use formats::ndjson::{for_each_ndjson_line, split_ndjson_chunks};
pub use formats::olean::{
    OleanArchive, OleanConstEntry, OleanConstKind, OleanExprStep, OleanHeader, OleanHints,
    OleanImport, OleanLevelStep, OleanNameStep, OleanNat, OleanQuotKind, OleanRecRule, OleanSafety,
    is_olean_bytes, parse_olean_header,
};

/// Unified multi-format zero-DOM validator synchronized with C++ `flexser::validate`.
pub fn validate(src: &[u8], fmt: Format) -> Result<()> {
    let target = if fmt == Format::Auto {
        detect_format(src)
    } else {
        fmt
    };
    match target {
        Format::Json | Format::Ndjson => formats::json::validate_json(src),
        Format::Json5 => formats::json5::validate(src),
        Format::Hjson => formats::hjson::validate(src),
        Format::Xml => formats::xml::validate(src),
        Format::Toml => formats::toml::validate(src),
        Format::Yaml => formats::yaml::validate(src),
        Format::Ini => formats::ini::validate(src),
        Format::GitConfig => formats::gitconfig::validate(src),
        Format::Env => formats::env::validate(src),
        Format::Properties => formats::properties::validate(src),
        Format::Deb822 => formats::deb822::validate(src),
        Format::Csv => formats::csv::validate(src),
        Format::MsgPack => formats::msgpack::validate(src),
        Format::Bencode => formats::bencode::validate(src),
        Format::Png => formats::png::validate(src),
        Format::Midi => formats::midi::validate(src),
        Format::Flac => formats::flac::validate(src),
        Format::Olean => formats::olean::validate(src),
        Format::Arrow => formats::arrow::open_batch(src).map(|_| ()),
        Format::Auto => unreachable!(),
    }
}

/// Unified multi-format 16-byte flat DOM parser synchronized with C++ `flexser::parse`.
pub fn parse(src: &[u8], fmt: Format) -> Result<Document> {
    let target = if fmt == Format::Auto {
        detect_format(src)
    } else {
        fmt
    };
    match target {
        Format::Json | Format::Ndjson => formats::json::from_json_tape(src),
        Format::Json5 => formats::json5::parse(src),
        Format::Hjson => formats::hjson::parse(src),
        Format::Xml => formats::xml::parse(src),
        Format::Toml => formats::toml::parse(src),
        Format::Yaml => formats::yaml::parse(src),
        Format::Ini => formats::ini::validate(src).and_then(|()| formats::ini::parse(src)),
        Format::GitConfig => formats::gitconfig::parse(src),
        Format::Env => formats::env::parse(src),
        Format::Properties => formats::properties::parse(src),
        Format::Deb822 => formats::deb822::parse(src),
        Format::Csv => formats::csv::parse(src),
        Format::MsgPack => formats::msgpack::parse(src),
        Format::Bencode => formats::bencode::parse(src),
        Format::Png => formats::png::parse(src),
        Format::Midi => formats::midi::parse(src),
        Format::Flac => formats::flac::parse(src),
        Format::Olean => formats::olean::parse(src),
        Format::Arrow => Err(Error::new(ErrorCode::InvalidSyntax, 0)),
        Format::Auto => unreachable!(),
    }
}
