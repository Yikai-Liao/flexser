// SPDX-License-Identifier: MIT

//! Stratum 2 (`core::model`): lossless 17-kind semantic narrow waist (`ValueSink<'a>` and
//! `ValueCursor<'c>`), co-located physical targets (`Document<'a>`, `StructBatch`, `Validator`,
//! `DocBuilder`, `TapeSlab`), and 128-byte coalesced `TextChunks`.

pub mod columnar;
pub mod cursor;
pub mod sink;
pub mod tape;
pub mod validate;
pub mod xpath;

pub use self::columnar::{ColumnBuffer, ColumnView, NamedColumn, RecordBatchView, StructBatch};
pub use self::cursor::{DocCursor, ValueCursor, WalkEvent};
pub use self::sink::{DocBuilder, TapeSlab};
pub use self::tape::{
    AttributeIter, ChildIter, Document, Format, Node, NodeKind, OverflowSpan, ScopedKeyTable,
    TapeNode, detect_format,
};
pub use self::validate::Validator;
pub use self::xpath::{CompiledXPath, XPathAxis, XPathHit, xpath, xpath_count};

use crate::core::error::{Error, ErrorCode, Result};
pub use crate::core::prim::num::ParsedNum;
use crate::core::prim::num::{epoch_days_to_ymd, format_u64, ymd_to_epoch_days};
use crate::core::prim::utf8::Utf8Stream;

/// Bitmask over the 17 [`NodeKind`] discriminants (`KindMask::NONE` denotes read-only sugar).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct KindMask(pub u32);

impl KindMask {
    /// Empty mask (read-only grammar branch that never matches during serialization).
    pub const NONE: Self = Self(0);
    /// Matches [`NodeKind::Null`].
    pub const NULL: Self = Self::of(NodeKind::Null);
    /// Matches [`NodeKind::Bool`].
    pub const BOOL: Self = Self::of(NodeKind::Bool);
    /// Matches [`NodeKind::Int`].
    pub const INT: Self = Self::of(NodeKind::Int);
    /// Matches [`NodeKind::Float`].
    pub const FLOAT: Self = Self::of(NodeKind::Float);
    /// Matches [`NodeKind::Int`] or [`NodeKind::Float`].
    pub const NUMBER: Self = Self::INT.union(Self::FLOAT);
    /// Matches [`NodeKind::String`].
    pub const STR: Self = Self::of(NodeKind::String);
    /// Matches [`NodeKind::Object`].
    pub const MAP: Self = Self::of(NodeKind::Object);
    /// Matches [`NodeKind::Array`].
    pub const SEQ: Self = Self::of(NodeKind::Array);
    /// Matches [`NodeKind::Element`].
    pub const ELEMENT: Self = Self::of(NodeKind::Element);
    /// Matches [`NodeKind::Bytes`].
    pub const BYTES: Self = Self::of(NodeKind::Bytes);
    /// Matches [`NodeKind::Bytes`] or [`NodeKind::String`].
    pub const BYTES_OR_STR: Self = Self::BYTES.union(Self::STR);
    /// Matches all four temporal kinds (`Date`, `Time`, `LocalDateTime`, `OffsetDateTime`).
    pub const TEMPORAL: Self = Self::of(NodeKind::Date)
        .union(Self::of(NodeKind::Time))
        .union(Self::of(NodeKind::LocalDateTime))
        .union(Self::of(NodeKind::OffsetDateTime));
    /// Matches all 17 [`NodeKind`] variants.
    pub const ANY: Self = Self((1_u32 << 17) - 1);

    /// Singleton mask containing `kind`.
    #[inline]
    #[must_use]
    pub const fn of(kind: NodeKind) -> Self {
        Self(1_u32 << (kind as u32))
    }

    /// Mask union `self | other`.
    #[inline]
    #[must_use]
    pub const fn union(self, other: Self) -> Self {
        Self(self.0 | other.0)
    }

    /// Tests whether `kind` is enabled in `self`.
    #[inline]
    #[must_use]
    pub const fn contains(self, kind: NodeKind) -> bool {
        ((self.0 >> (kind as u32)) & 1) != 0
    }
}

/// Zero-pointer-arithmetic zero-copy borrow carrying its explicit `u32` byte offset into `input`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WireSpan<'a> {
    /// Borrowed slice from the input buffer.
    pub bytes: &'a [u8],
    /// Exact byte offset from the start of the full raw input buffer.
    pub offset: u32,
}

