// SPDX-License-Identifier: MIT

//! Domain-blind forward wire byte scanner ([`ReadScan`]) hiding SIMD byte-set lookup tables,
//! BOM handling, canonical decimal integer lexing, and endian slice decoding.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{ParsedNum, WireSpan};
use crate::core::prim::num::{Radix, parse_int};
use crate::core::prim::pack::{Endian, read_array, read_u16, read_u32, read_u64};
use crate::core::prim::scan::{ByteSet, Lut16, find_in_set};
use crate::core::prim::utf8::{check_utf8_at, strip_bom};
use crate::core::wire::escape::{DoubledQuoted, find_quote_rel};

const COMMA_BARE_STOP_LUT: Lut16 =
    Lut16::from_set(ByteSet::from_bytes(&[b',', 0x22, b'\r', b'\n']));
const TAB_BARE_STOP_LUT: Lut16 = Lut16::from_set(ByteSet::from_bytes(&[b'\t', 0x22, b'\r', b'\n']));

/// Parses a canonical unsigned base-10 integer (`0` or `[1-9][0-9]*`, rejecting `+` and leading zeros).
pub fn parse_canonical_usize(digits: &[u8]) -> Option<usize> {
    if digits.is_empty() || (digits.len() > 1 && digits[0] == b'0') {
        return None;
    }
    let mut val = 0_usize;
    for &b in digits {
        if !b.is_ascii_digit() {
            return None;
        }
        val = val.checked_mul(10)?.checked_add((b - b'0') as usize)?;
    }
    Some(val)
}

/// Parses a canonical signed 64-bit base-10 integer (`-?(0|[1-9][0-9]*)`, rejecting `+` and leading zeros;
/// `-0` is accepted iff `allow_neg_zero` is `true`).
pub fn parse_canonical_i64(digits: &[u8], allow_neg_zero: bool) -> Option<i64> {
    if digits.is_empty()
        || digits[0] == b'+'
        || (!allow_neg_zero && digits == b"-0")
        || (digits.len() > 1 && digits[0] == b'0')
        || (digits.len() > 2 && digits[0] == b'-' && digits[1] == b'0')
    {
        return None;
    }
    match parse_int(digits, Radix::Dec, false) {
        Some(ParsedNum::I64(v)) => Some(v),
        _ => None,
    }
}

/// Forward cursor over an immutable wire byte buffer exposing SIMD-accelerated scans and endian reads.
pub struct ReadScan<'a> {
    /// Complete wire input slice.
    pub input: &'a [u8],
    /// Current zero-based byte offset in `input`.
    pub pos: usize,
}

impl<'a> ReadScan<'a> {
    /// Wraps `input` at byte offset `0`.
    #[inline]
    #[must_use]
    pub const fn new(input: &'a [u8]) -> Self {
        Self { input, pos: 0 }
    }

    /// Strips a leading UTF-8 BOM (`0xEF 0xBB 0xBF`) when positioned at offset `0`.
    #[inline]
    pub fn strip_utf8_bom(&mut self) -> bool {
        if self.pos == 0 {
            let (_, bom_len) = strip_bom(self.input);
            self.pos = bom_len;
            bom_len > 0
        } else {
            false
        }
    }

    /// Returns `true` when `pos` has reached the end of `input`.
    #[inline]
    #[must_use]
    pub const fn is_eof(&self) -> bool {
        self.pos >= self.input.len()
    }

    /// Number of unread bytes remaining in `input`.
    #[inline]
    #[must_use]
    pub const fn remaining(&self) -> usize {
        self.input.len().saturating_sub(self.pos)
    }

    /// Peeks the byte at `pos` without advancing.
    #[inline]
    #[must_use]
    pub fn peek(&self) -> Option<u8> {
        self.input.get(self.pos).copied()
    }

    /// Finds the relative offset of `needle` within the next `max_len` bytes starting at `pos`.
    #[inline]
    #[must_use]
    pub fn find_byte_bounded(&self, needle: u8, max_len: usize) -> Option<usize> {
        self.input[self.pos..]
            .iter()
            .take(max_len)
            .position(|&b| b == needle)
    }

