// SPDX-License-Identifier: MIT

//! Declarative Lean 4 `.olean` (`v1`/`v2`/`v3` + chained `.olean`/`.server`/`.private`)
//! binding over `core::olean_graph` and `core::binary_stream::CompactedRegionSet`.

pub use crate::core::olean_graph::{
    OleanArchive, OleanConstEntry, OleanConstKind, OleanExprStep, OleanHeader, OleanHints,
    OleanImport, OleanLevelStep, OleanNameStep, OleanNat, OleanQuotKind, OleanRecRule, OleanSafety,
    is_olean_bytes, parse_olean_header,
};

use crate::core::error::Result;
use crate::core::tape::{Document, TapeSink, ValidateSink};

/// Validates a single `.olean` file's header, root `ModuleData`, imports, and constant table.
pub fn validate(input: &[u8]) -> Result<()> {
    let arch = OleanArchive::open_single(input)?;
    arch.project_summary(&mut ValidateSink)
}

/// Validates a chained multi-part `.olean` bundle (`[.olean, .olean.server, .olean.private]`).
pub fn validate_parts(parts: &[&[u8]]) -> Result<()> {
    let arch = OleanArchive::open_parts(parts)?;
    arch.project_summary(&mut ValidateSink)
}

/// Parses an `.olean` file's module header, imports, and constant summary into a [`Document`].
pub fn parse(input: &[u8]) -> Result<Document> {
    let arch = OleanArchive::open_single(input)?;
    let mut doc = Document::new();
    arch.project_summary(&mut TapeSink::new(&mut doc))?;
    Ok(doc)
}