impl<'a> WireSpan<'a> {
    /// Wraps `bytes` with its explicit `offset` into the input buffer.
    #[inline]
    #[must_use]
    pub const fn new(bytes: &'a [u8], offset: u32) -> Self {
        Self { bytes, offset }
    }
}

/// Lexical number classification enabling zero-`parse_f64` DOM storage and column-typed decoding.
#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum NumLexKind {
    /// Unsigned base-10 integer literal (`0..`).
    UIntDec = 0,
    /// Signed base-10 integer literal (`-1..` or `+1..`).
    SIntDec = 1,
    /// Base-10 floating-point literal with fraction or exponent.
    FloatDec = 2,
    /// Non-decimal radix integer literal (`0x`, `0o`, `0b`).
    NonDecInt = 3,
    /// Special IEEE-754 token (`inf`, `-inf`, `nan`).
    SpecialFp = 4,
}

/// Borrowed numeric token with pre-classified [`NumLexKind`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RawNumSpan<'a> {
    /// Raw ASCII numeric token bytes.
    pub raw: &'a [u8],
    /// Byte offset into the input buffer.
    pub offset: u32,
    /// Lexical classification of `raw`.
    pub kind: NumLexKind,
}

impl<'a> RawNumSpan<'a> {
    /// Maps this lexical number span to [`NodeKind::Int`] or [`NodeKind::Float`].
    #[inline]
    #[must_use]
    pub const fn node_kind(self) -> NodeKind {
        match self.kind {
            NumLexKind::UIntDec | NumLexKind::SIntDec | NumLexKind::NonDecInt => NodeKind::Int,
            NumLexKind::FloatDec | NumLexKind::SpecialFp => NodeKind::Float,
        }
    }
}

/// Structured civil date/time value preserving RFC 3339 unknown local offset (`-00:00` as `None`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TemporalVal {
    /// Civil calendar date (`YYYY-MM-DD`).
    Date {
        /// Proleptic Gregorian year (`0000..=9999`).
        year: i16,
        /// Month (`1..=12`).
        month: u8,
        /// Day of month (`1..=31`).
        day: u8,
    },
    /// Wall-clock time (`HH:MM:SS[.nnnnnnnnn]`).
    Time {
        /// Hour (`0..=23`).
        hour: u8,
        /// Minute (`0..=59`).
        min: u8,
        /// Second (`0..=60` including leap second).
        sec: u8,
        /// Nanosecond fraction (`0..=999_999_999`).
        nanos: u32,
    },
    /// Civil local date-time (`YYYY-MM-DDTHH:MM:SS[.nnnnnnnnn]`).
    LocalDateTime {
        /// Year.
        year: i16,
        /// Month.
        month: u8,
        /// Day.
        day: u8,
        /// Hour.
        hour: u8,
        /// Minute.
        min: u8,
        /// Second.
        sec: u8,
        /// Nanoseconds.
        nanos: u32,
    },
    /// Civil offset date-time (`offset_mins == None` preserves RFC 3339 `-00:00` unknown local offset).
    OffsetDateTime {
        /// Year.
        year: i16,
        /// Month.
        month: u8,
        /// Day.
        day: u8,
        /// Hour.
        hour: u8,
        /// Minute.
        min: u8,
        /// Second.
        sec: u8,
        /// Nanoseconds.
        nanos: u32,
        /// UTC offset in minutes (`Some(0)` for `Z` / `+00:00`, `None` for `-00:00`).
        offset_mins: Option<i16>,
    },
}

impl TemporalVal {
    /// Corresponding [`NodeKind`] discriminant (`Date`, `Time`, `LocalDateTime`, or `OffsetDateTime`).
    #[inline]
    #[must_use]
    pub const fn node_kind(self) -> NodeKind {
        match self {
            Self::Date { .. } => NodeKind::Date,
            Self::Time { .. } => NodeKind::Time,
            Self::LocalDateTime { .. } => NodeKind::LocalDateTime,
            Self::OffsetDateTime { .. } => NodeKind::OffsetDateTime,
        }
    }

    /// Constructs a [`Self::Date`] from days since `1970-01-01` via Hinnant's inverse algorithm.
    #[inline]
    #[must_use]
    pub const fn date_from_epoch_days(days: i32) -> Self {
        let (year, month, day) = epoch_days_to_ymd(days);
        Self::Date { year, month, day }
    }