    /// Consumes `expected` if present at `pos`, returning `true` on match.
    #[inline]
    pub fn eat_byte(&mut self, expected: u8) -> bool {
        if self.peek() == Some(expected) {
            self.pos += 1;
            true
        } else {
            false
        }
    }

    /// Consumes a single `\n`, `\r\n`, or bare `\r` line break if present at `pos`.
    #[inline]
    pub fn eat_newline(&mut self) -> bool {
        match self.peek() {
            Some(b'\n') => {
                self.pos += 1;
                true
            }
            Some(b'\r') => {
                self.pos += 1;
                let _ = self.eat_byte(b'\n');
                true
            }
            _ => false,
        }
    }

    /// Reads and advances past a single byte, returning `UnexpectedEof` at `pos` if exhausted.
    #[inline]
    pub fn next_byte(&mut self, eof_msg: &'static str) -> Result<u8> {
        let b = self
            .peek()
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 1;
        Ok(b)
    }

    /// Verifies that no trailing bytes remain in `input`.
    #[inline]
    pub const fn ensure_eof(&self, trailing_msg: &'static str) -> Result<()> {
        if self.pos == self.input.len() {
            Ok(())
        } else {
            Err(Error::new(ErrorCode::InvalidSyntax, self.pos, trailing_msg))
        }
    }

