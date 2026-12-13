// SPDX-License-Identifier: MIT

//! Stratum 3 (`core::wire`): domain-blind wire grammar combinators, zero-copy readers, and
//! cursor-driven writers over `core::model` (`ValueSink<'a>` and `ValueCursor<'c>`).
//!
//! Hides vectorized byte-set lookup tables, streaming unescape coalescing, endian byte decoding,
//! and symmetric [`Validator`] / [`DocBuilder`] lifecycle management so each format module defines
//! its external wire grammar once without touching `core::prim` or physical tape storage internals.

pub mod escape;
pub mod read;
pub mod scan;
pub mod write;

pub use crate::core::prim::pack::Endian;
pub use crate::core::prim::scan::ByteSet;

pub use self::escape::{DoubledDelimChunks, DoubledQuoted};
pub use self::read::ReadWire;
pub use self::scan::{ReadScan, parse_canonical_i64, parse_canonical_usize};
pub use self::write::{EmitBytes, EmitText, walk_node};

use crate::core::error::Result;
use crate::core::model::{DocBuilder, Document, Format, Validator};

/// Default container nesting depth limit shared across wire validators and DOM builders.
pub const DEFAULT_MAX_DEPTH: usize = 256;

/// UTF-8 classification rule applied to length-prefixed wire byte payloads.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PayloadUtf8 {
    /// Emit uninterpreted binary bytes directly (`ValueSink::bytes_wire`).
    RawBytes,
    /// Require valid RFC 3629 UTF-8 and emit text (`ValueSink::str_wire`).
    StrictUtf8,
    /// Emit text when valid RFC 3629 UTF-8, falling back to raw bytes otherwise.
    Utf8OrBytes,
}

/// Runs a single-definition [`ReadWire`] grammar against the zero-heap [`Validator`] target.
#[inline]
pub fn validate_wire<'a>(
    raw: &'a [u8],
    max_depth: usize,
    grammar: impl FnOnce(&mut ReadWire<'_, 'a, Validator>) -> Result<()>,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let mut sink = Validator::new(max_depth);
    let end_pos = {
        let mut rw = ReadWire::new(raw, &mut sink);
        grammar(&mut rw)?;
        rw.scan.pos
    };
    sink.finish(end_pos)
}

/// Runs a single-definition [`ReadWire`] grammar against a zero-copy [`DocBuilder`] target.
#[inline]
pub fn parse_wire_into<'d, 'a>(
    doc: &'d mut Document<'a>,
    raw: &'a [u8],
    fmt: Format,
    max_depth: usize,
    grammar: impl FnOnce(&mut ReadWire<'_, 'a, DocBuilder<'d, 'a>>) -> Result<()>,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let mut sink = DocBuilder::new(doc, raw, fmt, max_depth);
    let end_pos = {
        let mut rw = ReadWire::new(raw, &mut sink);
        grammar(&mut rw)?;
        rw.scan.pos
    };
    sink.finish(end_pos)
}