    /// Converts the date component (if present) to days since `1970-01-01`.
    #[inline]
    #[must_use]
    pub const fn epoch_days(self) -> Option<i32> {
        match self {
            Self::Date { year, month, day }
            | Self::LocalDateTime {
                year, month, day, ..
            }
            | Self::OffsetDateTime {
                year, month, day, ..
            } => ymd_to_epoch_days(year, month, day),
            Self::Time { .. } => None,
        }
    }

    /// Formats `self` into canonical RFC 3339 / ISO 8601 ASCII inside `buf` with zero heap allocation.
    #[must_use]
    pub fn format_ascii<'b>(&self, buf: &'b mut [u8; 40]) -> &'b [u8] {
        let mut pos = 0_usize;
        let write_2 = |b: &mut [u8; 40], p: &mut usize, v: u8| {
            b[*p] = b'0' + (v / 10) % 10;
            b[*p + 1] = b'0' + (v % 10);
            *p += 2;
        };
        let write_ymd = |b: &mut [u8; 40], p: &mut usize, y: i16, m: u8, d: u8| {
            let ay = y.unsigned_abs();
            if y < 0 {
                b[*p] = b'-';
                *p += 1;
            }
            b[*p] = b'0' + ((ay / 1000) % 10) as u8;
            b[*p + 1] = b'0' + ((ay / 100) % 10) as u8;
            b[*p + 2] = b'0' + ((ay / 10) % 10) as u8;
            b[*p + 3] = b'0' + (ay % 10) as u8;
            b[*p + 4] = b'-';
            *p += 5;
            write_2(b, p, m);
            b[*p] = b'-';
            *p += 1;
            write_2(b, p, d);
        };
        let write_hms = |b: &mut [u8; 40], p: &mut usize, h: u8, mi: u8, s: u8, ns: u32| {
            write_2(b, p, h);
            b[*p] = b':';
            *p += 1;
            write_2(b, p, mi);
            b[*p] = b':';
            *p += 1;
            write_2(b, p, s);
            if ns > 0 {
                b[*p] = b'.';
                *p += 1;
                let mut nbuf = [0_u8; 24];
                let dec = format_u64(u64::from(ns), &mut nbuf);
                let pad = 9_usize.saturating_sub(dec.len());
                for _ in 0..pad {
                    b[*p] = b'0';
                    *p += 1;
                }
                b[*p..*p + dec.len()].copy_from_slice(dec);
                *p += dec.len();
                while *p > 1 && b[*p - 1] == b'0' {
                    *p -= 1;
                }
            }
        };

        match *self {
            Self::Date { year, month, day } => write_ymd(buf, &mut pos, year, month, day),
            Self::Time {
                hour,
                min,
                sec,
                nanos,
            } => write_hms(buf, &mut pos, hour, min, sec, nanos),
            Self::LocalDateTime {
                year,
                month,
                day,
                hour,
                min,
                sec,
                nanos,
            } => {
                write_ymd(buf, &mut pos, year, month, day);
                buf[pos] = b'T';
                pos += 1;
                write_hms(buf, &mut pos, hour, min, sec, nanos);
            }
            Self::OffsetDateTime {
                year,
                month,
                day,
                hour,
                min,
                sec,
                nanos,
                offset_mins,
            } => {
                write_ymd(buf, &mut pos, year, month, day);
                buf[pos] = b'T';
                pos += 1;
                write_hms(buf, &mut pos, hour, min, sec, nanos);
                match offset_mins {
                    Some(0) => {
                        buf[pos] = b'Z';
                        pos += 1;
                    }
                    Some(mins) => {
                        buf[pos] = if mins < 0 { b'-' } else { b'+' };
                        pos += 1;
                        let am = mins.unsigned_abs();
                        write_2(buf, &mut pos, (am / 60) as u8);
                        buf[pos] = b':';
                        pos += 1;
                        write_2(buf, &mut pos, (am % 60) as u8);
                    }
                    None => {
                        buf[pos..pos + 6].copy_from_slice(b"-00:00");
                        pos += 6;
                    }
                }
            }
        }
        &buf[..pos]
    }
}

