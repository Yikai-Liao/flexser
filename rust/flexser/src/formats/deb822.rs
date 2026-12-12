// SPDX-License-Identifier: MIT

//! Declarative Debian RFC 822 (`deb822`) stanza facade over `crate::core::line_engine`.

use crate::core::error::Result;
use crate::core::line_engine::{parse_deb822_into, validate_deb822, write_doc_deb822};
use crate::core::tape::Document;

/// Validates Debian RFC 822 (`deb822`) stanzas without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_deb822(raw)
}

/// Parses Debian RFC 822 (`deb822`) stanzas into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_deb822_into(doc, raw)
}

/// Parses Debian RFC 822 (`deb822`) stanzas into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into Debian RFC 822 (`deb822`) stanza text.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 16);
    write_doc_deb822(doc, &mut out);
    out
}