    /// Slices `len` contiguous bytes starting at `pos` as a zero-copy [`WireSpan`].
    #[inline]
    pub fn take_slice(&mut self, len: usize, eof_msg: &'static str) -> Result<WireSpan<'a>> {
        let start = self.pos;
        let end = start
            .checked_add(len)
            .filter(|&e| e <= self.input.len())
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, start, eof_msg))?;
        self.pos = end;
        Ok(WireSpan::new(&self.input[start..end], start as u32))
    }

    /// Slices `len` contiguous bytes starting at `pos` and validates strict RFC 3629 UTF-8.
    #[inline]
    pub fn take_utf8(&mut self, len: usize, eof_msg: &'static str) -> Result<WireSpan<'a>> {
        let span = self.take_slice(len, eof_msg)?;
        let _ = check_utf8_at(span.bytes, span.offset as usize)?;
        Ok(span)
    }

    /// Reads an unsigned 8-bit integer.
    #[inline]
    pub fn read_u8(&mut self, eof_msg: &'static str) -> Result<u8> {
        self.next_byte(eof_msg)
    }

    /// Reads a two's-complement signed 8-bit integer.
    #[inline]
    pub fn read_i8(&mut self, eof_msg: &'static str) -> Result<i8> {
        Ok(self.next_byte(eof_msg)? as i8)
    }

    /// Reads an unsigned 16-bit integer in `endian` byte order.
    #[inline]
    pub fn read_u16(&mut self, endian: Endian, eof_msg: &'static str) -> Result<u16> {
        let v = read_u16(self.input, self.pos, endian)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 2;
        Ok(v)
    }

    /// Reads a signed 16-bit integer in `endian` byte order.
    #[inline]
    pub fn read_i16(&mut self, endian: Endian, eof_msg: &'static str) -> Result<i16> {
        Ok(self.read_u16(endian, eof_msg)? as i16)
    }

    /// Reads an unsigned 32-bit integer in `endian` byte order.
    #[inline]
    pub fn read_u32(&mut self, endian: Endian, eof_msg: &'static str) -> Result<u32> {
        let v = read_u32(self.input, self.pos, endian)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 4;
        Ok(v)
    }

    /// Reads a signed 32-bit integer in `endian` byte order.
    #[inline]
    pub fn read_i32(&mut self, endian: Endian, eof_msg: &'static str) -> Result<i32> {
        Ok(self.read_u32(endian, eof_msg)? as i32)
    }

    /// Reads an unsigned 64-bit integer in `endian` byte order.
    #[inline]
    pub fn read_u64(&mut self, endian: Endian, eof_msg: &'static str) -> Result<u64> {
        let v = read_u64(self.input, self.pos, endian)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 8;
        Ok(v)
    }

    /// Reads a signed 64-bit integer in `endian` byte order.
    #[inline]
    pub fn read_i64(&mut self, endian: Endian, eof_msg: &'static str) -> Result<i64> {
        Ok(self.read_u64(endian, eof_msg)? as i64)
    }

    /// Reads an IEEE-754 32-bit float in `endian` byte order.
    #[inline]
    pub fn read_f32(&mut self, endian: Endian, eof_msg: &'static str) -> Result<f32> {
        let b = read_array::<4>(self.input, self.pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 4;
        Ok(match endian {
            Endian::Little => f32::from_le_bytes(b),
            Endian::Big => f32::from_be_bytes(b),
        })
    }

    /// Reads an IEEE-754 64-bit float in `endian` byte order.
    #[inline]
    pub fn read_f64(&mut self, endian: Endian, eof_msg: &'static str) -> Result<f64> {
        let b = read_array::<8>(self.input, self.pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos, eof_msg))?;
        self.pos += 8;
        Ok(match endian {
            Endian::Little => f64::from_le_bytes(b),
            Endian::Big => f64::from_be_bytes(b),
        })
    }

    /// Scans a quoted field starting at `pos` (`input[pos] == quote`) where interior `quote` bytes
    /// are escaped by doubling (`""` or `''`), validating UTF-8 in a single forward pass.
    pub fn scan_doubled_quoted(
        &mut self,
        quote: u8,
        unclosed_msg: &'static str,
    ) -> Result<DoubledQuoted<'a>> {
        let open_pos = self.pos;
        let s0 = open_pos + 1;
        let end = self.input.len();
        let qrel = find_quote_rel(&self.input[s0..end], quote);
        if s0 + qrel >= end {
            let _ = check_utf8_at(&self.input[s0..end], s0)?;
            return Err(Error::new(ErrorCode::UnclosedQuote, open_pos, unclosed_msg));
        }
        let mut p = s0 + qrel;
        let _ = check_utf8_at(&self.input[s0..p], s0)?;
        if p + 1 >= end || self.input[p + 1] != quote {
            self.pos = p + 1;
            return Ok(DoubledQuoted::Clean(WireSpan::new(
                &self.input[s0..p],
                s0 as u32,
            )));
        }
        p += 2;
        loop {
            let rel = find_quote_rel(&self.input[p..end], quote);
            let q = p + rel;
            if q >= end {
                let _ = check_utf8_at(&self.input[p..end], p)?;
                return Err(Error::new(ErrorCode::UnclosedQuote, open_pos, unclosed_msg));
            }
            let _ = check_utf8_at(&self.input[p..q], p)?;
            if q + 1 < end && self.input[q + 1] == quote {
                p = q + 2;
                continue;
            }
            self.pos = q + 1;
            return Ok(DoubledQuoted::Escaped {
                inner: WireSpan::new(&self.input[s0..q], s0 as u32),
                quote,
            });
        }
    }

    /// Scans an unquoted delimited field stopping at `delim`, `\r`, or `\n`, validating UTF-8 and
    /// rejecting interior `quote` bytes with `InvalidSyntax`.
    pub fn scan_delimited_bare(
        &mut self,
        delim: u8,
        quote: u8,
        bare_quote_msg: &'static str,
    ) -> Result<WireSpan<'a>> {
        let start = self.pos;
        let tail = &self.input[start..];
        let rel = if quote == 0x22 && delim == b',' {
            find_in_set(tail, &COMMA_BARE_STOP_LUT)
        } else if quote == 0x22 && delim == b'\t' {
            find_in_set(tail, &TAB_BARE_STOP_LUT)
        } else {
            tail.iter()
                .position(|&b| b == delim || b == quote || b == b'\n' || b == b'\r')
                .unwrap_or(tail.len())
        };
        let p = start + rel;
        let _ = check_utf8_at(&self.input[start..p], start)?;
        if p < self.input.len() && self.input[p] == quote {
            return Err(Error::new(ErrorCode::InvalidSyntax, p, bare_quote_msg));
        }
        self.pos = p;
        Ok(WireSpan::new(&self.input[start..p], start as u32))
    }
}