/// Object-safe streaming unescape chunk producer coalescing short pieces on a `[u8; 128]` stack buffer.
pub trait TextChunks {
    /// Emits remaining unescaped UTF-8 byte chunks into `emit`.
    fn drive(&mut self, emit: &mut dyn FnMut(&[u8]) -> Result<()>) -> Result<()>;
    /// Returns `true` once all chunks have been consumed and validated.
    fn is_done(&self) -> bool;
    /// Drains and validates any unconsumed bytes so skipped fields never desynchronize scanner state.
    fn drain_and_validate(&mut self) -> Result<()> {
        if self.is_done() {
            return Ok(());
        }
        self.drive(&mut |_| Ok(()))
    }
}

/// Adapter implementing [`TextChunks`] over a slice of pre-split raw pieces with `[u8; 128]` stack
/// coalescing and streaming RFC 3629 UTF-8 validation (`Utf8Stream`).
pub struct CoalescedChunks<'a> {
    pieces: &'a [&'a [u8]],
    idx: usize,
    base_offset: usize,
    consumed: usize,
    done: bool,
}

impl<'a> CoalescedChunks<'a> {
    /// Wraps `pieces` starting at `base_offset` for streaming UTF-8 coalescing.
    #[inline]
    #[must_use]
    pub const fn new(pieces: &'a [&'a [u8]], base_offset: usize) -> Self {
        Self {
            pieces,
            idx: 0,
            base_offset,
            consumed: 0,
            done: false,
        }
    }
}

impl TextChunks for CoalescedChunks<'_> {
    fn drive(&mut self, emit: &mut dyn FnMut(&[u8]) -> Result<()>) -> Result<()> {
        if self.done {
            return Ok(());
        }
        let mut utf8 = Utf8Stream::new();
        let mut stack = [0_u8; 128];
        let mut used = 0_usize;

        while self.idx < self.pieces.len() {
            let piece = self.pieces[self.idx];
            self.idx += 1;
            if !utf8.push(piece) {
                self.done = true;
                return Err(Error::new(
                    ErrorCode::InvalidUtf8,
                    self.base_offset + self.consumed,
                    "invalid UTF-8 in chunked text",
                ));
            }
            self.consumed += piece.len();
            if piece.len() <= stack.len() - used {
                stack[used..used + piece.len()].copy_from_slice(piece);
                used += piece.len();
            } else {
                if used > 0 {
                    emit(&stack[..used])?;
                    used = 0;
                }
                if piece.len() <= stack.len() {
                    stack[..piece.len()].copy_from_slice(piece);
                    used = piece.len();
                } else {
                    emit(piece)?;
                }
            }
        }
        if !utf8.finish() {
            self.done = true;
            return Err(Error::new(
                ErrorCode::InvalidUtf8,
                self.base_offset + self.consumed,
                "truncated UTF-8 sequence at end of chunked text",
            ));
        }
        if used > 0 {
            emit(&stack[..used])?;
        }
        self.done = true;
        Ok(())
    }

    #[inline]
    fn is_done(&self) -> bool {
        self.done
    }
}

/// Borrowed or streaming segment inside a hierarchical section/dotted-key path.
pub enum PathSeg<'a, 's> {
    /// Contiguous zero-copy path segment from the input buffer.
    Wire(WireSpan<'a>),
    /// Streaming unescaped path segment.
    Chunks(&'s mut dyn TextChunks),
}

/// Zero-heap, unbounded-depth lending path stream for sectioned and dotted-key grammars.
pub trait PathStream<'a> {
    /// Yields the next `(segment, is_final_segment, byte_offset)` tuple, or `Ok(None)` at path end.
    fn next_seg(&mut self) -> Result<Option<(PathSeg<'a, '_>, bool, usize)>>;
}

/// Policy-free 1-byte opaque container tag transition returned by [`PathPolicy::step`].
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PathAction {
    /// Enter or create an object container stamped with `new_tag`.
    EnterMap {
        /// Updated 1-byte format-owned state tag stored on the container.
        new_tag: u8,
    },
    /// Enter or create an array-of-tables container and append a fresh object element with `new_tag`.
    AppendArrayMap {
        /// Updated 1-byte format-owned state tag stored on the appended object.
        new_tag: u8,
    },
}

/// Format-supplied state-transition oracle over 1-byte opaque container tags (`tag: u8`).
pub trait PathPolicy {
    /// Computes the transition from `current_tag` under operation `op` at byte offset `off`.
    fn step(&self, current_tag: u8, op: u8, off: usize) -> Result<PathAction>;
}

/// Map key ordering contract enforced during parsing/validation.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum KeyOrder {
    /// Preserve source wire key order.
    Source,
    /// Require strict lexicographic raw-byte ascending key order (e.g. canonical BEP-0003 Bencode).
    LexBytes,
}

