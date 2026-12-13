// SPDX-License-Identifier: MIT

//! Sink-coupled wire reader ([`ReadWire`]) driving any [`ValueSink`] (`Validator`, `DocBuilder`,
//! `TapeSlab`, or `dyn ValueSink`) from a single format grammar.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{CoalescedChunks, KeyOrder, ParsedNum, TextChunks, ValueSink, WireSpan};
use crate::core::prim::num::{format_i64, format_u64};
use crate::core::prim::utf8::check_utf8_at;
use crate::core::wire::PayloadUtf8;
use crate::core::wire::escape::{DoubledDelimChunks, DoubledQuoted};
use crate::core::wire::scan::ReadScan;

/// Sink-coupled wire reader pairing a forward [`ReadScan`] with any [`ValueSink`] target.
pub struct ReadWire<'s, 'a, S: ValueSink<'a> + ?Sized> {
    /// Forward byte scanner over `input`.
    pub scan: ReadScan<'a>,
    /// Destination semantic sink (`Validator`, `DocBuilder`, `TapeSlab`, or `dyn ValueSink`).
    pub sink: &'s mut S,
}

impl<'s, 'a, S: ValueSink<'a> + ?Sized> ReadWire<'s, 'a, S> {
    /// Pairs `input` with `sink`.
    #[inline]
    pub fn new(input: &'a [u8], sink: &'s mut S) -> Self {
        Self {
            scan: ReadScan::new(input),
            sink,
        }
    }

    /// Slices `len` bytes from `scan` and emits them into `sink` according to `mode`.
    #[inline]
    pub fn take_and_emit(
        &mut self,
        len: usize,
        mode: PayloadUtf8,
        eof_msg: &'static str,
    ) -> Result<()> {
        let span = self.scan.take_slice(len, eof_msg)?;
        self.emit_payload(span, mode)
    }

    /// Emits a zero-copy byte payload into `sink` according to `mode`.
    #[inline]
    pub fn emit_payload(&mut self, span: WireSpan<'a>, mode: PayloadUtf8) -> Result<()> {
        match mode {
            PayloadUtf8::RawBytes => self.sink.bytes_wire(span),
            PayloadUtf8::StrictUtf8 => {
                let _ = check_utf8_at(span.bytes, span.offset as usize)?;
                self.sink.str_wire(span)
            }
            PayloadUtf8::Utf8OrBytes => {
                if std::str::from_utf8(span.bytes).is_ok() {
                    self.sink.str_wire(span)
                } else {
                    self.sink.bytes_wire(span)
                }
            }
        }
    }

    /// Emits a streaming [`TextChunks`] string value and drains any unconsumed tail on skipped columns.
    #[inline]
    pub fn emit_chunks_str(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        self.sink.str_chunks(chunks, off)?;
        if !chunks.is_done() {
            chunks.drain_and_validate()?;
        }
        Ok(())
    }

    /// Emits a streaming [`TextChunks`] map key and drains any unconsumed tail on skipped columns.
    #[inline]
    pub fn emit_chunks_key(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        self.sink.key_chunks(chunks, off)?;
        if !chunks.is_done() {
            chunks.drain_and_validate()?;
        }
        Ok(())
    }

    /// Emits a [`DoubledQuoted`] field as a string scalar (`str_wire` when clean, `str_chunks` when escaped).
    #[inline]
    pub fn emit_doubled_quoted_str(&mut self, field: DoubledQuoted<'a>, off: usize) -> Result<()> {
        match field {
            DoubledQuoted::Clean(span) => self.sink.str_wire(span),
            DoubledQuoted::Escaped { inner, quote } => {
                let mut chunks = DoubledDelimChunks::new(inner, quote);
                self.emit_chunks_str(&mut chunks, off)
            }
        }
    }

    /// Emits a [`DoubledQuoted`] field as a map entry key (`key_wire` when clean, `key_chunks` when escaped).
    #[inline]
    pub fn emit_doubled_quoted_key(&mut self, field: DoubledQuoted<'a>, off: usize) -> Result<()> {
        match field {
            DoubledQuoted::Clean(span) => self.sink.key_wire(span),
            DoubledQuoted::Escaped { inner, quote } => {
                let mut chunks = DoubledDelimChunks::new(inner, quote);
                self.emit_chunks_key(&mut chunks, off)
            }
        }
    }

    /// Emits a canonicalized unsigned 64-bit integer scalar (`I64` when `<= i64::MAX`, else `U64`).
    #[inline]
    pub fn uint_val(&mut self, val: u64, off: usize) -> Result<()> {
        let num = if val <= i64::MAX as u64 {
            ParsedNum::I64(val as i64)
        } else {
            ParsedNum::U64(val)
        };
        self.sink.number_val(num, off)
    }

    /// Emits a signed 64-bit integer scalar.
    #[inline]
    pub fn int_val(&mut self, val: i64, off: usize) -> Result<()> {
        self.sink.number_val(ParsedNum::I64(val), off)
    }

    /// Emits an IEEE-754 64-bit floating-point scalar.
    #[inline]
    pub fn float_val(&mut self, val: f64, off: usize) -> Result<()> {
        self.sink.number_val(ParsedNum::F64(val), off)
    }

    /// Formats an unsigned 64-bit integer map key on the stack and emits it via `key_chunks` (0 heap).
    pub fn key_u64(&mut self, val: u64, off: usize) -> Result<()> {
        let mut buf = [0_u8; 24];
        let digits = format_u64(val, &mut buf);
        let pieces = [digits];
        let mut chunks = CoalescedChunks::new(&pieces, off);
        self.emit_chunks_key(&mut chunks, off)
    }

    /// Formats a signed 64-bit integer map key on the stack and emits it via `key_chunks` (0 heap).
    pub fn key_i64(&mut self, val: i64, off: usize) -> Result<()> {
        let mut buf = [0_u8; 24];
        let digits = format_i64(val, &mut buf);
        let pieces = [digits];
        let mut chunks = CoalescedChunks::new(&pieces, off);
        self.emit_chunks_key(&mut chunks, off)
    }

    /// Opens a counted sequence of `count` elements (checking `max_depth` first), drives `item`, and closes it.
    #[inline]
    pub fn counted_seq(
        &mut self,
        count: usize,
        off: usize,
        mut item: impl FnMut(&mut Self) -> Result<()>,
    ) -> Result<()> {
        self.sink.begin_seq(Some(count), off)?;
        for _ in 0..count {
            item(self)?;
        }
        self.sink.end_seq(self.scan.pos)
    }

    /// Opens a counted map of `count` entries (checking `max_depth` first), drives `entry`, and closes it.
    #[inline]
    pub fn counted_map(
        &mut self,
        count: usize,
        order: KeyOrder,
        off: usize,
        mut entry: impl FnMut(&mut Self) -> Result<()>,
    ) -> Result<()> {
        self.sink.begin_map(Some(count), order, off)?;
        for _ in 0..count {
            entry(self)?;
        }
        self.sink.end_map(self.scan.pos)
    }

    /// Opens a sentinel-terminated sequence (`end_byte`), driving `item` until `end_byte` is consumed.
    #[inline]
    pub fn terminated_seq_byte(
        &mut self,
        end_byte: u8,
        off: usize,
        eof_msg: &'static str,
        mut item: impl FnMut(&mut Self) -> Result<()>,
    ) -> Result<()> {
        self.sink.begin_seq(None, off)?;
        loop {
            if self.scan.is_eof() {
                return Err(Error::new(ErrorCode::UnexpectedEof, self.scan.pos, eof_msg));
            }
            if self.scan.eat_byte(end_byte) {
                break;
            }
            item(self)?;
        }
        self.sink.end_seq(self.scan.pos)
    }

    /// Opens a sentinel-terminated map (`end_byte`) with `order`, driving `entry` until `end_byte` is consumed.
    #[inline]
    pub fn terminated_map_byte(
        &mut self,
        end_byte: u8,
        order: KeyOrder,
        off: usize,
        eof_msg: &'static str,
        mut entry: impl FnMut(&mut Self) -> Result<()>,
    ) -> Result<()> {
        self.sink.begin_map(None, order, off)?;
        loop {
            if self.scan.is_eof() {
                return Err(Error::new(ErrorCode::UnexpectedEof, self.scan.pos, eof_msg));
            }
            if self.scan.eat_byte(end_byte) {
                break;
            }
            entry(self)?;
        }
        self.sink.end_map(self.scan.pos)
    }
}