/// Sibling traversal order selected by serializers driving [`ValueCursor`].
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum WalkOrder {
    /// Source tape preorder.
    Source,
    /// Lexicographic raw-byte ascending key order (canonical BEP-0003 Bencode dictionaries).
    LexBytes,
    /// Non-container scalar fields before nested table/array-of-table containers (TOML / INI).
    ScalarsBeforeTables,
}

/// Object-safe (`&mut dyn ValueSink<'a>`) push narrow waist decoupling all 15 wire parsers from
/// `Document<'a>`, `Validator`, `TapeSlab`, and columnar builders (`15 + 4` instead of `15 x 15`).
pub trait ValueSink<'a> {
    /// Emits a `null` / `nil` scalar at byte offset `off`.
    fn null(&mut self, off: usize) -> Result<()>;
    /// Emits a boolean scalar `v` at byte offset `off`.
    fn bool_val(&mut self, v: bool, off: usize) -> Result<()>;
    /// Emits a raw lexical numeric token without eager float parsing.
    fn number_raw(&mut self, span: RawNumSpan<'a>) -> Result<()>;
    /// Emits a pre-decoded binary/integer numeric value at byte offset `off`.
    fn number_val(&mut self, val: ParsedNum, off: usize) -> Result<()>;
    /// Emits a validated zero-copy UTF-8 string span.
    fn str_wire(&mut self, s: WireSpan<'a>) -> Result<()>;
    /// Emits an unescaped UTF-8 string via streaming [`TextChunks`].
    fn str_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()>;
    /// Emits a raw binary byte span.
    fn bytes_wire(&mut self, b: WireSpan<'a>) -> Result<()>;
    /// Emits a structured [`TemporalVal`] with optional original wire span `raw`.
    fn temporal(&mut self, t: TemporalVal, raw: Option<WireSpan<'a>>, off: usize) -> Result<()>;

    /// Opens an object/map container with optional `len_hint` and `order` constraint.
    fn begin_map(&mut self, len_hint: Option<usize>, order: KeyOrder, off: usize) -> Result<()>;
    /// Sets the pending map member key from a validated zero-copy UTF-8 span.
    fn key_wire(&mut self, k: WireSpan<'a>) -> Result<()>;
    /// Sets the pending map member key from streaming unescaped [`TextChunks`].
    fn key_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()>;
    /// Closes the active object/map container.
    fn end_map(&mut self, off: usize) -> Result<()>;

    /// Opens a sequence/array container with optional `len_hint`.
    fn begin_seq(&mut self, len_hint: Option<usize>, off: usize) -> Result<()>;
    /// Closes the active sequence/array container.
    fn end_seq(&mut self, off: usize) -> Result<()>;

    /// Opens an XML/markup element container with tag `tag`.
    fn begin_elem(&mut self, tag: WireSpan<'a>) -> Result<()>;
    /// Appends a zero-copy attribute `(k, v)` to the active element header.
    fn attr_wire(&mut self, k: WireSpan<'a>, v: WireSpan<'a>) -> Result<()>;
    /// Appends an attribute with streaming unescaped value `v` to the active element header.
    fn attr_chunks(&mut self, k: WireSpan<'a>, v: &mut dyn TextChunks, off: usize) -> Result<()>;
    /// Emits a markup leaf (`Text`, `CData`, or `Comment`) from a zero-copy span.
    fn leaf_wire(&mut self, kind: NodeKind, body: WireSpan<'a>) -> Result<()>;
    /// Emits a markup leaf (`Text`, `CData`, or `Comment`) from streaming [`TextChunks`].
    fn leaf_chunks(&mut self, kind: NodeKind, body: &mut dyn TextChunks, off: usize) -> Result<()>;
    /// Emits a markup processing instruction `<?target data?>`.
    fn pi_wire(&mut self, target: WireSpan<'a>, data: WireSpan<'a>) -> Result<()>;
    /// Closes the active markup element container.
    fn end_elem(&mut self, off: usize) -> Result<()>;

    /// Folds a sectioned or dotted path into the active container tree under `policy`.
    fn select_path(
        &mut self,
        op: u8,
        path: &mut dyn PathStream<'a>,
        policy: &dyn PathPolicy,
        off: usize,
    ) -> Result<()>;
}
